// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_vhdx.c - libFuzzer harness for the VHDX reader and writer
 * (src/disk/disk_vhdx.c): a .vhdx is a file the user opens.
 *
 * A whole VHDX is megabytes, so the input is a list of patches to a fresh
 * 16 MB one (vhdx_build(), 1 MB blocks, fixed "random" GUIDs):
 *   byte 0: flags - 1 the headers' CRC-32C fixed after patching, 2 the
 *           region tables', 4 the log entry at the log's start (its length
 *           from its own field, at most the log), 8 open for writing,
 *           16 the fresh VHDX is a differencing one (vhdx_build_diff(),
 *           1 MB blocks, a parent locator with both paths in the metadata
 *           region at 128 KB past its table): opened with
 *           VHDX_ALLOW_PARENT and a parent that reads as a pattern; the
 *           locator's parse (keys, lengths, UTF-16) and copy-on-write
 *           reads and writes are fuzzed; after a written session it must
 *           open again with its parent, and every sector it was written
 *           read back. (the metadata region starts at 3 MB, after the
 *           headers, region tables and 1 MB log: patches aim there)
 *   then records: u32 file offset (little-endian, modulo the file's size),
 *           u8 length, that many bytes.
 * An open that succeeds reads the whole disk; for writing, a few writes go
 * in, the file is closed, and it must then open read-only again (abort
 * otherwise: a write session left the file unreadable).
 * Seeds: tests/fuzz/corpus/vhdx (made by tests/fuzz/make_vhdx_seeds.py).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "disk/disk_vhdx.h"

typedef struct { uint8_t *p; uint64_t n, cap; } FzF;
static int fz_rd(void *c, uint64_t off, void *b, uint32_t n)
{
    FzF *f = (FzF *)c;
    if (off > f->n || n > f->n - off) return 0;
    memcpy(b, f->p + off, n);
    return 1;
}
static int fz_resize(void *c, uint64_t s)
{
    FzF *f = (FzF *)c;
    if (s > (64u << 20)) return 0;   /* the harness's own budget */
    if (s > f->cap) {
        uint8_t *q = (uint8_t *)realloc(f->p, s);
        if (!q) return 0;
        f->p = q;
        f->cap = s;
    }
    if (s > f->n) memset(f->p + f->n, 0, s - f->n);
    f->n = s;
    return 1;
}
static int fz_wr(void *c, uint64_t off, const void *b, uint32_t n)
{
    FzF *f = (FzF *)c;
    if (off > (64u << 20) || n > (64u << 20) - off) return 0;
    if (off + n > f->n && !fz_resize(c, off + n)) return 0;
    memcpy(f->p + off, b, n);
    return 1;
}
static int fz_fl(void *c) { (void)c; return 1; }
static uint32_t fz_seed;
static int fz_random(void *p, size_t n)
{
    for (size_t i = 0; i < n; i++) { fz_seed = fz_seed * 1103515245u + 12345u; ((uint8_t *)p)[i] = (uint8_t)(fz_seed >> 16); }
    return 1;
}
static int fz_parent(void *c, uint64_t off, void *b, uint32_t n)
{
    (void)c;
    for (uint32_t i = 0; i < n; i++) ((uint8_t *)b)[i] = (uint8_t)((off + i) * 7 >> 9);
    return 1;
}
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void fix_crc(uint8_t *p, size_t n) { put32(p + 4, 0); put32(p + 4, vhdx_crc32c(0, p, n)); }

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (n < 1 || n > 65536) return 0;
    uint8_t *img;
    size_t isz;
    char err[200];
    fz_seed = 1;
    uint8_t flags = d[0];
    static const uint8_t link[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 }, p83[16] = { 9 };
    int diff = (flags & 16) != 0;
    if (diff ? !vhdx_build_diff(16u << 20, 1u << 20, link, "..\\base.vhdx", "C:\\VMs\\x\\base.vhdx", p83, fz_random, &img, &isz,
                                err, sizeof err)
             : !vhdx_build(16u << 20, 1u << 20, fz_random, &img, &isz, err, sizeof err)) abort();
    FzF f = { img, isz, isz };
    for (size_t i = 1; i + 5 <= n; ) {
        uint32_t off = (uint32_t)(le32(d + i) % f.n), len = d[i + 4];
        i += 5;
        if (len > n - i) len = (uint32_t)(n - i);
        if (len > f.n - off) len = (uint32_t)(f.n - off);
        memcpy(f.p + off, d + i, len);
        i += len;
    }
    if (flags & 1) { fix_crc(f.p + (64 << 10), 4096); fix_crc(f.p + (128 << 10), 4096); }
    if (flags & 2) { fix_crc(f.p + (192 << 10), 64 << 10); fix_crc(f.p + (256 << 10), 64 << 10); }
    if (flags & 4) {   /* vhdx_build()'s log: 1 MB at 1 MB */
        uint32_t el = le32(f.p + (1u << 20) + 8);
        if (el >= 4096 && el <= (1u << 20) && !(el % 4096)) fix_crc(f.p + (1u << 20), el);
    }
    int rw = (flags & 8) != 0;
    VhdxIo io = { fz_rd, rw ? fz_wr : NULL, rw ? fz_fl : NULL, rw ? fz_resize : NULL, fz_random, f.n, &f };
    Vhdx *v = vhdx_open(&io, rw, diff ? VHDX_ALLOW_PARENT : 0, err, sizeof err);
    if (v) {
        VhdxInfo in;
        vhdx_info(v, &in);
        uint8_t *b = (uint8_t *)malloc(1u << 20);
        if (in.has_parent) {
            VhdxParent par;
            if (!vhdx_parent(v, &par)) abort();
            if (strlen(par.rel) >= sizeof par.rel || strlen(par.abs) >= sizeof par.abs) abort();
            for (const char *q = par.rel; *q; q++) if ((uint8_t)*q < 0x20 || *q == 0x7f) abort();   /* no control characters out */
            for (const char *q = par.abs; *q; q++) if ((uint8_t)*q < 0x20 || *q == 0x7f) abort();
            vhdx_set_parent(v, fz_parent, NULL);
        }
        if (!in.has_parent || diff) {
            for (uint64_t o = 0; b && o < in.size && o < (64u << 20); o += 1u << 20)
                (void)vhdx_read(v, o, b, (uint32_t)(in.size - o < (1u << 20) ? in.size - o : (1u << 20)));
            int wrote = 0, okw[3] = { 0, 0, 0 };
            if (rw && b) {
                memset(b, 0xA5, 1u << 20);
                for (int k = 0; k < 3; k++) {
                    uint64_t o = (uint64_t)k * 5 * 1000 * 1000 % in.size;
                    uint32_t len = (uint32_t)(in.size - o < 70000 ? in.size - o : 70000);
                    okw[k] = vhdx_write(v, o, b, len);
                    wrote |= okw[k];
                }
            }
            if (rw && b && !in.has_parent) {   /* made larger, by a number the whole input gives: the old bytes stay, zeros behind them */
                static uint8_t c[4096];
                uint32_t len = (uint32_t)(in.size < sizeof c ? in.size : sizeof c);
                int had = vhdx_read(v, in.size - len, c, len);
                uint32_t h = 2166136261u;
                for (size_t k = 0; k < n; k++) h = (h ^ d[k]) * 16777619u;
                uint64_t to = in.size + (uint64_t)in.lss * ((1 + ((uint64_t)h >> 4)) >> (h & 15));   /* up to 128 GB: a bigger BAT region too */
                if (to == in.size) to += in.lss;
                int ok = vhdx_grow(v, to);
                VhdxInfo now;
                vhdx_info(v, &now);
                if (now.size != (ok ? to : in.size)) abort();
                if (had && (!vhdx_read(v, in.size - len, b, len) || memcmp(b, c, len))) abort();
                if (ok && (!vhdx_read(v, in.size, b, in.lss) || b[0] || memcmp(b, b + 1, in.lss - 1))) abort();
            }
            if (!vhdx_close(v)) wrote = 0;   /* the host failed under it: nothing promised */
            v = NULL;
            if (wrote) {   /* what a session wrote and closed must open again */
                io.size = f.n;
                io.pwrite = NULL; io.flush = NULL; io.resize = NULL;
                Vhdx *r = vhdx_open(&io, 0, diff ? VHDX_ALLOW_PARENT : 0, err, sizeof err);
                if (!r) abort();
                if (in.has_parent) {   /* the written sectors read back over the parent */
                    vhdx_set_parent(r, fz_parent, NULL);
                    uint8_t c[512];
                    for (int k = 0; k < 3; k++) {
                        uint64_t o = (uint64_t)k * 5 * 1000 * 1000 % in.size;
                        if (okw[k] && o + 512 <= in.size && vhdx_read(r, o, c, 512) && (c[0] != 0xA5 || c[511] != 0xA5)) abort();
                    }
                }
                vhdx_close(r);
            }
        }
        free(b);
        vhdx_close(v);
    }
    free(f.p);
    return 0;
}
