/* SPDX-License-Identifier: GPL-3.0-or-later */
/* img_read.c - see img_read.h. */
#include "disk/img_read.h"
#include "disk/inflate.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEC 512u
#define GD_AT_END 0xFFFFFFFFFFFFFFFFull

/* one hosted sparse extent (monolithicSparse, streamOptimized) */
typedef struct {
    ImgSrc src;
    uint64_t sectors;      /* capacity */
    uint32_t grain;        /* sectors */
    uint32_t gtes;         /* entries per grain table */
    uint32_t ngd;
    uint32_t *gd;          /* grain table sectors; 0 none */
    int compressed;
    int64_t gt_at;         /* the grain table in gt[]: its index; -1 none */
    uint32_t *gt;
    uint64_t grain_at;     /* the grain in gbuf: its number; UINT64_MAX none */
    uint8_t *gbuf, *zbuf;
    uint32_t zmax;
} Sparse;

enum { EXT_FLAT, EXT_ZERO, EXT_SPARSE };
typedef struct {
    int type;
    uint64_t start, sectors;   /* in the disk */
    ImgSrc src;
    uint64_t base;             /* FLAT: where the extent starts in its file, bytes */
    Sparse *sp;
} ImgExt;

struct Img {
    int kind;
    uint64_t size;
    ImgSrc src;
    ImgExt ext[IMG_EXTENTS];   /* VMDK: one, or a descriptor's */
    int next;
    uint32_t *map;             /* VHD dynamic: BAT (sectors); VDI: block map */
    uint32_t nmap, bsize;
    uint64_t data_skip;        /* VHD: the sector bitmap before each block's data; VDI: where blocks start */
};

#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 3, 4)))
#elif defined(__GNUC__)
__attribute__((format(printf, 3, 4)))
#endif
static int im_fail(char *err, size_t errn, const char *fmt, ...);
static int im_fail(char *err, size_t errn, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(err, errn, fmt, a);
    va_end(a);
    return 0;
}
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static int pow2(uint64_t v) { return v && !(v & (v - 1)); }

/* n bytes at off of src, inside it */
static int im_pread(const ImgSrc *s, uint64_t off, void *buf, uint64_t n, char *err, size_t errn)
{
    if (off > s->size || n > s->size - off) return im_fail(err, errn, "the image is cut short (it needs %llu bytes at %llu, it has %llu)",
                                                           (unsigned long long)n, (unsigned long long)off, (unsigned long long)s->size);
    uint8_t *b = (uint8_t *)buf;
    while (n) {
        uint32_t k = n > (1u << 30) ? 1u << 30 : (uint32_t)n;
        if (!s->pread(s->ctx, off, b, k)) return im_fail(err, errn, "cannot read the image at %llu", (unsigned long long)off);
        off += k; b += k; n -= k;
    }
    return 1;
}
/* a table of n 32-bit entries at off, malloc'ed, in host order */
static uint32_t *im_table(const ImgSrc *s, uint64_t off, uint32_t n, int big, char *err, size_t errn)
{
    if (!n || n > IMG_TABLE_MAX) { im_fail(err, errn, "a table of %u entries", n); return NULL; }
    uint32_t *t = (uint32_t *)malloc((size_t)n * 4);
    if (!t) { im_fail(err, errn, "out of memory"); return NULL; }
    if (!im_pread(s, off, t, (uint64_t)n * 4, err, errn)) { free(t); return NULL; }
    for (uint32_t i = 0; i < n; i++) t[i] = big ? be32((uint8_t *)&t[i]) : le32((uint8_t *)&t[i]);
    return t;
}

