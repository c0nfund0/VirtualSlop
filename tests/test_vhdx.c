// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_vhdx.c - src/disk/disk_vhdx.c without a hypervisor or host layer.
 *
 *   test_vhdx unit                  in-memory files: round trips, hostile
 *                                   headers, region tables, metadata, BAT
 *                                   and log entries refused or ignored, a
 *                                   crash at every step of a write
 *   test_vhdx create FILE MB [BLOCK_MB]   a new dynamic VHDX (vhdx_build())
 *   test_vhdx read FILE RAW         every byte of the disk equals RAW (read-only open)
 *   test_vhdx write FILE MODEL [N]  N random writes (default 200) into the
 *                                   disk and MODEL alike, read back; the
 *                                   file closed cleanly (VHDX_TEST_NOCLOSE=1:
 *                                   not closed, as when the process ends)
 *   test_vhdx open FILE [rw]        open it, print what it is (exit 1 with the reason)
 *   test_vhdx dirty FILE BAT_OFFSET a first write stopped before its BAT page:
 *                                   the file left with a log to replay
 *
 * tests/test_vhdx.sh runs these against qemu-img's own VHDX code.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "disk/disk_vhdx.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint64_t rng_s = 88172645463325252ull;
static uint64_t rng(void) { rng_s ^= rng_s << 13; rng_s ^= rng_s >> 7; rng_s ^= rng_s << 17; return rng_s; }
static int t_random(void *p, size_t n) { for (size_t i = 0; i < n; i++) ((uint8_t *)p)[i] = (uint8_t)rng(); return 1; }

/* ------------------------------------------------------------ a file in memory, with its operations recorded */
enum { OP_WRITE, OP_RESIZE, OP_FLUSH };
typedef struct { int kind; uint64_t off, n; uint8_t *data; } Op;
typedef struct {
    uint8_t *b; uint64_t size, cap;
    Op *ops; int nops, capops, record;
    int fail_at;   /* the op number that fails (-1: none) */
} MemF;
static void mf_grow(MemF *f, uint64_t size)
{
    if (size > f->cap) {
        uint64_t c = f->cap ? f->cap : 1 << 20;
        while (c < size) c *= 2;
        f->b = (uint8_t *)realloc(f->b, c);
        memset(f->b + f->cap, 0, c - f->cap);
        f->cap = c;
    }
    if (size > f->size) memset(f->b + f->size, 0, size - f->size);
    f->size = size;
}
static int mf_op(MemF *f, int kind, uint64_t off, const void *p, uint64_t n)
{
    if (f->fail_at >= 0 && f->nops == f->fail_at) { f->nops++; return 0; }
    if (f->record) {
        if (f->nops == f->capops) { f->capops = f->capops ? f->capops * 2 : 64; f->ops = (Op *)realloc(f->ops, sizeof *f->ops * (size_t)f->capops); }
        Op *o = &f->ops[f->nops];
        o->kind = kind; o->off = off; o->n = n; o->data = NULL;
        if (p) { o->data = (uint8_t *)malloc(n); memcpy(o->data, p, n); }
    }
    f->nops++;
    return 1;
}
static int mf_pread(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    MemF *f = (MemF *)ctx;
    if (off > f->size || n > f->size - off) return 0;
    memcpy(buf, f->b + off, n);
    return 1;
}
static int mf_pwrite(void *ctx, uint64_t off, const void *buf, uint32_t n)
{
    MemF *f = (MemF *)ctx;
    if (!mf_op(f, OP_WRITE, off, buf, n)) return 0;
    if (off + n > f->size) mf_grow(f, off + n);
    memcpy(f->b + off, buf, n);
    return 1;
}
static int mf_flush(void *ctx) { return mf_op((MemF *)ctx, OP_FLUSH, 0, NULL, 0); }
static int mf_resize(void *ctx, uint64_t size)
{
    MemF *f = (MemF *)ctx;
    if (!mf_op(f, OP_RESIZE, size, NULL, 0)) return 0;
    mf_grow(f, size);
    f->size = size;
    return 1;
}
static VhdxIo mf_io(MemF *f)
{
    VhdxIo io = { mf_pread, mf_pwrite, mf_flush, mf_resize, t_random, f->size, f };
    return io;
}
static void mf_copy(MemF *dst, const MemF *src)
{
    memset(dst, 0, sizeof *dst);
    dst->fail_at = -1;
    mf_grow(dst, src->size);
    memcpy(dst->b, src->b, src->size);
}
static void mf_free(MemF *f)
{
    for (int i = 0; i < f->nops; i++) if (f->record && i < f->capops) free(f->ops[i].data);
    free(f->ops);
    free(f->b);
    memset(f, 0, sizeof *f);
}
static void mf_new(MemF *f, uint64_t mb, uint32_t block)
{
    uint8_t *b;
    size_t n;
    char err[200];
    memset(f, 0, sizeof *f);
    f->fail_at = -1;
    if (!vhdx_build(mb << 20, block, t_random, &b, &n, err, sizeof err)) { printf("FAIL build: %s\n", err); exit(1); }
    mf_grow(f, n);
    memcpy(f->b, b, n);
    free(b);
}
static Vhdx *mf_open(MemF *f, int rw, char *err, size_t errn)
{
    VhdxIo io = mf_io(f);
    if (!rw) io.pwrite = NULL, io.flush = NULL, io.resize = NULL;
    return vhdx_open(&io, rw, 0, err, errn);
}

