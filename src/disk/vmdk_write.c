/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vmdk_write.c - see vmdk_write.h. Layout from VMware's "Virtual Disk
 * Format 5.0" (hosted sparse extents, stream-optimized compressed). */
#include "disk/vmdk_write.h"
#include "disk/deflate.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VW_SEC      512u
#define VW_GSECS    (VMDK_GRAIN / VW_SEC)       /* 128 */
#define VW_OVERHEAD VW_GSECS                    /* the first grain's sector */
#define VW_GT_SECS  (VMDK_GTES * 4 / VW_SEC)    /* 4 */
#define VW_ZMAX     (12 + defl_bound(VMDK_GRAIN) + VW_SEC)
enum { VW_MARK_EOS, VW_MARK_GT, VW_MARK_GD, VW_MARK_FOOTER };

struct VmdkW {
    VmdkOut out;
    void *ctx;
    uint64_t sectors, ngrains, g, written;
    uint64_t at;                  /* sectors of the file so far */
    uint32_t *gd;                 /* the grain directory: each table's sector, 0 none */
    uint64_t ngd;
    uint32_t gt[VMDK_GTES];       /* the table being filled */
    int gt_used;
    uint8_t hdr[VW_SEC];
    DeflWork *dw;
    uint8_t *z;                   /* one grain: marker and zlib stream */
};

#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 3, 4)))
#elif defined(__GNUC__)
__attribute__((format(printf, 3, 4)))
#endif
static int vw_fail(char *err, size_t errn, const char *fmt, ...);
static int vw_fail(char *err, size_t errn, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(err, errn, fmt, a);
    va_end(a);
    return 0;
}
static void vw_le32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void vw_le64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static int vw_put(VmdkW *w, const void *p, size_t n, char *err, size_t errn)   /* n: whole sectors */
{
    if (!w->out(w->ctx, p, n)) return vw_fail(err, errn, "cannot write the VMDK");
    w->at += n / VW_SEC;
    return 1;
}
static int vw_marker(VmdkW *w, uint64_t val, uint32_t type, char *err, size_t errn)
{
    uint8_t m[VW_SEC];
    memset(m, 0, sizeof m);
    vw_le64(m, val);
    vw_le32(m + 12, type);
    return vw_put(w, m, sizeof m, err, errn);
}
static int vw_name_ok(const char *s)
{
    if (!*s || strlen(s) > 200) return 0;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '.' || *s == '-' || *s == '_')) return 0;
    return 1;
}

VmdkW *vmdkw_open(uint64_t bytes, const char *name, int ide, uint32_t cid, VmdkOut out, void *ctx, char *err, size_t errn)
{
    if (!bytes || bytes % VW_SEC || bytes > VMDK_MAX_BYTES) { vw_fail(err, errn, "a disk of %llu bytes is not written as a VMDK", (unsigned long long)bytes); return NULL; }
    if (!vw_name_ok(name)) { vw_fail(err, errn, "a bad VMDK file name"); return NULL; }
    VmdkW *w = (VmdkW *)calloc(1, sizeof *w);
    if (!w) { vw_fail(err, errn, "out of memory"); return NULL; }
    w->out = out;
    w->ctx = ctx;
    w->sectors = bytes / VW_SEC;
    w->ngrains = (bytes + VMDK_GRAIN - 1) / VMDK_GRAIN;
    w->ngd = (w->ngrains + VMDK_GTES - 1) / VMDK_GTES;
    w->gd = (uint32_t *)calloc((size_t)w->ngd, 4);
    w->z = (uint8_t *)malloc(VW_ZMAX);
    w->dw = defl_new();
    if (!w->gd || !w->z || !w->dw) { vmdkw_free(w); vw_fail(err, errn, "out of memory"); return NULL; }
    /* the header (the footer is it again, with the directory's sector) */
    uint8_t *h = w->hdr;
    memcpy(h, "KDMV", 4);
    vw_le32(h + 4, 3);                                  /* version */
    vw_le32(h + 8, 1u | 1u << 16 | 1u << 17);           /* newline test valid, compressed grains, markers */
    vw_le64(h + 12, w->sectors);                        /* capacity */
    vw_le64(h + 20, VW_GSECS);                          /* grain size */
    vw_le64(h + 28, 1);                                 /* descriptor offset */
    vw_le64(h + 36, VMDK_DESC_SECS);                    /* descriptor size */
    vw_le32(h + 44, VMDK_GTES);                         /* entries per grain table */
    vw_le64(h + 48, 0);                                 /* no redundant directory */
    vw_le64(h + 56, UINT64_MAX);                        /* the directory: in the footer */
    vw_le64(h + 64, VW_OVERHEAD);
    h[72] = 0;                                          /* clean */
    h[73] = '\n'; h[74] = ' '; h[75] = '\r'; h[76] = '\n';
    h[77] = 1; h[78] = 0;                               /* deflate */
    /* the descriptor */
    static const char fmt[] =
        "# Disk DescriptorFile\n"
        "version=1\n"
        "CID=%08x\n"
        "parentCID=ffffffff\n"
        "createType=\"streamOptimized\"\n"
        "\n"
        "# Extent description\n"
        "RW %llu SPARSE \"%s\"\n"
        "\n"
        "# The Disk Data Base\n"
        "#DDB\n"
        "\n"
        "ddb.virtualHWVersion = \"4\"\n"
        "ddb.adapterType = \"%s\"\n"
        "ddb.geometry.cylinders = \"%llu\"\n"
        "ddb.geometry.heads = \"%u\"\n"
        "ddb.geometry.sectors = \"63\"\n";
    unsigned heads = ide ? 16 : 255;
    uint64_t cyl = w->sectors / (heads * 63ull);
    if (cyl > (ide ? 16383u : 65535u)) cyl = ide ? 16383u : 65535u;
    if (!cyl) cyl = 1;
    char *d = (char *)calloc(VMDK_DESC_SECS, VW_SEC);
    if (!d) { vmdkw_free(w); vw_fail(err, errn, "out of memory"); return NULL; }
    int len = snprintf(d, VMDK_DESC_SECS * VW_SEC, fmt, cid == UINT32_MAX ? 1u : cid, (unsigned long long)w->sectors, name,
                       ide ? "ide" : "lsilogic", (unsigned long long)cyl, heads);
    int ok = len > 0 && len < (int)(VMDK_DESC_SECS * VW_SEC);
    if (!ok) vw_fail(err, errn, "the VMDK's descriptor is too long");
    ok = ok && vw_put(w, h, VW_SEC, err, errn) && vw_put(w, d, VMDK_DESC_SECS * VW_SEC, err, errn);
    free(d);
    if (ok) {   /* zeros up to the first grain */
        uint8_t zero[VW_SEC];
        memset(zero, 0, sizeof zero);
        while (ok && w->at < VW_OVERHEAD) ok = vw_put(w, zero, sizeof zero, err, errn);
    }
    if (!ok) { vmdkw_free(w); return NULL; }
    return w;
}