/* ------------------------------------------------------------ VMDK sparse */
static void sp_free(Sparse *sp)
{
    if (!sp) return;
    free(sp->gd); free(sp->gt); free(sp->gbuf); free(sp->zbuf);
    free(sp);
}
/* a descriptor (embedded or a file) naming a parent: a snapshot's delta */
static int vmdk_has_parent(const char *d)
{
    const char *p = strstr(d, "parentCID");
    if (!p) return 0;
    p += 9;
    while (*p == ' ' || *p == '=') p++;
    return strncmp(p, "ffffffff", 8) != 0;
}
static Sparse *sp_open(const ImgSrc *src, uint64_t max_bytes, int *stream, char *err, size_t errn)
{
    uint8_t h[SEC];
    if (!im_pread(src, 0, h, SEC, err, errn)) return NULL;
    if (memcmp(h, "KDMV", 4)) { im_fail(err, errn, "not a VMDK sparse extent"); return NULL; }
    uint32_t ver = le32(h + 4), flags = le32(h + 8), gtes = le32(h + 44);
    uint64_t cap = le64(h + 12), grain = le64(h + 20), doff = le64(h + 28), dsz = le64(h + 36), gdo = le64(h + 56);
    uint16_t alg = (uint16_t)(h[77] | h[78] << 8);
    if (ver < 1 || ver > 3) { im_fail(err, errn, "VMDK version %u is not read", ver); return NULL; }
    if (!cap || cap > max_bytes / SEC) { im_fail(err, errn, "the VMDK's capacity (%llu sectors) is larger than the %llu bytes it may have",
                                                 (unsigned long long)cap, (unsigned long long)max_bytes); return NULL; }
    if (!pow2(grain) || grain < 8 || grain > 2048) { im_fail(err, errn, "the VMDK's grain size (%llu sectors) is not read", (unsigned long long)grain); return NULL; }
    if (!pow2(gtes) || gtes < 128 || gtes > 4096) { im_fail(err, errn, "the VMDK's grain table size (%u) is not read", gtes); return NULL; }
    int comp = (flags >> 16) & 1;
    if (comp && alg != 1) { im_fail(err, errn, "the VMDK is compressed with method %u: only deflate is read", alg); return NULL; }
    *stream = comp && ((flags >> 17) & 1);
    if (dsz && doff) {   /* the embedded descriptor: refuse a delta */
        if (dsz > IMG_DESC_MAX / SEC) { im_fail(err, errn, "the VMDK's descriptor is too large"); return NULL; }
        char *d = (char *)calloc(1, (size_t)dsz * SEC + 1);
        if (!d) { im_fail(err, errn, "out of memory"); return NULL; }
        int ok = doff <= UINT64_MAX / SEC ? im_pread(src, doff * SEC, d, dsz * SEC, err, errn)
                                          : im_fail(err, errn, "the VMDK's descriptor is past its end");
        int parent = ok && vmdk_has_parent(d);
        free(d);
        if (!ok) return NULL;
        if (parent) { im_fail(err, errn, "the VMDK is a snapshot's delta of another disk (it names a parent): export the VM again with its snapshots merged"); return NULL; }
    }
    if (gdo == GD_AT_END) {   /* streamOptimized: the footer, a copy of the header, is 1024 bytes before the end */
        uint8_t f[SEC];
        if (src->size < 3 * SEC || !im_pread(src, src->size - 2 * SEC, f, SEC, err, errn) || memcmp(f, "KDMV", 4)) {
            if (!err[0]) im_fail(err, errn, "the streamOptimized VMDK has no footer (is the file whole?)");
            return NULL;
        }
        gdo = le64(f + 56);
        if (le64(f + 12) != cap || le64(f + 20) != grain || le32(f + 44) != gtes) { im_fail(err, errn, "the VMDK's footer does not match its header"); return NULL; }
    }
    uint64_t span = grain * gtes;
    uint64_t ngd = (cap + span - 1) / span;
    if (ngd > IMG_TABLE_MAX) { im_fail(err, errn, "the VMDK has too many grain tables"); return NULL; }
    if (!gdo || gdo > UINT64_MAX / SEC) { im_fail(err, errn, "the VMDK has no grain directory"); return NULL; }
    Sparse *sp = (Sparse *)calloc(1, sizeof *sp);
    if (!sp) { im_fail(err, errn, "out of memory"); return NULL; }
    sp->src = *src;
    sp->sectors = cap;
    sp->grain = (uint32_t)grain;
    sp->gtes = gtes;
    sp->ngd = (uint32_t)ngd;
    sp->compressed = comp;
    sp->gt_at = -1;
    sp->grain_at = UINT64_MAX;
    sp->zmax = (uint32_t)(grain * SEC + 4096);   /* deflate's worst case for a grain, and a margin */
    sp->gd = im_table(src, gdo * SEC, sp->ngd, 0, err, errn);
    sp->gt = (uint32_t *)malloc((size_t)gtes * 4);
    sp->gbuf = (uint8_t *)malloc((size_t)grain * SEC);
    sp->zbuf = comp ? (uint8_t *)malloc(sp->zmax + 16) : NULL;
    if (!sp->gd || !sp->gt || !sp->gbuf || (comp && !sp->zbuf)) {
        if (!err[0]) im_fail(err, errn, "out of memory");
        sp_free(sp);
        return NULL;
    }
    return sp;
}
/* the grain table entry for grain g (0 none) */
static int sp_gte(Sparse *sp, uint64_t g, uint32_t *out, char *err, size_t errn)
{
    uint64_t t = g / sp->gtes;
    if (t >= sp->ngd) return im_fail(err, errn, "a grain past the VMDK's end");
    if (!sp->gd[t]) { *out = 0; return 1; }
    if ((int64_t)t != sp->gt_at) {
        sp->gt_at = -1;
        uint32_t *nt = im_table(&sp->src, (uint64_t)sp->gd[t] * SEC, sp->gtes, 0, err, errn);
        if (!nt) return 0;
        memcpy(sp->gt, nt, (size_t)sp->gtes * 4);
        free(nt);
        sp->gt_at = (int64_t)t;
    }
    *out = sp->gt[g % sp->gtes];
    return 1;
}
/* grain g into gbuf (compressed) */
static int sp_grain(Sparse *sp, uint64_t g, uint32_t gte, char *err, size_t errn)
{
    if (sp->grain_at == g) return 1;
    sp->grain_at = UINT64_MAX;
    uint64_t off = (uint64_t)gte * SEC;
    uint8_t m[12];
    if (!im_pread(&sp->src, off, m, 12, err, errn)) return 0;
    uint64_t lba = le64(m);
    uint32_t n = le32(m + 8);
    if (lba != g * sp->grain) return im_fail(err, errn, "a VMDK grain's marker names sector %llu where grain %llu belongs", (unsigned long long)lba, (unsigned long long)g);
    if (!n || n > sp->zmax) return im_fail(err, errn, "a VMDK grain of %u compressed bytes", n);
    if (!im_pread(&sp->src, off + 12, sp->zbuf, n, err, errn)) return 0;
    size_t got = 0;
    char ie[200];
    int wrap = n >= 2 && (sp->zbuf[0] & 15) == 8 && ((unsigned)sp->zbuf[0] << 8 | sp->zbuf[1]) % 31 == 0 ? INFL_ZLIB : INFL_RAW;
    if (!infl_mem(sp->zbuf, n, wrap, sp->gbuf, (size_t)sp->grain * SEC, &got, ie, sizeof ie))
        return im_fail(err, errn, "VMDK grain %llu: %s", (unsigned long long)g, ie);
    memset(sp->gbuf + got, 0, (size_t)sp->grain * SEC - got);   /* the last grain may be short */
    sp->grain_at = g;
    return 1;
}
static int sp_read(Sparse *sp, uint64_t off, uint8_t *buf, uint32_t n, char *err, size_t errn)
{
    uint64_t gb = (uint64_t)sp->grain * SEC;
    while (n) {
        uint64_t g = off / gb, in = off % gb;
        uint32_t k = gb - in < n ? (uint32_t)(gb - in) : n;
        uint32_t gte;
        if (!sp_gte(sp, g, &gte, err, errn)) return 0;
        if (gte <= 1) memset(buf, 0, k);   /* 0: not allocated; 1: a zeroed grain */
        else if (sp->compressed) {
            if (!sp_grain(sp, g, gte, err, errn)) return 0;
            memcpy(buf, sp->gbuf + in, k);
        } else if (!im_pread(&sp->src, (uint64_t)gte * SEC + in, buf, k, err, errn)) return 0;
        off += k; buf += k; n -= k;
    }
    return 1;
}
static uint64_t sp_allocated(Sparse *sp, uint64_t block)
{
    uint64_t gb = (uint64_t)sp->grain * SEC, last = UINT64_MAX, n = 0;
    char e[100];
    for (uint64_t g = 0; g * sp->grain < sp->sectors; g++) {
        uint32_t gte;
        if (g % sp->gtes == 0 && !sp->gd[g / sp->gtes]) { g += sp->gtes - 1; continue; }
        if (!sp_gte(sp, g, &gte, e, sizeof e)) return sp->sectors * SEC;   /* the copy will say why */
        if (gte <= 1) continue;
        for (uint64_t b = g * gb / block; b <= (g * gb + gb - 1) / block; b++) if (b != last) { n++; last = b; }
    }
    return n * block;
}

