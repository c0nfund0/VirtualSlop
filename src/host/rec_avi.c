/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * rec_avi.c - the recorder's AVI encoder (host_record.h's RecEncOps):
 * MJPEG video (jpeg_enc.c, quality REC_AVI_QUALITY) and 48 kHz stereo
 * 16-bit PCM sound in an AVI 1.0 file (Microsoft's RIFF AVI: hdrl with
 * avih and one strl per stream, movi, idx1). Both builds, no library.
 *
 * Constant frame rate: every tick is a '00dc' chunk; a tick that repeats
 * the picture before it is an empty chunk (ffmpeg, VLC and Windows' AVI
 * reader show the previous frame again), so a still screen costs 8 bytes
 * a frame. Sound: one '01wb' chunk per tick with what came.
 * The headers' sizes and counts are brought up to date every 2 seconds,
 * so a file cut short (vslop killed) still plays from its chunks; close()
 * writes the index and the final sizes. A file stops growing at
 * REC_AVI_MAX (host_record.c goes on in a new part): AVI 1.0 sizes and
 * index offsets are 32-bit, and readers trust files under 2 GB.
 * Not done: OpenDML (AVI 2.0) for one file past 1 GB.
 */
#include "host/host_record.h"
#include "host/jpeg_enc.h"
#include "dev/dev_hda.h"
#include <stdlib.h>
#include <string.h>

#define REC_AVI_QUALITY 80
#define REC_AVI_MAX     (1ull << 30)
#define HDR_SIZE        512u          /* everything before 'movi': fixed, padded with JUNK */
#define IDX_MAX         (8u << 20)    /* index entries in one part (128 MB): 38 hours at 30 fps with sound */

typedef struct {
    FILE *f;
    RecFormat fmt;
    JpegEnc *jpg;
    uint8_t *jbuf;
    size_t jmax, jlast;               /* the last picture's size, for repeats' "suggested buffer" */
    uint64_t pos;                     /* bytes written (the end of the file) */
    uint32_t frames, video_max, audio_max;
    uint64_t audio_bytes;
    uint8_t *idx;                     /* idx1 entries, 16 bytes each */
    uint32_t nidx, idx_cap;
    uint64_t hdr_at;                  /* host_ns() of the last header update */
    char err[200];
} Avi;

static void le32(uint8_t *p, uint32_t v) { for (int k = 0; k < 4; k++) p[k] = (uint8_t)(v >> (8 * k)); }
static void le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static int avi_write(Avi *a, const void *p, size_t n)
{
    if (n && fwrite(p, 1, n, a->f) != n) { snprintf(a->err, sizeof a->err, "cannot write the AVI file (drive full?)"); return 0; }
    a->pos += n;
    return 1;
}

/* The headers with the counts so far: HDR_SIZE bytes, ending with the
 * movi list's header (its size: every chunk after it). */
