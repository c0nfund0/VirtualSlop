/* SPDX-License-Identifier: GPL-2.0-or-later */
/* jpeg_enc.c - see jpeg_enc.h. */
#include "host/jpeg_enc.h"
#include <stdlib.h>
#include <string.h>

/* T.81 Annex K.1: example quantisation tables, natural (row-major) order. */
static const uint8_t K1_LUMA[64] = {
    16, 11, 10, 16, 24, 40, 51, 61,     12, 12, 14, 19, 26, 58, 60, 55,
    14, 13, 16, 24, 40, 57, 69, 56,     14, 17, 22, 29, 51, 87, 80, 62,
    18, 22, 37, 56, 68, 109, 103, 77,   24, 35, 55, 64, 81, 104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99,
};
static const uint8_t K1_CHROMA[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,  18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,  47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,  99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,  99, 99, 99, 99, 99, 99, 99, 99,
};
/* zig-zag position k -> natural index (T.81 figure 5) */
static const uint8_t ZIGZAG[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};
/* T.81 Annex K.3: the typical Huffman tables (code counts per length 1-16, then the symbols) */
static const uint8_t DC_LUMA_BITS[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t DC_CHROMA_BITS[16] = { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 };
static const uint8_t DC_VALS[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
static const uint8_t AC_LUMA_BITS[16] = { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d };
static const uint8_t AC_LUMA_VALS[162] = {
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};
static const uint8_t AC_CHROMA_BITS[16] = { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77 };
static const uint8_t AC_CHROMA_VALS[162] = {
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa,
};

typedef struct { uint16_t code[256]; uint8_t len[256]; } Huff;

struct JpegEnc {
    int w, h;
    uint8_t dqt[2][64];      /* zig-zag order, as DQT carries them */
    float div[2][64];        /* natural order: 1 / (q * AAN scale * 8) */
    Huff dc[2], ac[2];
    /* the bit writer */
    uint8_t *o;
    uint32_t acc;
    int nacc;
    int pred[3];             /* DC predictors: Y, Cb, Cr */
};

/* T.81 Annex C: code lengths -> codes, by symbol. */
static void huff_build(Huff *t, const uint8_t bits[16], const uint8_t *vals)
{
    memset(t, 0, sizeof *t);
    unsigned code = 0, k = 0;
    for (int l = 1; l <= 16; l++) {
        for (int i = 0; i < bits[l - 1]; i++, k++) {
            t->code[vals[k]] = (uint16_t)code++;
            t->len[vals[k]] = (uint8_t)l;
        }
        code <<= 1;
    }
}

static void quant_build(JpegEnc *j, int c, const uint8_t base[64], int quality)
{
    /* AAN's output scale per frequency: cos(k*pi/16)*sqrt(2), 1 for k = 0 */
    static const float aan[8] = { 1.0f, 1.387039845f, 1.306562965f, 1.175875602f,
                                  1.0f, 0.785694958f, 0.541196100f, 0.275899379f };
    int scale = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    for (int i = 0; i < 64; i++) {
        int q = (base[i] * scale + 50) / 100;
        if (q < 1) q = 1;
        if (q > 255) q = 255;
        j->div[c][i] = 1.0f / ((float)q * aan[i >> 3] * aan[i & 7] * 8.0f);
    }
    for (int k = 0; k < 64; k++) {
        int q = (base[ZIGZAG[k]] * scale + 50) / 100;
        j->dqt[c][k] = (uint8_t)(q < 1 ? 1 : q > 255 ? 255 : q);
    }
}

JpegEnc *jpeg_new(int w, int h, int quality)
{
    if (w < 1 || h < 1 || w > 65535 || h > 65535) return NULL;
    JpegEnc *j = (JpegEnc *)calloc(1, sizeof *j);
    if (!j) return NULL;
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    j->w = w; j->h = h;
    quant_build(j, 0, K1_LUMA, quality);
    quant_build(j, 1, K1_CHROMA, quality);
    huff_build(&j->dc[0], DC_LUMA_BITS, DC_VALS);
    huff_build(&j->dc[1], DC_CHROMA_BITS, DC_VALS);
    huff_build(&j->ac[0], AC_LUMA_BITS, AC_LUMA_VALS);
    huff_build(&j->ac[1], AC_CHROMA_BITS, AC_CHROMA_VALS);
    return j;
}
void jpeg_free(JpegEnc *j) { free(j); }

/* Worst case per 8x8 block: 64 codes of at most 16 + 11 bits, every byte
 * stuffed (432 bytes); six blocks per 16x16 macroblock; the headers. */
size_t jpeg_max_size(int w, int h)
{
    size_t mw = ((size_t)w + 15) / 16, mh = ((size_t)h + 15) / 16;
    return mw * mh * 6 * 432 + 1024;
}

/* ---- bits: high bit first, 0xFF followed by a stuffed 0x00 */
static void put_bits(JpegEnc *j, uint32_t v, int n)
{
    j->acc = (j->acc << n) | (v & ((1u << n) - 1));
    j->nacc += n;
    while (j->nacc >= 8) {
        uint8_t b = (uint8_t)(j->acc >> (j->nacc - 8));
        *j->o++ = b;
        if (b == 0xFF) *j->o++ = 0;
        j->nacc -= 8;
    }
}
static void flush_bits(JpegEnc *j)
{
    if (j->nacc) put_bits(j, 0x7F, 8 - j->nacc);   /* pad with 1 bits */
    j->acc = 0;
}

/* T.81 Annex A.3.3 (F.1.2.1.1): the magnitude category of v and its bits */
static int category(int v)
{
    unsigned a = (unsigned)(v < 0 ? -v : v);
    int n = 0;
    while (a) { n++; a >>= 1; }
    return n;
}
static void put_value(JpegEnc *j, int v, int n)
{
    if (n) put_bits(j, (uint32_t)(v < 0 ? v - 1 : v), n);
}

/* AAN forward DCT of 8 values with stride s (in place). */
static void fdct8(float *d, int s)
{
    float t0 = d[0] + d[7 * s], t7 = d[0] - d[7 * s];
    float t1 = d[s] + d[6 * s], t6 = d[s] - d[6 * s];
    float t2 = d[2 * s] + d[5 * s], t5 = d[2 * s] - d[5 * s];
    float t3 = d[3 * s] + d[4 * s], t4 = d[3 * s] - d[4 * s];
    float t10 = t0 + t3, t13 = t0 - t3, t11 = t1 + t2, t12 = t1 - t2;
    d[0] = t10 + t11;
    d[4 * s] = t10 - t11;
    float z1 = (t12 + t13) * 0.707106781f;
    d[2 * s] = t13 + z1;
    d[6 * s] = t13 - z1;
    t10 = t4 + t5; t11 = t5 + t6; t12 = t6 + t7;
    float z5 = (t10 - t12) * 0.382683433f;
    float z2 = 0.541196100f * t10 + z5, z4 = 1.306562965f * t12 + z5, z3 = t11 * 0.707106781f;
    float z11 = t7 + z3, z13 = t7 - z3;
    d[5 * s] = z13 + z2;
    d[3 * s] = z13 - z2;
    d[s] = z11 + z4;
    d[7 * s] = z11 - z4;
}

/* One 8x8 block (level-shifted samples, natural order): DCT, quantise,
 * Huffman-code with table set c (0 luma, 1 chroma) and predictor p. */
static void block(JpegEnc *j, float *b, int c, int p)
{
    for (int r = 0; r < 8; r++) fdct8(b + 8 * r, 1);
    for (int col = 0; col < 8; col++) fdct8(b + col, 8);
    int q[64];
    for (int k = 0; k < 64; k++) {
        float f = b[ZIGZAG[k]] * j->div[c][ZIGZAG[k]];
        q[k] = (int)(f < 0 ? f - 0.5f : f + 0.5f);
    }
    int diff = q[0] - j->pred[p];
    j->pred[p] = q[0];
    int n = category(diff);
    put_bits(j, j->dc[c].code[n], j->dc[c].len[n]);
    put_value(j, diff, n);
    const Huff *ac = &j->ac[c];
    int last = 63;
    while (last > 0 && !q[last]) last--;
    int run = 0;
    for (int k = 1; k <= last; k++) {
        if (!q[k]) { run++; continue; }
        while (run > 15) { put_bits(j, ac->code[0xF0], ac->len[0xF0]); run -= 16; }   /* ZRL */
        n = category(q[k]);
        int sym = run << 4 | n;
        put_bits(j, ac->code[sym], ac->len[sym]);
        put_value(j, q[k], n);
        run = 0;
    }
    if (last < 63) put_bits(j, ac->code[0x00], ac->len[0x00]);   /* EOB */
}

static uint8_t *put16(uint8_t *o, unsigned v) { o[0] = (uint8_t)(v >> 8); o[1] = (uint8_t)v; return o + 2; }
static uint8_t *dht(uint8_t *o, int cls_id, const uint8_t bits[16], const uint8_t *vals)
{
    int n = 0;
    for (int i = 0; i < 16; i++) n += bits[i];
    *o++ = 0xFF; *o++ = 0xC4;
    o = put16(o, (unsigned)(2 + 1 + 16 + n));
    *o++ = (uint8_t)cls_id;
    memcpy(o, bits, 16); o += 16;
    memcpy(o, vals, (size_t)n);
    return o + n;
}

static uint8_t *headers(JpegEnc *j, uint8_t *o)
{
    *o++ = 0xFF; *o++ = 0xD8;                      /* SOI */
    for (int c = 0; c < 2; c++) {                  /* DQT, 8-bit */
        *o++ = 0xFF; *o++ = 0xDB;
        o = put16(o, 67);
        *o++ = (uint8_t)c;
        memcpy(o, j->dqt[c], 64); o += 64;
    }
    *o++ = 0xFF; *o++ = 0xC0;                      /* SOF0: 8 bits, 3 components */
    o = put16(o, 17);
    *o++ = 8;
    o = put16(o, (unsigned)j->h);
    o = put16(o, (unsigned)j->w);
    *o++ = 3;
    *o++ = 1; *o++ = 0x22; *o++ = 0;               /* Y: 2x2 sampling, table 0 */
    *o++ = 2; *o++ = 0x11; *o++ = 1;               /* Cb */
    *o++ = 3; *o++ = 0x11; *o++ = 1;               /* Cr */
    o = dht(o, 0x00, DC_LUMA_BITS, DC_VALS);
    o = dht(o, 0x10, AC_LUMA_BITS, AC_LUMA_VALS);
    o = dht(o, 0x01, DC_CHROMA_BITS, DC_VALS);
    o = dht(o, 0x11, AC_CHROMA_BITS, AC_CHROMA_VALS);
    *o++ = 0xFF; *o++ = 0xDA;                      /* SOS */
    o = put16(o, 12);
    *o++ = 3;
    *o++ = 1; *o++ = 0x00;
    *o++ = 2; *o++ = 0x11;
    *o++ = 3; *o++ = 0x11;
    *o++ = 0; *o++ = 63; *o++ = 0;
    return o;
}

size_t jpeg_encode(JpegEnc *j, const uint32_t *px, uint8_t *out)
{
    j->o = headers(j, out);
    j->acc = 0; j->nacc = 0;
    j->pred[0] = j->pred[1] = j->pred[2] = 0;
    float y[4][64], cb[64], cr[64];
    for (int my = 0; my < j->h; my += 16)
        for (int mx = 0; mx < j->w; mx += 16) {
            memset(cb, 0, sizeof cb);
            memset(cr, 0, sizeof cr);
            for (int r = 0; r < 16; r++) {
                int sy = my + r < j->h ? my + r : j->h - 1;   /* edges repeated */
                const uint32_t *row = px + (size_t)sy * (size_t)j->w;
                for (int c = 0; c < 16; c++) {
                    int sx = mx + c < j->w ? mx + c : j->w - 1;
                    uint32_t v = row[sx];
                    float R = (float)((v >> 16) & 255), G = (float)((v >> 8) & 255), B = (float)(v & 255);
                    y[(r >> 3) * 2 + (c >> 3)][(r & 7) * 8 + (c & 7)] = 0.299f * R + 0.587f * G + 0.114f * B - 128.0f;
                    int ci = (r >> 1) * 8 + (c >> 1);
                    cb[ci] += 0.25f * (-0.168736f * R - 0.331264f * G + 0.5f * B);
                    cr[ci] += 0.25f * (0.5f * R - 0.418688f * G - 0.081312f * B);
                }
            }
            for (int k = 0; k < 4; k++) block(j, y[k], 0, 0);
            block(j, cb, 1, 1);
            block(j, cr, 1, 2);
        }
    flush_bits(j);
    *j->o++ = 0xFF; *j->o++ = 0xD9;               /* EOI */
    return (size_t)(j->o - out);
}