/* ------------------------------------------------------------ VMDK descriptor */
/* "RW 4192256 FLAT "name-flat.vmdk" 0" and friends: one extent */
static int desc_extent(Img *im, const char *line, uint64_t max_bytes, ImgExtentFn fn, void *ctx, char *err, size_t errn)
{
    char acc[16], type[16], name[260];
    unsigned long long sectors, off = 0;
    int k = sscanf(line, "%15s %llu %15s \"%259[^\"]\" %llu", acc, &sectors, type, name, &off);
    if (k < 3) return im_fail(err, errn, "the VMDK descriptor's extent line is not read: %.60s", line);
    if (strcmp(acc, "RW") && strcmp(acc, "RDONLY") && strcmp(acc, "NOACCESS")) return im_fail(err, errn, "the VMDK descriptor's extent line is not read: %.60s", line);
    if (im->next >= IMG_EXTENTS) return im_fail(err, errn, "the VMDK has more than %d extents", IMG_EXTENTS);
    if (!sectors || sectors > max_bytes / SEC || im->size / SEC > max_bytes / SEC - sectors)
        return im_fail(err, errn, "the VMDK's extents are larger than the %llu bytes it may have", (unsigned long long)max_bytes);
    ImgExt *e = &im->ext[im->next];
    memset(e, 0, sizeof *e);
    e->start = im->size / SEC;
    e->sectors = sectors;
    if (!strcmp(type, "ZERO")) e->type = EXT_ZERO;
    else if (!strcmp(type, "FLAT") || !strcmp(type, "SPARSE")) {
        if (k < 4) return im_fail(err, errn, "the VMDK descriptor's %s extent names no file", type);
        if (!fn || !fn(ctx, name, &e->src, err, errn)) { if (!err[0]) im_fail(err, errn, "the extent %.80s is not in the package", name); return 0; }
        if (!strcmp(type, "FLAT")) {
            e->type = EXT_FLAT;
            if (off > UINT64_MAX / SEC || off * SEC > e->src.size || sectors * SEC > e->src.size - off * SEC)
                return im_fail(err, errn, "the extent %.80s is smaller than the descriptor says", name);
            e->base = off * SEC;
        } else {
            int stream;
            e->type = EXT_SPARSE;
            if (!(e->sp = sp_open(&e->src, sectors * SEC, &stream, err, errn))) return 0;
            if (e->sp->sectors != sectors) return im_fail(err, errn, "the extent %.80s does not have the size the descriptor says", name);
        }
    } else return im_fail(err, errn, "VMDK extents of type %.15s are not read (only FLAT, SPARSE and ZERO)", type);
    im->next++;
    im->size += sectors * SEC;
    return 1;
}
static int desc_open(Img *im, uint64_t max_bytes, ImgExtentFn fn, void *ctx, char *err, size_t errn)
{
    if (im->src.size > IMG_DESC_MAX) return im_fail(err, errn, "the VMDK descriptor is larger than %u KB", IMG_DESC_MAX >> 10);
    char *d = (char *)calloc(1, (size_t)im->src.size + 1);
    if (!d) return im_fail(err, errn, "out of memory");
    int ok = im_pread(&im->src, 0, d, im->src.size, err, errn);
    char *z = ok ? (char *)memchr(d, 0, (size_t)im->src.size) : NULL;   /* padding after the text */
    for (char *q = z; q && q < d + im->src.size; q++) if (*q) { ok = im_fail(err, errn, "the VMDK descriptor holds a NUL byte"); break; }
    if (ok && vmdk_has_parent(d)) ok = im_fail(err, errn, "the VMDK is a snapshot's delta of another disk (it names a parent): export the VM again with its snapshots merged");
    for (char *l = d; ok && l && *l; ) {
        char *nl = strchr(l, '\n');
        if (nl) *nl = 0;
        while (*l == ' ' || *l == '\t') l++;
        if (!strncmp(l, "RW ", 3) || !strncmp(l, "RDONLY ", 7) || !strncmp(l, "NOACCESS ", 9)) ok = desc_extent(im, l, max_bytes, fn, ctx, err, errn);
        l = nl ? nl + 1 : NULL;
    }
    free(d);
    if (ok && !im->next) ok = im_fail(err, errn, "the VMDK descriptor names no extent");
    return ok;
}