static void avi_headers(const Avi *a, uint8_t *h, uint64_t riff_end)
{
    memset(h, 0, HDR_SIZE);
    int au = a->fmt.audio;
    uint32_t usec = (uint32_t)(1000000u / (unsigned)a->fmt.fps);
    uint32_t strl_v = 4 + 8 + 56 + 8 + 40, strl_a = au ? 4 + 8 + 56 + 8 + 18 : 0;
    uint32_t hdrl = 4 + 8 + 56 + 8 + strl_v + (au ? 8 + strl_a : 0);
    uint8_t *p = h;
    memcpy(p, "RIFF", 4); le32(p + 4, (uint32_t)(riff_end - 8)); memcpy(p + 8, "AVI ", 4); p += 12;
    memcpy(p, "LIST", 4); le32(p + 4, hdrl); memcpy(p + 8, "hdrl", 4); p += 12;
    memcpy(p, "avih", 4); le32(p + 4, 56); p += 8;
    le32(p, usec);
    le32(p + 4, (uint32_t)((uint64_t)a->video_max * (unsigned)a->fmt.fps + (au ? HDA_RATE * 4u : 0)));
    le32(p + 12, 0x10 | (au ? 0x100 : 0));                 /* AVIF_HASINDEX, AVIF_ISINTERLEAVED */
    le32(p + 16, a->frames);
    le32(p + 24, au ? 2 : 1);
    le32(p + 28, a->video_max + 8);
    le32(p + 32, (uint32_t)a->fmt.w); le32(p + 36, (uint32_t)a->fmt.h);
    p += 56;
    /* video stream */
    memcpy(p, "LIST", 4); le32(p + 4, strl_v); memcpy(p + 8, "strl", 4); p += 12;
    memcpy(p, "strh", 4); le32(p + 4, 56); p += 8;
    memcpy(p, "vids", 4); memcpy(p + 4, "MJPG", 4);
    le32(p + 20, 1); le32(p + 24, (uint32_t)a->fmt.fps);    /* scale, rate */
    le32(p + 32, a->frames);                                /* length */
    le32(p + 36, a->video_max + 8);
    le32(p + 40, 0xFFFFFFFFu);                              /* quality: default */
    le16(p + 52, (uint16_t)a->fmt.w); le16(p + 54, (uint16_t)a->fmt.h);   /* rcFrame right, bottom */
    p += 56;
    memcpy(p, "strf", 4); le32(p + 4, 40); p += 8;
    le32(p, 40); le32(p + 4, (uint32_t)a->fmt.w); le32(p + 8, (uint32_t)a->fmt.h);
    le16(p + 12, 1); le16(p + 14, 24); memcpy(p + 16, "MJPG", 4);
    le32(p + 20, (uint32_t)a->fmt.w * (uint32_t)a->fmt.h * 3);
    p += 40;
    if (au) {   /* sound stream: PCM, block 4 bytes, 192000 bytes a second */
        memcpy(p, "LIST", 4); le32(p + 4, strl_a); memcpy(p + 8, "strl", 4); p += 12;
        memcpy(p, "strh", 4); le32(p + 4, 56); p += 8;
        memcpy(p, "auds", 4);
        le32(p + 20, 4); le32(p + 24, HDA_RATE * 4);      /* scale = block align, rate = bytes a second */
        le32(p + 32, (uint32_t)(a->audio_bytes / 4));
        le32(p + 36, a->audio_max + 8);
        le32(p + 40, 0xFFFFFFFFu);
        le32(p + 44, 4);                                    /* sample size */
        p += 56;
        memcpy(p, "strf", 4); le32(p + 4, 18); p += 8;
        le16(p, 1); le16(p + 2, 2); le32(p + 4, HDA_RATE); le32(p + 8, HDA_RATE * 4);
        le16(p + 12, 4); le16(p + 14, 16); le16(p + 16, 0);
        p += 18;
    }
    uint32_t used = (uint32_t)(p - h), junk = HDR_SIZE - 12 - used - 8;
    memcpy(p, "JUNK", 4); le32(p + 4, junk); p += 8 + junk;
    memcpy(p, "LIST", 4); memcpy(p + 8, "movi", 4);
}

/* Rewrite the headers in place; riff_end: the file's end, movi_end: where movi's chunks end. */
static int avi_put_headers(Avi *a, uint64_t riff_end, uint64_t movi_end)
{
    uint8_t h[HDR_SIZE];
    avi_headers(a, h, riff_end);
    le32(h + HDR_SIZE - 8, (uint32_t)(movi_end - (HDR_SIZE - 4)));   /* the list: the word 'movi' and its chunks */
    if (fseek(a->f, 0, SEEK_SET) || fwrite(h, 1, sizeof h, a->f) != sizeof h || fseek(a->f, 0, SEEK_END)) {
        snprintf(a->err, sizeof a->err, "cannot write the AVI headers (drive full?)");
        return 0;
    }
    return 1;
}