/* ------------------------------------------------------------ helpers on the raw bytes */
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void crc_fix(uint8_t *p, size_t n) { put32(p + 4, 0); put32(p + 4, vhdx_crc32c(0, p, n)); }
static void hdr_fix(MemF *f) { crc_fix(f->b + (64 << 10), 4096); crc_fix(f->b + (128 << 10), 4096); }
static void rt_fix(MemF *f) { crc_fix(f->b + (192 << 10), 64 << 10); crc_fix(f->b + (256 << 10), 64 << 10); }
/* the region tables' and metadata's places in a vhdx_build() file */
#define META_OFF (2u << 20)
#define BAT_OFF  (3u << 20)
#define LOG_OFF  (1u << 20)

/* ------------------------------------------------------------ unit tests */
static void fill(uint8_t *p, size_t n, uint64_t seed) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(seed * 31 + i * 7 + (i >> 9)); }

static void t_roundtrip(void)
{
    MemF f;
    char err[200];
    mf_new(&f, 64, 1u << 20);   /* 1 MB blocks: many of them */
    uint8_t *model = (uint8_t *)calloc(1, 64 << 20), *buf = (uint8_t *)malloc(3 << 20);
    Vhdx *v = mf_open(&f, 1, err, sizeof err);
    CHECK(v, "open new: %s", err);
    if (!v) return;
    for (int i = 0; i < 300; i++) {
        uint32_t n = (uint32_t)(rng() % (3 << 20)) + 1;
        uint64_t off = rng() % ((64ull << 20) - n);
        if (i % 3 == 0) { n = (n / 512 + 1) * 512; off = off / 512 * 512; if (off + n > (64 << 20)) off = (64 << 20) - n; }
        fill(buf, n, (uint64_t)i);
        CHECK(vhdx_write(v, off, buf, n), "write %d: %s", i, vhdx_error(v));
        memcpy(model + off, buf, n);
        if (i % 17 == 0) {
            uint64_t o2 = rng() % ((64ull << 20) - (1 << 20));
            CHECK(vhdx_read(v, o2, buf, 1 << 20) && !memcmp(buf, model + o2, 1 << 20), "read back %d", i);
        }
    }
    CHECK(!vhdx_write(v, (64ull << 20) - 10, buf, 11), "a write past the end is refused");
    CHECK(!vhdx_read(v, (64ull << 20), buf, 1), "a read past the end is refused");
    CHECK(vhdx_close(v), "close");
    /* closed: the log GUID is zero again, and it opens read-only */
    CHECK(!memcmp(f.b + (64 << 10), "head", 4), "header 1");
    v = mf_open(&f, 0, err, sizeof err);
    CHECK(v, "reopen read-only: %s", err);
    for (uint64_t o = 0; v && o < (64ull << 20); o += 1 << 20)
        CHECK(vhdx_read(v, o, buf, 1 << 20) && !memcmp(buf, model + o, 1 << 20), "after reopen at %llu", (unsigned long long)o);
    VhdxInfo in;
    if (v) { vhdx_info(v, &in); CHECK(in.size == 64ull << 20 && in.lss == 512 && in.pss == 4096 && in.block == 1u << 20, "info"); }
    CHECK(v && !vhdx_write(v, 0, buf, 512), "a write to a read-only open is refused");
    vhdx_close(v);
    free(model);
    free(buf);
    mf_free(&f);
}

/* An unclosed file (the process ended) opens read-only: no valid log entry left. */
static void t_unclosed(void)
{
    MemF f;
    char err[200];
    mf_new(&f, 16, 0);
    Vhdx *v = mf_open(&f, 1, err, sizeof err);
    uint8_t b[4096];
    fill(b, sizeof b, 5);
    CHECK(v && vhdx_write(v, 5 << 20, b, sizeof b), "write");
    MemF g;
    mf_copy(&g, &f);
    Vhdx *r = mf_open(&g, 0, err, sizeof err);
    uint8_t c[4096];
    CHECK(r && vhdx_read(r, 5 << 20, c, sizeof c) && !memcmp(b, c, sizeof b), "unclosed file read-only: %s", r ? "" : err);
    vhdx_close(r);
    vhdx_close(v);
    mf_free(&g);
    mf_free(&f);
}

