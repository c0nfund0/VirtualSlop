/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_guest_mem.c - checks src/core/guest_mem.h, the one place guest-physical
 * addresses become host pointers, on its own: every boundary of low and high
 * RAM, the hole between them, addresses near 2^64 (SECURITY.md SEC-001/002),
 * the checked rd/wr helpers, and a million random ranges compared against a
 * reference computed in 128-bit arithmetic, which cannot wrap. Built with
 * AddressSanitizer and UBSan by tests/test_guest_mem.sh when available, so
 * any access outside the buffer fails the test too.
 */
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/guest_mem.h"   /* -Isrc; linked with src/core/guest_mem.c */

/* what guest_mem.c uses from the machine (src/core/base.c) */
uint8_t *ram;
uint32_t ram_size;
uint64_t ram_high;

static jmp_buf die_jmp;
static int die_expected;
void die(const char *fmt, ...)
{
    if (die_expected) longjmp(die_jmp, 1);
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr);
    exit(2);
}


static int fails;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

/* What gpa_ptr must return, computed without any chance of wrapping. */
static uint8_t *reference(uint64_t a, uint64_t n)
{
    unsigned __int128 end = (unsigned __int128)a + n;
    if (end <= ram_size) return ram + a;
    if (a >= RAM_HIGH_BASE && end <= (unsigned __int128)RAM_HIGH_BASE + ram_high)
        return ram + ram_size + (a - RAM_HIGH_BASE);
    return NULL;
}

static uint64_t rnd64(void)
{
    static uint64_t x = 0x9E3779B97F4A7C15ull;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return x;
}
/* Values clustered where bugs live: 0, the RAM edges, 4 GB, 2^64. */
static uint64_t edgy(void)
{
    uint64_t edges[] = { 0, ram_size, RAM_HIGH_BASE, RAM_HIGH_BASE + ram_high, 0, 1ull << 32, 1ull << 63 };
    uint64_t r = rnd64();
    switch (r & 3) {
    case 0: return rnd64();                                           /* anything */
    case 1: return edges[(r >> 2) % 7] + ((r >> 8) & 63) - 32;        /* near an edge, either side */
    case 2: return (uint64_t)0 - ((r >> 8) & 0xFFFF);                 /* just below 2^64 */
    default: return (r >> 8) & 0xFFFFF;                               /* small */
    }
}