static int avi_chunk(Avi *a, const char *id, const void *p, uint32_t n, uint32_t flags)
{
    if (a->nidx == a->idx_cap) {
        if (a->idx_cap >= IDX_MAX) { snprintf(a->err, sizeof a->err, "the AVI index is full"); return 0; }
        uint32_t c = a->idx_cap ? a->idx_cap * 2 : 4096;
        uint8_t *q = (uint8_t *)realloc(a->idx, (size_t)c * 16);
        if (!q) { snprintf(a->err, sizeof a->err, "out of memory for the AVI index"); return 0; }
        a->idx = q; a->idx_cap = c;
    }
    uint8_t *e = a->idx + (size_t)a->nidx * 16;
    memcpy(e, id, 4); le32(e + 4, flags);
    le32(e + 8, (uint32_t)(a->pos - (HDR_SIZE - 4)));   /* from the 'movi' word */
    le32(e + 12, n);
    a->nidx++;
    uint8_t h[8];
    memcpy(h, id, 4); le32(h + 4, n);
    static const uint8_t pad = 0;
    if (!avi_write(a, h, 8) || !avi_write(a, p, n) || ((n & 1) && !avi_write(a, &pad, 1))) return 0;
    uint64_t now = host_ns();
    if (now - a->hdr_at > 2000000000ull) {   /* readable if cut short */
        a->hdr_at = now;
        if (!avi_put_headers(a, a->pos, a->pos)) return 0;
        fflush(a->f);
    }
    return 1;
}

static void *avi_open(const char *path, FILE *f, const RecFormat *fmt, char *err, size_t errn)
{
    (void)path;
    Avi *a = (Avi *)calloc(1, sizeof *a);
    if (a) a->jpg = jpeg_new(fmt->w, fmt->h, REC_AVI_QUALITY);
    if (a && a->jpg) {
        a->jmax = jpeg_max_size(fmt->w, fmt->h);
        a->jbuf = (uint8_t *)malloc(a->jmax);
    }
    if (!a || !a->jpg || !a->jbuf) {
        if (a) { jpeg_free(a->jpg); free(a); }
        fclose(f);
        snprintf(err, errn, "out of memory");
        return NULL;
    }
    a->f = f;
    a->fmt = *fmt;
    a->hdr_at = host_ns();
    uint8_t h[HDR_SIZE];
    avi_headers(a, h, HDR_SIZE);
    le32(h + HDR_SIZE - 8, 4);
    if (!avi_write(a, h, sizeof h)) {
        snprintf(err, errn, "%s", a->err);
        fclose(f); jpeg_free(a->jpg); free(a->jbuf); free(a);
        return NULL;
    }
    return a;
}

static int avi_video(void *e, const uint32_t *px)
{
    Avi *a = (Avi *)e;
    uint32_t n = 0;
    if (px) {
        n = (uint32_t)jpeg_encode(a->jpg, px, a->jbuf);
        if (n > a->video_max) a->video_max = n;
    }
    if (!avi_chunk(a, "00dc", a->jbuf, n, px ? 0x10 : 0)) return 0;   /* AVIIF_KEYFRAME: every JPEG is one */
    a->frames++;
    return 1;
}

static int avi_audio(void *e, const int16_t *s, uint32_t frames)
{
    Avi *a = (Avi *)e;
    if (!frames) return 1;
    uint32_t n = frames * 4;
    if (n > a->audio_max) a->audio_max = n;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "rec_avi.c writes the host's samples as they are: little-endian hosts only"
#endif
    if (!avi_chunk(a, "01wb", s, n, 0x10)) return 0;
    a->audio_bytes += n;
    return 1;
}

static uint64_t avi_size(void *e) { return ((Avi *)e)->pos; }
static const char *avi_error(void *e) { return ((Avi *)e)->err; }

static int avi_close(void *e)
{
    Avi *a = (Avi *)e;
    uint64_t movi_end = a->pos;
    uint8_t h[8];
    memcpy(h, "idx1", 4); le32(h + 4, a->nidx * 16);
    int ok = avi_write(a, h, 8) && avi_write(a, a->idx, (size_t)a->nidx * 16) && avi_put_headers(a, a->pos, movi_end);
    if (fclose(a->f)) ok = 0;
    jpeg_free(a->jpg);
    free(a->jbuf);
    free(a->idx);
    free(a);
    return ok;
}

const RecEncOps rec_avi_ops = {
    "MJPEG + PCM, AVI", ".avi", REC_AVI_MAX,
    avi_open, avi_video, avi_audio, avi_size, avi_close, avi_error,
};