static int vw_flush_gt(VmdkW *w, char *err, size_t errn)
{
    uint64_t t = (w->g - 1) / VMDK_GTES;
    if (w->gt_used) {
        if (w->at + 1 > UINT32_MAX) return vw_fail(err, errn, "the VMDK grows past 2 TB");
        if (!vw_marker(w, VW_GT_SECS, VW_MARK_GT, err, errn)) return 0;
        uint8_t b[VMDK_GTES * 4];
        for (int i = 0; i < VMDK_GTES; i++) vw_le32(b + 4 * i, w->gt[i]);
        w->gd[t] = (uint32_t)w->at;
        if (!vw_put(w, b, sizeof b, err, errn)) return 0;
    }
    memset(w->gt, 0, sizeof w->gt);
    w->gt_used = 0;
    return 1;
}

int vmdkw_grain(VmdkW *w, const uint8_t *data, char *err, size_t errn)
{
    if (w->g >= w->ngrains) return vw_fail(err, errn, "more grains than the disk has");
    int zero = 1;
    for (size_t i = 0; data && i < VMDK_GRAIN && zero; i += 8) {
        uint64_t x;
        memcpy(&x, data + i, 8);
        zero = !x;
    }
    if (!zero) {
        size_t n = defl_zlib(w->dw, data, VMDK_GRAIN, w->z + 12, VW_ZMAX - 12);
        if (!n) return vw_fail(err, errn, "cannot compress a grain");
        vw_le64(w->z, w->g * VW_GSECS);
        vw_le32(w->z + 8, (uint32_t)n);
        size_t tot = (12 + n + VW_SEC - 1) / VW_SEC * VW_SEC;
        memset(w->z + 12 + n, 0, tot - 12 - n);
        if (w->at > UINT32_MAX) return vw_fail(err, errn, "the VMDK grows past 2 TB");
        w->gt[w->g % VMDK_GTES] = (uint32_t)w->at;
        w->gt_used = 1;
        if (!vw_put(w, w->z, tot, err, errn)) return 0;
        w->written++;
    }
    w->g++;
    if (w->g % VMDK_GTES == 0 || w->g == w->ngrains) return vw_flush_gt(w, err, errn);
    return 1;
}

int vmdkw_close(VmdkW *w, char *err, size_t errn)
{
    int ok = 1;
    if (w->g != w->ngrains) ok = vw_fail(err, errn, "the VMDK ends before its last grain");
    uint64_t gds = (w->ngd * 4 + VW_SEC - 1) / VW_SEC;
    uint8_t *b = ok ? (uint8_t *)calloc((size_t)gds, VW_SEC) : NULL;
    if (ok && !b) ok = vw_fail(err, errn, "out of memory");
    ok = ok && vw_marker(w, gds, VW_MARK_GD, err, errn);
    uint64_t gd_at = w->at;
    if (ok) {
        for (uint64_t i = 0; i < w->ngd; i++) vw_le32(b + 4 * i, w->gd[i]);
        ok = vw_put(w, b, (size_t)gds * VW_SEC, err, errn);
    }
    free(b);
    ok = ok && vw_marker(w, 1, VW_MARK_FOOTER, err, errn);
    if (ok) {
        uint8_t f[VW_SEC];
        memcpy(f, w->hdr, sizeof f);
        vw_le64(f + 56, gd_at);
        ok = vw_put(w, f, sizeof f, err, errn);
    }
    ok = ok && vw_marker(w, 0, VW_MARK_EOS, err, errn);
    vmdkw_free(w);
    return ok;
}

void vmdkw_free(VmdkW *w)
{
    if (!w) return;
    defl_free(w->dw);
    free(w->z);
    free(w->gd);
    free(w);
}

uint64_t vmdkw_grains(const VmdkW *w, uint64_t *written)
{
    if (written) *written = w->written;
    return w->g;
}
