/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_rust_pflash.c - the Rust pilot's flash chip (src/rust/pflash.rs)
 * against the C one (src/dev/dev_pflash.c), operation by operation
 * (docs/RUST_PILOT.md). Both are linked into this program: the Rust
 * library exports the dev_pflash.h names, and tests/test_rust_pflash.sh
 * compiles dev_pflash.c with -Dpflash_init=c_pflash_init etc.
 *
 * Checked: the PFlash struct has the layout the Rust side assumes; then
 * every input (files named on the command line, in the fuzz harness's
 * format: tests/fuzz/fuzz_pflash.c; and seeded random sequences) is run on
 * two chips over two identical buffers, and after every operation the
 * return value, the registers (cmd, wcycle, status, writes) and the whole
 * buffer with guard bytes must be the same. The CFI table is compared
 * for every store size up to 4 MB.
 *
 *   test_rust_pflash [-n RANDOM_RUNS] [FILE...]
 * Built with -DDIFF_FUZZ it is a libFuzzer target instead (no main()).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dev/dev_pflash.h"   /* -Isrc: the Rust names */

void c_pflash_init(PFlash *f, uint8_t *mem, uint32_t len);
void c_pflash_reset(PFlash *f);
uint64_t c_pflash_read(PFlash *f, uint32_t off, int size);
void c_pflash_write(PFlash *f, uint32_t off, int size, uint64_t val);
uint32_t c_pflash_take_dirty(PFlash *f);

#define GUARD 64
#define MAXLEN (64 * 4096)
static uint8_t bc[GUARD + MAXLEN + GUARD], br[sizeof bc];
static unsigned long nops, nruns;

static void fail(const char *what, size_t op)
{
    fprintf(stderr, "FAIL: C and Rust differ: %s (operation %zu of run %lu)\n", what, op, nruns);
    exit(1);
}

static void same(const PFlash *c, const PFlash *r, size_t op)
{
    if (c->cmd != r->cmd) fail("cmd", op);
    if (c->wcycle != r->wcycle) fail("wcycle", op);
    if (c->status != r->status) fail("status", op);
    if (c->writes != r->writes) fail("writes", op);
    if (c->len != r->len) fail("len", op);
    if (memcmp(bc, br, sizeof bc)) fail("buffer", op);
}

/* One input in fuzz_pflash.c's format: d[0] picks the size (1-64 blocks),
 * then 11-byte operations: kind, size, u32 offset, u40 value. */
static void run(const uint8_t *d, size_t n)
{
    if (n < 1) return;
    nruns++;
    uint32_t len = (uint32_t)((d[0] & 63) + 1) * PFLASH_BLOCK;
    memset(bc, 0xA5, sizeof bc);
    for (uint32_t i = 0; i < len; i++) bc[GUARD + i] = (uint8_t)(i * 7);
    memcpy(br, bc, sizeof bc);
    PFlash c, r;
    c_pflash_init(&c, bc + GUARD, len);
    pflash_init(&r, br + GUARD, len);
    same(&c, &r, 0);
    size_t op = 0;
    for (size_t p = 1; p + 11 <= n; p += 11, op++) {
        const uint8_t *o = d + p;
        int size = o[1];
        if (o[0] & 4) size = (int8_t)o[1];   /* negative sizes too */
        uint32_t off = (uint32_t)o[2] | (uint32_t)o[3] << 8 | (uint32_t)o[4] << 16 | (uint32_t)o[5] << 24;
        if (o[0] & 2) off %= len + 16;
        uint64_t v = 0;
        for (int i = 0; i < 5; i++) v |= (uint64_t)o[6 + i] << (8 * i);
        if (o[0] & 8) v |= (uint64_t)o[9] << 56;   /* high bytes for 8-byte programs */
        if (o[0] & 1) {
            c_pflash_write(&c, off, size, v);
            pflash_write(&r, off, size, v);
        } else if (c_pflash_read(&c, off, size) != pflash_read(&r, off, size)) {
            fail("read value", op);
        }
        same(&c, &r, op);
        if (o[0] == 0xFE) { c_pflash_reset(&c); pflash_reset(&r); same(&c, &r, op); }
        if (o[0] & 0x10 && c_pflash_take_dirty(&c) != pflash_take_dirty(&r)) fail("take_dirty", op);
        nops++;
    }
    if (c_pflash_take_dirty(&c) != pflash_take_dirty(&r)) fail("final take_dirty", op);
}