/* ------------------------------------------------------------ VHD, VDI */
static int vhd_open(Img *im, const uint8_t *foot, uint64_t max_bytes, char *err, size_t errn)
{
    uint32_t sum = 0;
    for (int i = 0; i < 512; i++) if (i < 64 || i >= 68) sum += foot[i];
    if (~sum != be32(foot + 64)) return im_fail(err, errn, "the VHD's footer checksum does not match (the file is damaged)");
    uint32_t type = be32(foot + 60);
    uint64_t size = be64(foot + 48);
    if (!size || size % SEC || size > max_bytes) return im_fail(err, errn, "the VHD's size (%llu) is not usable or larger than the %llu bytes it may have",
                                                                (unsigned long long)size, (unsigned long long)max_bytes);
    im->size = size;
    if (type == 2) {
        if (size > im->src.size - SEC) return im_fail(err, errn, "the fixed VHD is smaller than its footer says");
        im->kind = IMG_VHD_FIXED;
        return 1;
    }
    if (type == 4) return im_fail(err, errn, "the VHD is a differencing disk (a snapshot of another): export it merged");
    if (type != 3) return im_fail(err, errn, "VHD disk type %u is not read", type);
    uint8_t dh[1024];
    uint64_t doff = be64(foot + 16);
    if (!im_pread(&im->src, doff, dh, sizeof dh, err, errn)) return 0;
    if (memcmp(dh, "cxsparse", 8)) return im_fail(err, errn, "the dynamic VHD has no dynamic header");
    uint64_t bat = be64(dh + 16);
    uint32_t n = be32(dh + 28), bs = be32(dh + 32);
    if (!pow2(bs) || bs < SEC * 8 || bs > (256u << 20)) return im_fail(err, errn, "the VHD's block size (%u) is not read", bs);
    if ((uint64_t)n * bs < size) return im_fail(err, errn, "the VHD's block table is smaller than the disk");
    if (!(im->map = im_table(&im->src, bat, n, 1, err, errn))) return 0;
    im->nmap = n;
    im->bsize = bs;
    im->data_skip = ((uint64_t)bs / SEC / 8 + SEC - 1) / SEC * SEC;   /* the sector bitmap */
    im->kind = IMG_VHD_DYNAMIC;
    return 1;
}
static int vdi_open_img(Img *im, const uint8_t *h, uint64_t max_bytes, char *err, size_t errn)
{
    uint32_t ver = le32(h + 0x44), type = le32(h + 0x4C);
    if (ver >> 16 != 1) return im_fail(err, errn, "VDI version %u.%u is not read", ver >> 16, ver & 0xFFFF);
    if (type == 3 || type == 4) return im_fail(err, errn, "the VDI is a snapshot's differencing image: export it merged");
    if (type != 1 && type != 2) return im_fail(err, errn, "VDI type %u is not read", type);
    uint64_t size = le64(h + 0x170), off_map = le32(h + 0x154), off_data = le32(h + 0x158);
    uint32_t bs = le32(h + 0x178), extra = le32(h + 0x17C), n = le32(h + 0x180);
    if (!size || size % SEC || size > max_bytes) return im_fail(err, errn, "the VDI's size (%llu) is not usable or larger than the %llu bytes it may have",
                                                                (unsigned long long)size, (unsigned long long)max_bytes);
    if (!pow2(bs) || bs < 4096 || bs > (64u << 20) || extra) return im_fail(err, errn, "the VDI's block size is not read");
    if ((uint64_t)n * bs < size) return im_fail(err, errn, "the VDI's block map is smaller than the disk");
    if (!(im->map = im_table(&im->src, off_map, n, 0, err, errn))) return 0;
    im->nmap = n;
    im->bsize = bs;
    im->data_skip = off_data;
    im->size = size;
    im->kind = IMG_VDI;
    return 1;
}
/* a block-mapped image (VHD dynamic, VDI): [off, off + n) */
static int map_read(Img *im, uint64_t off, uint8_t *buf, uint32_t n, char *err, size_t errn)
{
    while (n) {
        uint64_t b = off / im->bsize, in = off % im->bsize;
        uint32_t k = im->bsize - in < n ? (uint32_t)(im->bsize - in) : n;
        if (b >= im->nmap) return im_fail(err, errn, "a block past the image's map");
        uint32_t e = im->map[b];
        if (e >= 0xFFFFFFFEu) memset(buf, 0, k);   /* VHD 0xFFFFFFFF; VDI 0xFFFFFFFF free, 0xFFFFFFFE zero */
        else {
            uint64_t at = im->kind == IMG_VDI ? im->data_skip + (uint64_t)e * im->bsize : (uint64_t)e * SEC + im->data_skip;
            if (!im_pread(&im->src, at + in, buf, k, err, errn)) return 0;
        }
        off += k; buf += k; n -= k;
    }
    return 1;
}