/* Each of these breaks a valid file; the open must refuse it. */
typedef void (*Breaker)(MemF *f);
static void b_hdr_both(MemF *f) { f->b[64 << 10] ^= 1; f->b[128 << 10] ^= 1; }
static void b_hdr_crc(MemF *f) { f->b[(64 << 10) + 100] ^= 1; f->b[(128 << 10) + 100] ^= 1; }
static void b_hdr_version(MemF *f) { put16(f->b + (64 << 10) + 66, 2); put16(f->b + (128 << 10) + 66, 2); hdr_fix(f); }
static void b_log_big(MemF *f) { put32(f->b + (64 << 10) + 68, 64u << 20); put32(f->b + (128 << 10) + 68, 64u << 20); hdr_fix(f); }
static void b_log_out(MemF *f) { put64(f->b + (64 << 10) + 72, 1ull << 40); put64(f->b + (128 << 10) + 72, 1ull << 40); hdr_fix(f); }
static void b_log_unaligned(MemF *f) { put64(f->b + (64 << 10) + 72, LOG_OFF + 4096); put64(f->b + (128 << 10) + 72, LOG_OFF + 4096); hdr_fix(f); }
static void b_rt_both(MemF *f) { f->b[(192 << 10) + 20] ^= 1; f->b[(256 << 10) + 20] ^= 1; }
static void b_rt_count(MemF *f) { put32(f->b + (192 << 10) + 8, 3000); put32(f->b + (256 << 10) + 8, 3000); rt_fix(f); }
static void b_rt_unknown_req(MemF *f)
{
    for (int t = 0; t < 2; t++) {
        uint8_t *r = f->b + (t ? 256 << 10 : 192 << 10);
        put32(r + 8, 3);
        memset(r + 16 + 64, 0x5A, 16);
        put64(r + 16 + 64 + 16, 8u << 20); put32(r + 16 + 64 + 24, 1u << 20); put32(r + 16 + 64 + 28, 1);
    }
    rt_fix(f);
}
static void b_rt_bat_outside(MemF *f) { put64(f->b + (192 << 10) + 16 + 16, 1ull << 40); put64(f->b + (256 << 10) + 16 + 16, 1ull << 40); rt_fix(f); }
static void b_rt_overlap(MemF *f) { put64(f->b + (192 << 10) + 16 + 16, META_OFF); put64(f->b + (256 << 10) + 16 + 16, META_OFF); rt_fix(f); }
static void b_rt_bat_on_log(MemF *f) { put64(f->b + (192 << 10) + 16 + 16, LOG_OFF); put64(f->b + (256 << 10) + 16 + 16, LOG_OFF); rt_fix(f); }
static void b_rt_twice(MemF *f) { for (int t = 0; t < 2; t++) memcpy(f->b + (t ? 256 << 10 : 192 << 10) + 48, f->b + (t ? 256 << 10 : 192 << 10) + 16, 32); rt_fix(f); }
static void b_meta_sig(MemF *f) { f->b[META_OFF] = 'X'; }
static void b_meta_block(MemF *f) { put32(f->b + META_OFF + (64 << 10), 3u << 20); }
static void b_meta_block_big(MemF *f) { put32(f->b + META_OFF + (64 << 10), 512u << 20); }
static void b_meta_lss(MemF *f) { put32(f->b + META_OFF + (64 << 10) + 32, 1024); }
static void b_meta_size0(MemF *f) { put64(f->b + META_OFF + (64 << 10) + 8, 0); }
static void b_meta_size_huge(MemF *f) { put64(f->b + META_OFF + (64 << 10) + 8, 1ull << 50); }
static void b_meta_size_odd(MemF *f) { put64(f->b + META_OFF + (64 << 10) + 8, (16ull << 20) + 100); }
static void b_meta_missing(MemF *f) { put16(f->b + META_OFF + 10, 4); }   /* the PSS item dropped */
static void b_meta_count(MemF *f) { put16(f->b + META_OFF + 10, 3000); }
static void b_meta_dup(MemF *f) { memcpy(f->b + META_OFF + 64, f->b + META_OFF + 32, 32); }
static void b_meta_outside(MemF *f) { put32(f->b + META_OFF + 32 + 16, (1u << 20) - 4); }
static void b_meta_len(MemF *f) { put32(f->b + META_OFF + 32 + 20, 16); }
static void b_meta_unknown_req(MemF *f)
{
    put16(f->b + META_OFF + 10, 6);
    uint8_t *m = f->b + META_OFF + 32 + 5 * 32;
    memset(m, 0x77, 16); put32(m + 16, 70 << 10); put32(m + 20, 4); put32(m + 24, 4);
}
static void b_meta_parent(MemF *f) { put32(f->b + META_OFF + (64 << 10) + 4, 2); }
static void b_meta_lss4k_size(MemF *f) { put32(f->b + META_OFF + (64 << 10) + 32, 4096); put64(f->b + META_OFF + (64 << 10) + 8, (16ull << 20) - 512); }
static void b_bat_state(MemF *f) { put64(f->b + BAT_OFF, 4); }
static void b_bat_partial(MemF *f) { put64(f->b + BAT_OFF, (8ull << 20) | 7); }
static void b_bat_headers(MemF *f) { put64(f->b + BAT_OFF, 0 | 6); }
static void b_bat_on_bat(MemF *f) { put64(f->b + BAT_OFF, BAT_OFF | 6); }
static void b_bat_past_end(MemF *f) { put64(f->b + BAT_OFF, (f->size + (1 << 20)) | 6); }
static void b_bat_huge(MemF *f) { put64(f->b + BAT_OFF, (~0ull & ~0xFFFFFull) | 6); }
static void b_bat_sb(MemF *f) { (void)f; }   /* (set per test below) */
static void b_small(MemF *f) { f->size = 2 << 20; }
static void b_ident(MemF *f) { f->b[0] = 'w'; }

