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
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "core/guest_mem.h"   /* -Isrc; linked with src/core/guest_mem.c */

/* what guest_mem.c uses from the machine (src/core/base.c) */
uint8_t *ram;
uint32_t ram_size;
uint64_t ram_high;

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static int locked;                 /* how often the lock was taken */
PLAT_TLS int plat_lock_depth;
void plat_lock(void) { pthread_mutex_lock(&mtx); locked++; }
void plat_unlock(void) { pthread_mutex_unlock(&mtx); }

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

/* Memory that comes and goes (-mem-max): one thread gives blocks back, their
 * memory inaccessible as VirtualFree() leaves it on Windows, while this one
 * reads and writes there without the lock, as a vCPU's instruction emulation
 * does. An access to a block that is gone ends the test. */
#define HBLK 4u
static int hot_stop;
static void *hot_owner(void *arg)
{
    (void)arg;
    for (uint32_t k = 0; k < 20000; k++) {
        uint32_t i = k % HBLK;
        uint8_t *h = gpa_hot.host + ((uint64_t)i << gpa_hot.shift);
        LOCK();
        if (gpa_hot.st[i] == GPA_HOT_ON) { gpa_hot.st[i] = GPA_HOT_OFF; mprotect(h, 1u << gpa_hot.shift, PROT_NONE); }
        else { mprotect(h, 1u << gpa_hot.shift, PROT_READ | PROT_WRITE); gpa_hot.st[i] = GPA_HOT_ON; }
        UNLOCK();
    }
    __atomic_store_n(&hot_stop, 1, __ATOMIC_SEQ_CST);
    return NULL;
}
static void hot(void)
{
    uint8_t low[16], b[16];
    ram_size = 2u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    gpa_hot.base = 5ull << 30; gpa_hot.shift = 16; gpa_hot.nblk = HBLK; gpa_hot.size = HBLK << 16;
    gpa_hot.host = (uint8_t *)mmap(NULL, gpa_hot.size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    locked = 0;
    CHECK(gpa_read(16, low, 16) && gpa_write(16, low, 16) && !locked);          /* ordinary RAM: no lock taken */
    CHECK(!gpa_read(gpa_hot.base, b, 16) && locked == 1 && !gpa_is_hot(gpa_hot.base - 1));
    pthread_t t;
    if (pthread_create(&t, NULL, hot_owner, NULL)) { fails++; return; }
    uint32_t done = 0, s = 1;
    while (!__atomic_load_n(&hot_stop, __ATOMIC_SEQ_CST)) {
        s = s * 1103515245u + 12345u;
        uint64_t a = gpa_hot.base + (s >> 8) % (gpa_hot.size - 16);
        done += (uint32_t)((s & 0x40000000u) ? gpa_write(a, low, 16) : gpa_read(a, b, 16));
    }
    pthread_join(t, NULL);
    CHECK(done > 0 && !plat_lock_depth);
    munmap(gpa_hot.host, gpa_hot.size);
    memset(&gpa_hot, 0, sizeof gpa_hot);
    free(ram); ram = NULL;
}

int main(void)
{
    hot();
    run(2u << 20, 0);                  /* the -m floor, no high RAM */
    run(8u << 20, 1u << 20);           /* small low + high (layout as with a large -m) */
    if (fails) { printf("FAIL: guest_mem.h: %d check(s) failed\n", fails); return 1; }
    printf("PASS: guest_mem.h: RAM edges, the 4 GB hole, addresses near 2^64, checked loads/stores, 2 million random ranges, blocks taken back under a reader\n");
    return 0;
}
