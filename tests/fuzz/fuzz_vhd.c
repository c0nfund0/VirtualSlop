// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_vhd.c - libFuzzer harness for VHD images on the native engine
 * (src/disk/disk_vhd.c): a .vhd is a file the user opens, untrusted.
 *
 * Input: the file. It is opened as vslop opens a disk; when it opens, a
 * few reads and writes (whole sectors, from bytes of the input) go to it.
 * Besides ASan/UBSan: no read may reach past the file (every offset is
 * checked before it is read), a write must read back, and an image that
 * opened must open again after the writes (they keep it a valid VHD). It
 * is then made larger (vhd_grow()): what it held is still there.
 * Differencing VHDs are opened too (VHD_ALLOW_PARENT: the parent locators
 * and the parent name parsed), their parent a pattern; every locator path
 * that comes out must be free of control characters.
 * Seeds: tests/fuzz/corpus/vhd/ (the VHDs of tests/fuzz/corpus/img/ without
 * their leading configuration byte; vhd-diff: vhd_build_diff()'s, made by
 * test_disk_snap vxdiff on a 4 MB dynamic VHD from qemu-img;
 * vhd-block-in-the-way: 64 KB blocks, the stored one right behind a full
 * block table and past the old end non-zero, so growing moves and clears it).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "disk/disk_vhd.h"   /* -Isrc; linked with src/disk/disk_vhd.c */

/* disk_vhd.c's disk-layer half (not fuzzed here: it is the file calls) */
uint64_t host_size(HostFile f) { (void)f; abort(); }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; abort(); }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; abort(); }
int host_truncate(HostFile f, uint64_t size) { (void)f; (void)size; abort(); }
int host_io_error(void) { abort(); }

#define FZ_GROW (8u << 20)   /* the file may grow to this by new blocks */
typedef struct { uint8_t *p; size_t n; } FzFile;
static int fz_rd(void *c, uint64_t off, void *b, uint32_t n)
{
    FzFile *f = (FzFile *)c;
    if (off > f->n || n > f->n - off) abort();
    memcpy(b, f->p + off, n);
    return 1;
}
static int fz_wr(void *c, uint64_t off, const void *b, uint32_t n)
{
    FzFile *f = (FzFile *)c;
    if (off > FZ_GROW || n > FZ_GROW - off) return 0;   /* a full drive */
    if (off + n > f->n) {
        uint8_t *q = (uint8_t *)realloc(f->p, (size_t)(off + n));
        if (!q) return 0;
        memset(q + f->n, 0, (size_t)(off + n) - f->n);
        f->p = q; f->n = (size_t)(off + n);
    }
    memcpy(f->p + off, b, n);
    return 1;
}
static int fz_trunc(void *c, uint64_t size)
{
    FzFile *f = (FzFile *)c;
    if (size < f->n) f->n = (size_t)size;
    return 1;
}

static int fz_parent(void *c, uint64_t off, void *b, uint32_t n)
{
    (void)c;
    for (uint32_t i = 0; i < n; i++) ((uint8_t *)b)[i] = (uint8_t)((off + i) * 7 >> 9);
    return 1;
}
static void fz_clean(const char *s)
{
    for (; *s; s++) if ((uint8_t)*s < 0x20 || *s == 0x7f) abort();
}
static Vhd *fz_open(const VhdIo *io, int ro, char *err, size_t errn)
{
    Vhd *v = vhd_open_io2(io, ro, VHD_ALLOW_PARENT, err, errn);
    if (v && v->diff) {
        fz_clean(v->prel);
        fz_clean(v->pabs);
        vhd_set_parent(v, fz_parent, NULL);
    }
    return v;
}

/* Made larger, by a number the whole input gives: what it read before it reads after, the
 * new part's start is zeros; refused: it reads as before too. */
static void fz_grow(Vhd *v, const uint8_t *d, size_t n)
{
    static uint8_t a[2][65536], b[65536];
    if (v->diff || v->bsize > (2u << 20)) return;
    char err[300] = "";
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ d[i]) * 16777619u;
    uint64_t was = v->size, add = 512ull * ((1 + ((h >> 8) & 0xFFFFFu)) >> (h & 15));
    if (!add) add = 512;
    uint64_t at[2] = { 0, was > sizeof b ? was - sizeof b : 0 };
    uint32_t k = was < sizeof b ? (uint32_t)was : (uint32_t)sizeof b;
    int had[2];
    for (int i = 0; i < 2; i++) had[i] = vhd_read(v, at[i], a[i], k);
    int ok = vhd_grow(v, was + add, err, sizeof err);
    if (v->size != (ok ? was + add : was) || (!ok && !err[0])) abort();
    for (int i = 0; i < 2; i++) if (had[i] && (!vhd_read(v, at[i], b, k) || memcmp(a[i], b, k))) abort();
    if (ok && v->dyn && (!vhd_read(v, was, b, 512) || b[0] || memcmp(b, b + 1, 511))) abort();
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n > (1u << 20)) return 0;
    FzFile f = { (uint8_t *)malloc(n + 1), n };
    if (!f.p) return 0;
    memcpy(f.p, d, n);
    char err[300];
    VhdIo io = { &f, fz_rd, fz_wr, fz_trunc, f.n, NULL };
    Vhd *v = fz_open(&io, 0, err, sizeof err);
    if (v) {
        uint8_t b[4096], w[4096];
        uint64_t secs = v->size / 512;
        for (size_t i = 0; i + 4 <= n && i < 64; i += 4) {
            uint64_t s = ((uint64_t)d[i] << 16 | (uint64_t)d[i + 1] << 8 | d[i + 2]) % secs;
            uint32_t k = 1 + d[i + 3] % 8;
            if (k > secs - s) k = (uint32_t)(secs - s);
            (void)vhd_read(v, s * 512, b, k * 512);
            if (v->dyn && v->bsize > (1u << 20)) continue;   /* new blocks of up to 1 MB only: the harness's memory */
            memset(w, d[i + 3], sizeof w);
            if (vhd_write(v, s * 512, w, k * 512) && (!vhd_read(v, s * 512, b, k * 512) || memcmp(b, w, k * 512))) abort();
        }
        fz_grow(v, d, n);
        vhd_free(v);
        VhdIo again = { &f, fz_rd, fz_wr, fz_trunc, f.n, NULL };
        v = fz_open(&again, 1, err, sizeof err);
        if (!v) abort();   /* the writes left a VHD vslop no longer opens */
        vhd_free(v);
    } else if (!err[0] && vhd_kind(&io)) {
        abort();   /* a VHD's bytes, refused without a reason */
    }
    free(f.p);
    return 0;
}