/* xorshift64*: the random runs are the same every time */
static uint64_t rs = 0x9E3779B97F4A7C15ull;
static uint8_t rnd(void)
{
    rs ^= rs >> 12; rs ^= rs << 25; rs ^= rs >> 27;
    return (uint8_t)((rs * 0x2545F4914F6CDD1Dull) >> 56);
}

#ifdef DIFF_FUZZ
/* libFuzzer: clang -fsanitize=fuzzer,address -DDIFF_FUZZ (docs/RUST_PILOT.md) */
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);
int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) { run(d, n); return 0; }
#else
int main(int argc, char **argv)
{
    /* the layout pflash.rs also asserts at compile time */
    if (sizeof(PFlash) != 24 || offsetof(PFlash, len) != 8 || offsetof(PFlash, cmd) != 12 ||
        offsetof(PFlash, wcycle) != 13 || offsetof(PFlash, status) != 14 || offsetof(PFlash, writes) != 16) {
        fprintf(stderr, "FAIL: PFlash layout is not the one src/rust/pflash.rs assumes\n");
        return 1;
    }
    long random_runs = 2000;
    int a = 1;
    if (a + 1 < argc && !strcmp(argv[a], "-n")) { random_runs = atol(argv[a + 1]); a += 2; }
    unsigned long files = 0;
    for (; a < argc; a++) {
        FILE *f = fopen(argv[a], "rb");
        if (!f) { perror(argv[a]); return 1; }
        static uint8_t buf[1 << 20];
        size_t n = fread(buf, 1, sizeof buf, f);
        fclose(f);
        run(buf, n);
        files++;
    }
    /* Random sequences, biased toward what makes the chip do something:
     * command bytes OVMF uses, offsets near the store, small sizes. */
    static const uint8_t cmds[] = { 0x00, 0xFF, 0xF0, 0x10, 0x40, 0x20, 0x28, 0xD0, 0x60, 0x01,
                                    0x2F, 0x50, 0x70, 0x90, 0x98, 0xE8, 0x42 };
    static uint8_t in[1 + 11 * 400];
    for (long i = 0; i < random_runs; i++) {
        size_t n = 1 + 11 * (size_t)(1 + rnd() % 400);
        in[0] = rnd();
        for (size_t p = 1; p + 11 <= n; p += 11) {
            for (int k = 0; k < 11; k++) in[p + k] = rnd();
            in[p] |= 2;                          /* near the store, mostly */
            if (rnd() & 7) in[p] &= ~4;          /* sizes 0..255 mostly */
            if (rnd() & 3) in[p + 1] &= 15;      /* small sizes mostly */
            if (rnd() & 1) in[p + 6] = cmds[rnd() % sizeof cmds];
            if (!(rnd() & 31)) in[p] &= ~2;      /* anywhere in 4 GB */
        }
        run(in, n);
    }
    /* The CFI table depends on the store's size: every size up to 4 MB
     * (OVMF's own stores are 128 KB and 528 KB), all 256 query bytes. */
    static uint8_t big[1024 * 4096];
    for (uint32_t blocks = 1; blocks <= 1024; blocks++) {
        PFlash c, r;
        c_pflash_init(&c, big, blocks * PFLASH_BLOCK);
        pflash_init(&r, big, blocks * PFLASH_BLOCK);
        c_pflash_write(&c, 0x55, 1, 0x98);
        pflash_write(&r, 0x55, 1, 0x98);
        for (uint32_t o = 0; o < 0x110; o++)
            for (int sz = 1; sz <= 8; sz *= 2)
                if (c_pflash_read(&c, o, sz) != pflash_read(&r, o, sz)) {
                    fprintf(stderr, "FAIL: C and Rust differ: CFI byte %#x size %d, store of %u blocks\n", o, sz, blocks);
                    return 1;
                }
    }
    printf("%lu files, %ld random runs, %lu operations: C and Rust agree (and CFI for 1-1024 blocks)\n", files, random_runs, nops);
    return 0;
}
#endif