/* ------------------------------------------------------------ the image */
Img *img_open(const ImgSrc *src, uint64_t max_bytes, int allow_raw, ImgExtentFn ext, void *ext_ctx, char *err, size_t errn)
{
    uint8_t h[SEC], foot[SEC];
    err[0] = 0;
    Img *im = (Img *)calloc(1, sizeof *im);
    if (!im) { im_fail(err, errn, "out of memory"); return NULL; }
    im->src = *src;
    memset(h, 0, sizeof h);
    int ok = 1;
    if (src->size && !im_pread(src, 0, h, src->size < SEC ? src->size : SEC, err, errn)) ok = 0;
    int have_foot = ok && src->size >= SEC && im_pread(src, src->size - SEC, foot, SEC, err, errn);
    if (ok) err[0] = 0;
    if (!ok) {
    } else if (!memcmp(h, "KDMV", 4)) {
        int stream = 0;
        ImgExt *e = &im->ext[0];
        e->type = EXT_SPARSE;
        e->src = *src;
        if (!(e->sp = sp_open(src, max_bytes, &stream, err, errn))) ok = 0;
        else {
            e->sectors = e->sp->sectors;
            im->next = 1;
            im->size = e->sectors * SEC;
            im->kind = stream ? IMG_VMDK_STREAM : IMG_VMDK_SPARSE;
        }
    } else if (!memcmp(h, "# Disk DescriptorFile", 21)) {
        im->kind = IMG_VMDK_DESC;
        ok = desc_open(im, max_bytes, ext, ext_ctx, err, errn);
    } else if (le32(h + 0x40) == 0xBEDA107Fu) {
        ok = vdi_open_img(im, h, max_bytes, err, errn);
    } else if (have_foot && !memcmp(foot, "conectix", 8)) {
        ok = vhd_open(im, foot, max_bytes, err, errn);
    } else if (!memcmp(h, "conectix", 8)) {
        ok = im_fail(err, errn, "the VHD's footer at its end is missing (the file is cut short)");
    } else if (!memcmp(h, "QFI\xfb", 4)) {
        ok = im_fail(err, errn, "QCOW2 images are not read: convert it to VMDK, VDI or raw first");
    } else if (!memcmp(h, "vhdxfile", 8)) {
        ok = im_fail(err, errn, "VHDX images are not read: convert it to VHD, VDI or raw first");
    } else if (!allow_raw) {
        ok = im_fail(err, errn, "the image is not in a format the descriptor names");
    } else {
        if (!src->size || src->size > max_bytes) ok = im_fail(err, errn, "the raw image's size (%llu) is not usable or larger than the %llu bytes it may have",
                                                              (unsigned long long)src->size, (unsigned long long)max_bytes);
        im->kind = IMG_RAW;
        im->size = (src->size + SEC - 1) / SEC * SEC;
    }
    if (!ok) { img_close(im); return NULL; }
    return im;
}
int img_kind(const Img *im) { return im->kind; }
const char *img_kind_name(int k)
{
    static const char *const n[] = { "raw", "VMDK (monolithicSparse)", "VMDK (streamOptimized)", "VMDK (descriptor and extents)",
                                     "VHD (fixed)", "VHD (dynamic)", "VDI" };
    return k >= 0 && k <= IMG_VDI ? n[k] : "?";
}
uint64_t img_size(const Img *im) { return im->size; }