static void t_refused(void)
{
    static const struct { const char *name; Breaker b; } cases[] = {
        { "both headers' signatures", b_hdr_both }, { "both headers' CRC", b_hdr_crc }, { "version 2", b_hdr_version },
        { "a 64 MB log", b_log_big }, { "the log past the file", b_log_out }, { "an unaligned log", b_log_unaligned },
        { "both region tables' CRC", b_rt_both }, { "3000 regions", b_rt_count }, { "an unknown required region", b_rt_unknown_req },
        { "the BAT past the file", b_rt_bat_outside }, { "the BAT on the metadata", b_rt_overlap }, { "the BAT on the log", b_rt_bat_on_log },
        { "a region twice", b_rt_twice },
        { "metadata signature", b_meta_sig }, { "a 3 MB block", b_meta_block }, { "a 512 MB block", b_meta_block_big },
        { "1024-byte sectors", b_meta_lss }, { "size 0", b_meta_size0 }, { "size 1 PB", b_meta_size_huge },
        { "size in part sectors", b_meta_size_odd }, { "an item missing", b_meta_missing }, { "3000 items", b_meta_count },
        { "an item twice", b_meta_dup }, { "an item past the region", b_meta_outside }, { "an item's length", b_meta_len },
        { "an unknown required item", b_meta_unknown_req }, { "has a parent", b_meta_parent },
        { "a size not in 4 KB sectors", b_meta_lss4k_size },
        { "BAT state 4", b_bat_state }, { "partly present without a parent", b_bat_partial }, { "a block on the headers", b_bat_headers },
        { "a block on the BAT", b_bat_on_bat }, { "a block past the end", b_bat_past_end }, { "a block at 2^64", b_bat_huge },
        { "a 2 MB file", b_small }, { "no identifier", b_ident },
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        MemF f;
        char err[200] = "";
        mf_new(&f, 16, 0);
        cases[i].b(&f);
        Vhdx *v = mf_open(&f, 0, err, sizeof err);
        CHECK(!v, "%s: opened", cases[i].name);
        if (getenv("VHDX_TEST_VERBOSE")) printf("  refused (%s): %s\n", cases[i].name, err);
        vhdx_close(v);
        mf_free(&f);
    }
    (void)b_bat_sb;
    /* the sector bitmap entry of a non-differencing disk: state 6 pointing on the headers */
    MemF f;
    char err[200];
    mf_new(&f, 9000, 1u << 20);   /* 1 MB blocks: chunk ratio 4096, entry 4096 is a sector bitmap entry */
    put64(f.b + BAT_OFF + 4096 * 8, 0 | 6);
    Vhdx *v = mf_open(&f, 0, err, sizeof err);
    CHECK(!v, "a sector bitmap block on the headers: opened");
    vhdx_close(v);
    mf_free(&f);
    /* one header or one region table damaged: the other is used */
    mf_new(&f, 16, 0);
    f.b[(64 << 10) + 200] ^= 1;
    f.b[(192 << 10) + 20] ^= 1;
    v = mf_open(&f, 1, err, sizeof err);
    CHECK(v, "one header and one region table damaged: %s", err);
    vhdx_close(v);
    mf_free(&f);
}

/* ------------------------------------------------------------ hand-made log entries */
typedef struct { int zero; uint64_t off, zlen; uint8_t sec[4096]; } TDesc;
/* an entry at log offset pos of the file, sequence seq, tail; the header's
 * LogGuid set to guid (both headers) */