static void run(uint32_t low, uint64_t high)
{
    ram_size = low; ram_high = high;
    ram = (uint8_t *)malloc((size_t)low + (size_t)high);
    if (!ram) { perror("malloc"); exit(2); }
    memset(ram, 0x5A, (size_t)low + (size_t)high);

    /* low RAM edges */
    CHECK(gpa_ptr(0, low) == ram);
    CHECK(gpa_ptr(0, (uint64_t)low + 1) == NULL);
    CHECK(gpa_ptr(low - 1, 1) == ram + low - 1);
    CHECK(gpa_ptr(low - 1, 2) == NULL);
    CHECK(gpa_ptr(low, 1) == NULL);
    CHECK(gpa_ptr(low, 0) != NULL);                     /* empty range: allowed, never dereferenced */
    /* the SEC-001 / SEC-002 shapes: a + n wraps to something small */
    CHECK(gpa_ptr((uint64_t)0 - 16, 512) == NULL);
    CHECK(gpa_ptr((uint64_t)0 - 8, 16) == NULL);
    CHECK(gpa_ptr(UINT64_MAX, 1) == NULL);
    CHECK(gpa_ptr(0, UINT64_MAX) == NULL);
    CHECK(gpa_ptr(1, UINT64_MAX) == NULL);
    CHECK(gpa_ptr(UINT64_MAX, UINT64_MAX) == NULL);
    CHECK(gpa_low((uint64_t)0 - 16, 512) == NULL);
    CHECK(!chk((uint64_t)0 - 16, 512));
    /* the hole between low RAM and 4 GB, and ranges crossing into high RAM */
    CHECK(gpa_ptr((uint64_t)low + 4096, 1) == NULL);
    CHECK(gpa_ptr(RAM_HIGH_BASE - 1, 1) == NULL);
    CHECK(gpa_ptr(RAM_HIGH_BASE - 1, 2) == NULL);
    /* high RAM */
    if (high) {
        CHECK(gpa_ptr(RAM_HIGH_BASE, high) == ram + low);
        CHECK(gpa_ptr(RAM_HIGH_BASE, high + 1) == NULL);
        CHECK(gpa_ptr(RAM_HIGH_BASE + high - 1, 1) == ram + low + high - 1);
        CHECK(gpa_ptr(RAM_HIGH_BASE + high - 1, 2) == NULL);
        CHECK(gpa_ptr(RAM_HIGH_BASE + high, 1) == NULL);
        CHECK(gpa_low(RAM_HIGH_BASE, 1) == NULL);       /* low-only helper refuses high RAM */
    } else {
        CHECK(gpa_ptr(RAM_HIGH_BASE, 1) == NULL);
    }
    /* checked loads and stores: inside work, outside read as ones and write nothing */
    wr32(16, 0x11223344u);
    CHECK(rd32(16) == 0x11223344u && rd16(16) == 0x3344 && rd8(19) == 0x11);
    CHECK(rd8(low) == 0xFF && rd16(low - 1) == 0xFFFF && rd32(low - 3) == 0xFFFFFFFFu);
    wr8(low, 1); wr16(low - 1, 1); wr32(low - 2, 1);    /* ASan would catch a stray store */
    CHECK(rd8(low - 1) == 0x5A);
    /* copies */
    uint8_t buf[8] = { 1, 2, 3, 4, 5, 6, 7, 8 }, out[8];
    CHECK(gpa_write(100, buf, 8) && gpa_read(100, out, 8) && !memcmp(buf, out, 8));
    CHECK(!gpa_write((uint64_t)0 - 4, buf, 8) && !gpa_read(low - 4, out, 8));
    /* ring indexes: one aligned 16-bit access (gpa_ld16/gpa_st16), a copy
     * at an odd address, nothing outside RAM */
    uint16_t w = 0;
    CHECK(gpa_st16(200, 0x97FF) && gpa_ld16(200, &w) && w == 0x97FF && rd16(200) == 0x97FF);
    CHECK(gpa_st16(301, 0xA55A) && gpa_ld16(301, &w) && w == 0xA55A && rd8(301) == 0x5A && rd8(302) == 0xA5);
    w = 7;
    CHECK(!gpa_ld16(low - 1, &w) && w == 7 && !gpa_st16(low - 1, 1) && !gpa_st16((uint64_t)0 - 1, 1));
    /* gpa_fixed stops vslop rather than return a bad pointer */
    CHECK(gpa_fixed(0x7C00, 512) == ram + 0x7C00);
    die_expected = 1;
    int died = 0;
    if (setjmp(die_jmp)) died = 1; else gpa_fixed(low - 1, 2);
    die_expected = 0;
    CHECK(died);

    /* gpa_ram_pages (GPU-P route A): whole pages of one RAM span only */
    uint64_t off = 1;
    CHECK(gpa_ram_pages(0, low, &off) == ram && off == 0);
    CHECK(gpa_ram_pages(4096, 8192, &off) == ram + 4096 && off == 4096);
    CHECK(gpa_ram_pages(low - 4096, 4096, &off) == ram + low - 4096);
    off = 7;
    CHECK(gpa_ram_pages(0, 0, &off) == NULL && off == 7);          /* empty */
    CHECK(gpa_ram_pages(1, 4096, &off) == NULL);                   /* start not aligned */
    CHECK(gpa_ram_pages(4096, 4095, &off) == NULL);                /* size not whole pages */
    CHECK(gpa_ram_pages(low - 4096, 8192, &off) == NULL);          /* past low RAM */
    CHECK(gpa_ram_pages(low, 4096, &off) == NULL);                 /* the hole */
    CHECK(gpa_ram_pages((uint64_t)0 - 4096, 8192, &off) == NULL);  /* wraps */
    CHECK(gpa_ram_pages(4096, (uint64_t)0 - 4096, &off) == NULL);
    CHECK(gpa_ram_pages(RAM_HIGH_BASE - 4096, 8192, &off) == NULL);/* across into high RAM */
    if (high) {
        CHECK(gpa_ram_pages(RAM_HIGH_BASE, high, &off) == ram + low && off == low);
        CHECK(gpa_ram_pages(RAM_HIGH_BASE + high - 4096, 4096, &off) == ram + low + high - 4096 &&
              off == low + high - 4096);
        CHECK(gpa_ram_pages(RAM_HIGH_BASE + high - 4096, 8192, &off) == NULL);
        CHECK(gpa_ram_pages(RAM_HIGH_BASE + high, 4096, &off) == NULL);
    }
    CHECK(gpa_ram_pages(0, 4096, NULL) == ram);
    /* gpa_pfn_runs: page lists merged into runs of the buffer */
    GpaRun rr[4];
    uint64_t pl[6] = { 3, 4, 5, 1, 2, 9 };
    CHECK(gpa_pfn_runs(pl, 6, rr, 4) == 3 && rr[0].off == 3 * 4096 && rr[0].bytes == 3 * 4096 &&
          rr[1].off == 4096 && rr[1].bytes == 2 * 4096 && rr[2].off == 9 * 4096 && rr[2].bytes == 4096);
    CHECK(gpa_pfn_runs(pl, 6, rr, 2) == 0);                        /* too many runs */
    CHECK(gpa_pfn_runs(pl, 0, rr, 4) == 0);
    uint64_t bad[3] = { 1, low >> 12, 2 };                         /* the first page past low RAM */
    CHECK(gpa_pfn_runs(bad, 3, rr, 4) == 0);
    uint64_t wrap[2] = { 1, UINT64_MAX >> 11 };                    /* pfn << 12 would wrap */
    CHECK(gpa_pfn_runs(wrap, 2, rr, 4) == 0);
    uint64_t one[1] = { UINT64_MAX >> 12 };
    CHECK(gpa_pfn_runs(one, 1, rr, 4) == 0);
    /* gpa_pfn_plan: one run, a window up to 2x, copy, refuse */
    GpaRun pr[8];
    GpaPlan pp;
    uint64_t r1[3] = { 10, 11, 12 };
    CHECK(gpa_pfn_plan(r1, 3, pr, 8, 2, &pp) == GPA_PLAN_ONE && pp.nruns == 1 && pp.off == 10 * 4096 && pp.bytes == 3 * 4096);
    uint64_t w1[4] = { 20, 22, 21, 23 };                           /* window 20..23 = 4 pages for 4: taken */
    CHECK(gpa_pfn_plan(w1, 4, pr, 8, 2, &pp) == GPA_PLAN_WINDOW && pp.nruns == 4 && pp.off == 20 * 4096 && pp.bytes == 4 * 4096);
    uint64_t w2[3] = { 30, 32, 35 };                               /* window 30..35 = 6 pages for 3: 2x, taken */
    CHECK(gpa_pfn_plan(w2, 3, pr, 8, 2, &pp) == GPA_PLAN_WINDOW && pp.off == 30 * 4096 && pp.bytes == 6 * 4096);
    uint64_t w3[3] = { 30, 33, 37 };                               /* 8 pages for 3: more than 2x, copied */
    CHECK(gpa_pfn_plan(w3, 3, pr, 8, 2, &pp) == GPA_PLAN_COPY && pp.bytes == 3 * 4096);
    CHECK(gpa_pfn_plan(w3, 3, pr, 8, 0, &pp) == GPA_PLAN_COPY);     /* windows off */
    CHECK(gpa_pfn_plan(w1, 4, pr, 3, 2, &pp) == GPA_PLAN_COPY && pp.nruns == 0 && pp.bytes == 4 * 4096);   /* too many runs */
    uint64_t rb[2] = { 1, low >> 12 };
    CHECK(gpa_pfn_plan(rb, 2, pr, 8, 2, &pp) == GPA_PLAN_REFUSE);
    CHECK(gpa_pfn_plan(rb, 2, pr, 1, 2, &pp) == GPA_PLAN_REFUSE);   /* not RAM wins over too many runs */
    CHECK(gpa_pfn_plan(rb, 0, pr, 8, 2, &pp) == GPA_PLAN_REFUSE);
    if (high) {   /* the last low page and the first high page: neighbours in the buffer, one run */
        uint64_t edge[3] = { (low >> 12) - 1, RAM_HIGH_BASE >> 12, (RAM_HIGH_BASE >> 12) + 1 };
        CHECK(gpa_pfn_runs(edge, 3, rr, 4) == 1 && rr[0].off == low - 4096 && rr[0].bytes == 3 * 4096);
        uint64_t past[1] = { (RAM_HIGH_BASE + high) >> 12 };
        CHECK(gpa_pfn_runs(past, 1, rr, 4) == 0);
    }

    /* a million random ranges against the reference */
    for (int i = 0; i < 1000000; i++) {
        uint64_t a = edgy(), n = edgy();
        uint8_t *got = gpa_ptr(a, n), *want = reference(a, n);
        if (got != want) {
            fprintf(stderr, "FAIL: gpa_ptr(%llX, %llX) = %p, reference %p\n",
                    (unsigned long long)a, (unsigned long long)n, (void *)got, (void *)want);
            if (++fails > 20) break;
        }
        if (got && n) { got[0] ^= 0; got[n - 1] ^= 0; }  /* both ends must be addressable */
    }
    free(ram);
}

int main(void)
{
    run(2u << 20, 0);                  /* the -m floor, no high RAM */
    run(8u << 20, 1u << 20);           /* small low + high (layout as with a large -m) */
    if (fails) { printf("FAIL: guest_mem.h: %d check(s) failed\n", fails); return 1; }
    printf("PASS: guest_mem.h: RAM edges, the 4 GB hole, addresses near 2^64, checked loads/stores, whole-page ranges and page lists, 2 million random ranges\n");
    return 0;
}