uint64_t img_allocated(Img *im, uint64_t block)
{
    uint64_t n = 0;
    if (!block) return im->size;
    if (im->kind == IMG_VHD_DYNAMIC || im->kind == IMG_VDI) {
        for (uint32_t b = 0; b < im->nmap && (uint64_t)b * im->bsize < im->size; b++)
            if (im->map[b] < 0xFFFFFFFEu) n += (im->bsize + block - 1) / block * block;
    } else if (im->kind == IMG_VMDK_SPARSE || im->kind == IMG_VMDK_STREAM || im->kind == IMG_VMDK_DESC) {
        for (int i = 0; i < im->next; i++) {
            const ImgExt *e = &im->ext[i];
            if (e->type == EXT_SPARSE) n += sp_allocated(e->sp, block);
            else if (e->type == EXT_FLAT) n += (e->sectors * SEC + block - 1) / block * block;
        }
    } else n = im->size;
    return n < im->size ? n : im->size;
}

static int sp_hole(Sparse *sp, uint64_t off, uint64_t n)
{
    uint64_t gb = (uint64_t)sp->grain * SEC;
    char e[100];
    for (uint64_t g = off / gb; g <= (off + n - 1) / gb; g++) {
        uint32_t gte;
        if (!sp_gte(sp, g, &gte, e, sizeof e) || gte > 1) return 0;
    }
    return 1;
}
int img_hole(Img *im, uint64_t off, uint32_t n)
{
    if (!n || off > im->size || n > im->size - off) return 0;
    if (im->kind == IMG_VHD_DYNAMIC || im->kind == IMG_VDI) {
        for (uint64_t b = off / im->bsize; b <= (off + n - 1) / im->bsize; b++)
            if (b >= im->nmap || im->map[b] < 0xFFFFFFFEu) return 0;
        return 1;
    }
    if (im->kind != IMG_VMDK_SPARSE && im->kind != IMG_VMDK_STREAM && im->kind != IMG_VMDK_DESC) return 0;
    for (int i = 0; i < im->next; i++) {   /* every extent the range touches */
        const ImgExt *e = &im->ext[i];
        uint64_t s = e->start * SEC, l = e->sectors * SEC;
        if (off + n <= s || off >= s + l) continue;
        uint64_t a = off > s ? off - s : 0, z = off + n < s + l ? off + n - s : l;
        if (e->type == EXT_FLAT || (e->type == EXT_SPARSE && !sp_hole(e->sp, a, z - a))) return 0;
    }
    return 1;
}