static uint32_t put_entry(MemF *f, uint32_t pos, uint64_t seq, uint32_t tail, const uint8_t guid[16], const TDesc *d, int nd,
                          uint64_t flushed, uint64_t last)
{
    int ndata = 0;
    for (int i = 0; i < nd; i++) ndata += !d[i].zero;
    uint32_t dsec = (uint32_t)((64 + 32 * nd + 4095) / 4096), len = (dsec + (uint32_t)ndata) * 4096;
    uint8_t *e = (uint8_t *)calloc(1, len);
    memcpy(e, "loge", 4);
    put32(e + 8, len); put32(e + 12, tail); put64(e + 16, seq); put32(e + 24, (uint32_t)nd);
    memcpy(e + 32, guid, 16); put64(e + 48, flushed); put64(e + 56, last);
    for (int i = 0, k = 0; i < nd; i++) {
        uint8_t *x = e + 64 + 32 * i;
        if (d[i].zero) { memcpy(x, "zero", 4); put64(x + 8, d[i].zlen); }
        else {
            memcpy(x, "desc", 4); memcpy(x + 4, d[i].sec + 4092, 4); memcpy(x + 8, d[i].sec, 8);
            uint8_t *s = e + (dsec + (uint32_t)k++) * 4096;
            memcpy(s, "data", 4); put32(s + 4, (uint32_t)(seq >> 32)); memcpy(s + 8, d[i].sec + 8, 4084); put32(s + 4092, (uint32_t)seq);
        }
        put64(x + 16, d[i].off); put64(x + 24, seq);
    }
    crc_fix(e, len);
    for (uint32_t k = 0; k < len; k += 4096)   /* the log is circular: 1 MB in a vhdx_build() file */
        memcpy(f->b + LOG_OFF + (pos + k) % (1u << 20), e + k, 4096);
    free(e);
    for (int h = 0; h < 2; h++) memcpy(f->b + (h ? 128 << 10 : 64 << 10) + 48, guid, 16);
    hdr_fix(f);
    return len;
}
/* a file with block 0 allocated by hand at 8 MB: data there, but the BAT
 * says not present; the log is to fix that */
static void bat_page_with(MemF *f, uint8_t page[4096], uint64_t entry0)
{
    memcpy(page, f->b + BAT_OFF, 4096);
    put64(page, entry0);
}

