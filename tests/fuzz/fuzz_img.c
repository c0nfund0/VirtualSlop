// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_img.c - libFuzzer harness for the disk images an appliance carries
 * (src/disk/img_read.c on src/disk/inflate.c): VMDK (streamOptimized,
 * monolithicSparse, a text descriptor and its extents), VHD and VDI, read
 * by `vslop import` from the package, untrusted.
 *
 * Input: u8 cfg (bit 0: an unknown format is raw; bits 1-7: the disk's
 * bound, (cfg >> 1) + 1 MB), then the image. A VMDK descriptor's extents,
 * whatever their names, are the same bytes. The first 2 MB and the last
 * 1 MB of the disk are read in pieces. Besides ASan/UBSan: no read may
 * reach past its source, the disk must stay within the bound, and a range
 * img_hole() calls a hole must read as zeros.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "disk/img_read.h"   /* -Isrc; linked with src/disk/img_read.c, src/disk/inflate.c */

typedef struct { const uint8_t *p; size_t n; } FzMem;
static int fz_pread(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    const FzMem *m = (const FzMem *)ctx;
    if (off > m->n || n > m->n - off) abort();   /* img_read.c checks every offset before it reads */
    memcpy(buf, m->p + off, n);
    return 1;
}
static FzMem fz_src;
static int fz_extent(void *ctx, const char *name, ImgSrc *out, char *err, size_t errn)
{
    (void)ctx; (void)name; (void)err; (void)errn;
    out->pread = fz_pread;
    out->ctx = &fz_src;
    out->size = fz_src.n;
    return 1;
}

static uint8_t buf[256 << 10];

static void fz_range(Img *im, uint64_t off, uint64_t end)
{
    char err[300];
    while (off < end) {
        uint32_t k = end - off < sizeof buf ? (uint32_t)(end - off) : (uint32_t)sizeof buf;
        int hole = img_hole(im, off, k);
        if (!img_read(im, off, buf, k, err, sizeof err)) { if (!err[0]) abort(); return; }
        if (hole) for (uint32_t i = 0; i < k; i++) if (buf[i]) abort();
        off += k;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (!n) return 0;
    uint64_t max = ((uint64_t)(d[0] >> 1) + 1) << 20;
    fz_src.p = d + 1;
    fz_src.n = n - 1;
    ImgSrc s = { fz_pread, &fz_src, fz_src.n };
    char err[300];
    Img *im = img_open(&s, max, d[0] & 1, fz_extent, NULL, err, sizeof err);
    if (!im) { if (!err[0]) abort(); return 0; }
    uint64_t size = img_size(im);
    if (size > max || size % 512) abort();
    (void)img_kind_name(img_kind(im));
    if (img_allocated(im, 1u << 20) > size) abort();
    fz_range(im, 0, size < (2u << 20) ? size : 2u << 20);
    if (size > (3u << 20)) fz_range(im, size - (1u << 20), size);
    img_close(im);
    return 0;
}