int img_read(Img *im, uint64_t off, uint8_t *buf, uint32_t n, char *err, size_t errn)
{
    if (off > im->size || n > im->size - off) return im_fail(err, errn, "a read past the disk's end");
    switch (im->kind) {
    case IMG_RAW: {
        uint64_t have = im->src.size > off ? im->src.size - off : 0;   /* the last sector may be short in the file */
        uint32_t k = have < n ? (uint32_t)have : n;
        if (k && !im_pread(&im->src, off, buf, k, err, errn)) return 0;
        memset(buf + k, 0, n - k);
        return 1;
    }
    case IMG_VHD_FIXED: return im_pread(&im->src, off, buf, n, err, errn);
    case IMG_VHD_DYNAMIC: case IMG_VDI: return map_read(im, off, buf, n, err, errn);
    default: break;
    }
    while (n) {   /* VMDK: through its extents */
        const ImgExt *e = NULL;
        for (int i = 0; i < im->next; i++)
            if (off / SEC >= im->ext[i].start && off / SEC < im->ext[i].start + im->ext[i].sectors) { e = &im->ext[i]; break; }
        if (!e) return im_fail(err, errn, "a read outside the VMDK's extents");
        uint64_t in = off - e->start * SEC, left = e->sectors * SEC - in;
        uint32_t k = left < n ? (uint32_t)left : n;
        int ok = e->type == EXT_ZERO ? (memset(buf, 0, k), 1)
               : e->type == EXT_FLAT ? im_pread(&e->src, e->base + in, buf, k, err, errn)
               : sp_read(e->sp, in, buf, k, err, errn);
        if (!ok) return 0;
        off += k; buf += k; n -= k;
    }
    return 1;
}

void img_close(Img *im)
{
    if (!im) return;
    for (int i = 0; i < IMG_EXTENTS; i++) sp_free(im->ext[i].sp);
    free(im->map);
    free(im);
}