static void t_log(void)
{
    static const uint8_t guid[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    char err[200];
    uint8_t buf[4096];
    for (int variant = 0; variant < 12; variant++) {
        MemF f;
        mf_new(&f, 16, 0);
        uint64_t blk = f.size + (1 << 20) - f.size % (1 << 20);
        mf_grow(&f, blk + (32 << 20));
        fill(f.b + blk, 4096, 99);
        TDesc d[2];
        memset(d, 0, sizeof d);
        bat_page_with(&f, d[0].sec, blk | 6);
        d[0].off = BAT_OFF;
        int nd = 1, want_open = 1, want_data = 1;
        uint64_t flushed = f.size, last = f.size;
        uint32_t pos = 0, tail = 0;
        uint64_t seq = 10;
        switch (variant) {
        case 0: break;                                              /* a valid entry: replayed */
        case 1: d[0].off = 64 << 10; want_data = 0; break;          /* aims at the headers: not valid, not replayed */
        case 2: d[0].off = LOG_OFF; want_data = 0; break;           /* aims at the log itself */
        case 3: d[1].zero = 1; d[1].off = 16 << 20; d[1].zlen = 8ull << 30; nd = 2; want_data = 0; break;   /* 8 GB of zeros */
        case 4: d[1].zero = 1; d[1].off = blk + (16 << 20); d[1].zlen = 1 << 20; nd = 2; break;   /* a zero descriptor */
        case 5: flushed = f.size + (64 << 20); want_open = 0; break;   /* the file is shorter than the log says */
        case 6: last = f.size + (40 << 20) + 5; break;                 /* the file grows to LastFileOffset (rounded to 1 MB) */
        case 7: tail = 8192; want_data = 0; break;                     /* its tail points at nothing */
        case 8: pos = (1 << 20) - 4096; tail = pos; break;             /* wraps around the end of the log */
        case 9: d[0].off = 1ull << 62; want_data = 0; break;           /* far past any file */
        case 10: break;                                                /* (CRC damaged below) */
        case 11: break;                                                /* two entries in sequence (below) */
        }
        uint32_t len = put_entry(&f, pos, seq, tail, guid, d, nd, flushed, last);
        if (variant == 10) { f.b[LOG_OFF + 4096 + 100] ^= 1; want_data = 0; }
        if (variant == 11) {   /* entry seq 10 at 0 (tail 0), entry 11 after it with tail 0: both replayed */
            TDesc d2;
            memset(&d2, 0, sizeof d2);
            fill(d2.sec, 4096, 3);
            d2.off = blk + 8192;
            put_entry(&f, len, seq + 1, 0, guid, &d2, 1, flushed, last);
        }
        MemF ro;
        mf_copy(&ro, &f);
        Vhdx *r = mf_open(&ro, 0, err, sizeof err);
        CHECK(!r == !want_open, "log %d: read-only open %s (%s)", variant, r ? "worked" : "refused", err);
        if (r && want_open) {   /* read-only: the replay held in memory, the file unchanged */
            uint8_t w[4096];
            fill(w, 4096, 99);
            if (!want_data) memset(w, 0, 4096);
            CHECK(vhdx_read(r, 0, buf, 4096) && !memcmp(buf, w, 4096), "log %d: read-only, block 0 as after the replay", variant);
            CHECK(ro.size == f.size && !memcmp(ro.b, f.b, (size_t)f.size), "log %d: a read-only open changed the file", variant);
        }
        vhdx_close(r);
        mf_free(&ro);
        Vhdx *v = mf_open(&f, 1, err, sizeof err);
        CHECK(!v == !want_open, "log %d: open %s (%s)", variant, v ? "worked" : "refused", err);
        if (v) {
            VhdxInfo in;
            vhdx_info(v, &in);
            CHECK(in.replayed == want_data, "log %d: replayed %d", variant, in.replayed);
            CHECK(vhdx_read(v, 0, buf, 4096), "log %d: read", variant);
            uint8_t w[4096];
            fill(w, 4096, 99);
            if (want_data) CHECK(!memcmp(buf, w, 4096), "log %d: block 0 holds the data", variant);
            else { memset(w, 0, 4096); CHECK(!memcmp(buf, w, 4096), "log %d: block 0 still zeros", variant); }
            if (variant == 6) CHECK(f.size >= f.size / (1 << 20) * (1 << 20) && f.size % (1 << 20) == 0, "log 6: size %llu", (unsigned long long)f.size);
            if (variant == 11) { uint8_t w2[4096]; fill(w2, 4096, 3); CHECK(vhdx_read(v, 8192, buf, 4096) && !memcmp(buf, w2, 4096), "log 11: the second entry"); }
            vhdx_close(v);
            MemF again;
            mf_copy(&again, &f);
            Vhdx *r2 = mf_open(&again, 0, err, sizeof err);
            CHECK(r2, "log %d: after the replay it opens read-only (%s)", variant, err);
            vhdx_close(r2);
            mf_free(&again);
        }
        mf_free(&f);
    }
}

/* ------------------------------------------------------------ crashes */
/* f0: the file before; ops: what a write did. The file after the first k
 * ops, where the ops since the last flush before k may land in any subset
 * (or the last one torn in half). Every result must open, and each sector
 * read as before or after the write. */
static void t_crash_one(const MemF *f0, const Op *ops, int nops, const uint8_t *before, const uint8_t *after, uint64_t dsize, const char *what)
{
    char err[200];
    int tried = 0;
    for (int k = 0; k <= nops; k++) {
        int epoch = 0;   /* the first op after the last flush before k */
        for (int i = 0; i < k; i++) if (ops[i].kind == OP_FLUSH) epoch = i + 1;
        int m = k - epoch;
        if (m > 6) m = 6;
        for (int mask = 0; mask < (1 << m) * 2; mask++) {
            int torn = mask >= (1 << m);
            MemF g;
            mf_copy(&g, f0);
            for (int i = 0; i < k; i++) {
                const Op *o = &ops[i];
                int in_epoch = i >= epoch && i - epoch < m;
                if (in_epoch && !((mask >> (i - epoch)) & 1)) continue;
                uint64_t n = o->n;
                if (torn && i == k - 1 && o->kind == OP_WRITE) n /= 2;
                if (o->kind == OP_WRITE) { if (o->off + n > g.size) mf_grow(&g, o->off + n); memcpy(g.b + o->off, o->data, n); }
                else if (o->kind == OP_RESIZE) mf_grow(&g, o->off), g.size = o->off;
            }
            tried++;
            Vhdx *v = mf_open(&g, 1, err, sizeof err);
            CHECK(v, "%s: crash after %d ops (mask %x): open refused: %s", what, k, mask, err);
            if (!v) { mf_free(&g); continue; }
            uint8_t *got = (uint8_t *)malloc(dsize);
            CHECK(vhdx_read(v, 0, got, (uint32_t)dsize), "%s: crash %d: read", what, k);
            /* a disk promises no more than whole sectors: each one reads as before or after */
            int bad = -1;
            for (uint64_t s = 0; s < dsize && bad < 0; s += 512)
                if (memcmp(got + s, before + s, 512) && memcmp(got + s, after + s, 512)) bad = (int)(s / 512);
            CHECK(bad < 0, "%s: crash after %d ops (mask %x): sector %d is neither before nor after", what, k, mask, bad);
            free(got);
            vhdx_close(v);
            mf_free(&g);
        }
    }
    if (getenv("VHDX_TEST_VERBOSE")) printf("  %s: %d crash images\n", what, tried);
}
static void t_crash(void)
{
    const uint64_t dsize = 8 << 20;
    char err[200];
    MemF f;
    mf_new(&f, 8, 1u << 20);
    uint8_t *before = (uint8_t *)calloc(1, dsize), *after = (uint8_t *)malloc(dsize), *b = (uint8_t *)malloc(1 << 20);
    /* three writes in a row, each crashed at every step: the first of the
     * session (headers too), a new block, an allocated block */
    const struct { uint64_t off; uint32_t n; const char *what; } w[] = {
        { 3 << 20, 8192, "first write" }, { (5 << 20) + 512, 70000, "a new block" }, { (3 << 20) + 4096, 4096, "an allocated block" },
        { (1 << 20) - 512, 1024, "across two new blocks" },
    };
    Vhdx *v = mf_open(&f, 1, err, sizeof err);
    CHECK(v, "crash: open %s", err);
    for (size_t i = 0; v && i < sizeof w / sizeof *w; i++) {
        MemF f0;
        mf_copy(&f0, &f);
        f.record = 1; f.nops = 0;
        fill(b, w[i].n, i + 40);
        memcpy(after, before, dsize);
        memcpy(after + w[i].off, b, w[i].n);
        CHECK(vhdx_write(v, w[i].off, b, w[i].n), "crash: write %zu", i);
        t_crash_one(&f0, f.ops, f.nops, before, after, dsize, w[i].what);
        for (int k = 0; k < f.nops; k++) free(f.ops[k].data);
        f.record = 0; f.nops = 0;
        memcpy(before, after, dsize);
        mf_free(&f0);
    }
    vhdx_close(v);
    /* a host write failing midway: refused, the file still opens as before */
    for (int at = 0; at < 12; at++) {
        MemF g;
        mf_new(&g, 8, 1u << 20);
        Vhdx *x = mf_open(&g, 1, err, sizeof err);
        g.fail_at = at; g.nops = 0;
        fill(b, 4096, 7);
        int ok = x && vhdx_write(x, 2 << 20, b, 4096);
        g.fail_at = -1;
        Vhdx *y = NULL;
        MemF h;
        mf_copy(&h, &g);
        y = mf_open(&h, 1, err, sizeof err);
        CHECK(y, "failed op %d: reopen %s", at, err);
        uint8_t c[4096];
        if (y) {
            CHECK(vhdx_read(y, 2 << 20, c, 4096), "failed op %d: read", at);
            int zero = 1;
            for (int i = 0; i < 4096; i++) zero &= !c[i];
            CHECK(ok ? !memcmp(c, b, 4096) : (zero || !memcmp(c, b, 4096)), "failed op %d (%s): contents", at, ok ? "ok" : "refused");
        }
        vhdx_close(y);
        vhdx_close(x);
        mf_free(&h);
        mf_free(&g);
    }
    free(before); free(after); free(b);
    mf_free(&f);
}

static void t_build_refuses(void)
{
    uint8_t *b;
    size_t n;
    char err[200];
    CHECK(!vhdx_build(1000, 0, t_random, &b, &n, err, sizeof err), "size 1000");
    CHECK(!vhdx_build(1ull << 50, 0, t_random, &b, &n, err, sizeof err), "size 1 PB");
    CHECK(!vhdx_build(64 << 20, 3u << 20, t_random, &b, &n, err, sizeof err), "block 3 MB");
    CHECK(!vhdx_build(64ull << 40, 1u << 20, t_random, &b, &n, err, sizeof err), "64 TB in 1 MB blocks (too many entries)");
    CHECK(vhdx_build(64ull << 40, 0, t_random, &b, &n, err, sizeof err) && n < (32u << 20), "64 TB in 32 MB blocks: %s", err);
    free(b);
}

static int unit(void)
{
    /* CRC-32C check value of "123456789" */
    CHECK(vhdx_crc32c(0, "123456789", 9) == 0xE3069283u, "CRC-32C");
    t_build_refuses();
    t_roundtrip();
    t_unclosed();
    t_refused();
    t_log();
    t_crash();
    if (fails) { printf("FAIL: %d checks\n", fails); return 1; }
    printf("PASS: test_vhdx unit\n");
    return 0;
}

/* ------------------------------------------------------------ real files */
typedef struct { int fd; } FF;
static int ff_pread(void *c, uint64_t off, void *b, uint32_t n) { return pread(((FF *)c)->fd, b, n, (off_t)off) == (ssize_t)n; }
static uint64_t ff_fail_off;   /* dirty: the write at this offset fails, as if the host stopped there */
static int ff_pwrite(void *c, uint64_t off, const void *b, uint32_t n)
{
    if (ff_fail_off && off == ff_fail_off) return 0;
    return pwrite(((FF *)c)->fd, b, n, (off_t)off) == (ssize_t)n;
}
static int ff_flush(void *c) { return fdatasync(((FF *)c)->fd) == 0; }
static int ff_resize(void *c, uint64_t s) { return ftruncate(((FF *)c)->fd, (off_t)s) == 0; }
static Vhdx *ff_open(const char *path, int rw, FF *ff)
{
    char err[200];
    ff->fd = open(path, rw ? O_RDWR : O_RDONLY);
    if (ff->fd < 0) { perror(path); exit(1); }
    struct stat st;
    fstat(ff->fd, &st);
    VhdxIo io = { ff_pread, rw ? ff_pwrite : NULL, rw ? ff_flush : NULL, rw ? ff_resize : NULL, t_random, (uint64_t)st.st_size, ff };
    Vhdx *v = vhdx_open(&io, rw, 0, err, sizeof err);
    if (!v) { printf("refused: %s\n", err); exit(1); }
    return v;
}
static uint8_t *slurp(const char *path, uint64_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    fseek(f, 0, SEEK_END);
    *n = (uint64_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = (uint8_t *)malloc(*n + 1);
    if (fread(b, 1, *n, f) != *n) { perror(path); exit(1); }
    fclose(f);
    return b;
}

/* a test file, 0600 as vslop's own */
static FILE *wopen(const char *path, int flags)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | flags, 0600);
    return fd < 0 ? NULL : fdopen(fd, "wb");
}
int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "unit")) return unit();
    if (argc >= 4 && !strcmp(argv[1], "create")) {
        uint8_t *b;
        size_t n;
        char err[200];
        uint64_t mb = strtoull(argv[3], NULL, 0);
        uint32_t blk = argc > 4 ? (uint32_t)strtoul(argv[4], NULL, 0) << 20 : 0;
        if (!vhdx_build(mb << 20, blk, t_random, &b, &n, err, sizeof err)) { printf("refused: %s\n", err); return 1; }
        FILE *f = wopen(argv[2], O_EXCL);
        if (!f || fwrite(b, 1, n, f) != n || fclose(f)) { perror(argv[2]); return 1; }
        free(b);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "open")) {
        FF ff;
        Vhdx *v = ff_open(argv[2], argc > 3, &ff);
        VhdxInfo in;
        vhdx_info(v, &in);
        printf("size %llu block %u lss %u pss %u parent %d replayed %d present %llu\n", (unsigned long long)in.size, in.block, in.lss,
               in.pss, in.has_parent, in.replayed, (unsigned long long)in.blocks_present);
        return !vhdx_close(v);
    }
    if (argc >= 4 && !strcmp(argv[1], "read")) {
        FF ff;
        uint64_t n;
        uint8_t *raw = slurp(argv[3], &n);
        Vhdx *v = ff_open(argv[2], 0, &ff);
        VhdxInfo in;
        vhdx_info(v, &in);
        if (in.size != n) { printf("FAIL: size %llu, raw %llu\n", (unsigned long long)in.size, (unsigned long long)n); return 1; }
        uint8_t *b = (uint8_t *)malloc(1 << 20);
        for (uint64_t o = 0; o < n; o += 1 << 20) {
            uint32_t k = n - o < (1 << 20) ? (uint32_t)(n - o) : 1 << 20;
            if (!vhdx_read(v, o, b, k) || memcmp(b, raw + o, k)) { printf("FAIL: differs in MB %llu\n", (unsigned long long)(o >> 20)); return 1; }
        }
        vhdx_close(v);
        free(b);
        free(raw);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "write")) {
        FF ff;
        uint64_t n;
        uint8_t *model = slurp(argv[3], &n);
        int count = argc > 4 ? atoi(argv[4]) : 200;
        Vhdx *v = ff_open(argv[2], 1, &ff);
        uint8_t *b = (uint8_t *)malloc(4 << 20);
        for (int i = 0; i < count; i++) {
            uint32_t k = (uint32_t)(rng() % (4 << 20)) + 1;
            if (k > n) k = (uint32_t)n;
            uint64_t o = rng() % (n - k + 1);
            fill(b, k, (uint64_t)i + 1000);
            if (!vhdx_write(v, o, b, k)) { printf("FAIL: write %d: %s\n", i, vhdx_error(v)); return 1; }
            memcpy(model + o, b, k);
            if (!vhdx_read(v, o, b, k) || memcmp(b, model + o, k)) { printf("FAIL: read back %d\n", i); return 1; }
        }
        if (getenv("VHDX_TEST_NOCLOSE")) vhdx_flush(v);   /* left open, as when the process ends */
        else if (!vhdx_close(v)) { printf("FAIL: close\n"); return 1; }
        FILE *f = wopen(argv[3], 0);
        if (!f || fwrite(model, 1, n, f) != n || fclose(f)) { perror(argv[3]); return 1; }
        free(b);
        free(model);
        return 0;
    }
    if (argc >= 4 && !strcmp(argv[1], "dirty")) {
        /* a first write to block 0 of a vhdx_build() file stopped after its
         * log entry is on the disk, before the BAT is written: the file is
         * left with a log to replay (OFFSET = the BAT's file offset) */
        FF ff;
        Vhdx *v = ff_open(argv[2], 1, &ff);
        ff_fail_off = strtoull(argv[3], NULL, 0);
        uint8_t b[4096];
        fill(b, sizeof b, 4242);
        if (vhdx_write(v, 0, b, sizeof b)) { printf("FAIL: the write did not stop\n"); return 1; }
        return 0;   /* no close: the process ends, as after a crash */
    }
    fprintf(stderr, "usage: test_vhdx unit | create FILE MB [BLOCK_MB] | read FILE RAW | write FILE MODEL [N] | open FILE [rw] | dirty FILE BAT_OFFSET\n");
    return 2;
}
