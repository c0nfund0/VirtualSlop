/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * memlat - memory latency by pointer chasing, to tell whether a guest's
 * slow memory-bound code is address translation (TLB misses and nested
 * page walks) or something else. tools/memlat/README.md says how to read it.
 *
 * For each working set from --min to --max (2x steps) it builds a random
 * cycle through the set and times dependent loads (each load's address is
 * the previous load's value), in two patterns:
 *   line  pages in random order, every cache line of a page (in random
 *         order) before the next page: one TLB miss per 64 loads, so this
 *         is mostly the caches and DRAM
 *   page  one line per 4 KB page, pages in random order: every load is on
 *         a new page, so beyond the TLB's reach almost every load misses
 *         it and walks the page tables (the guest's, and under a
 *         hypervisor also the host's for each step)
 * plus a sequential read bandwidth over the whole buffer. Pinned to one
 * CPU, warmed up, median of --reps runs.
 *
 * Page size of the buffer, so the guest's own pages can be varied too:
 *   Linux   default madvise(MADV_NOHUGEPAGE): 4 KB pages even where THP is
 *           "always"; --hugepages: MADV_HUGEPAGE (and the count of what
 *           the kernel made huge, from /proc/self/smaps)
 *   Windows default normal 4 KB pages; --large: VirtualAlloc
 *           MEM_LARGE_PAGES (needs the "Lock pages in memory" right)
 *
 * Builds: cc -O2 -static -o build/memlat tools/memlat/memlat.c
 *         x86_64-w64-mingw32-gcc -O2 -static -o build/memlat.exe tools/memlat/memlat.c
 * (make build/memlat build/memlat.exe). Single file, no dependencies.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#endif

#define LINE 64
#define PAGE 4096
#define LPP (PAGE / LINE)

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static double now_ns(void)
{
#ifdef _WIN32
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1e9 / (double)f.QuadPart;
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
#endif
}

static void pin(int cpu)
{
#ifdef _WIN32
    if (!SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)1 << cpu))
        fprintf(stderr, "memlat: cannot pin to CPU %d (error %lu)\n", cpu, GetLastError());
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#else
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    if (sched_setaffinity(0, sizeof s, &s)) fprintf(stderr, "memlat: cannot pin to CPU %d: %s\n", cpu, strerror(errno));
#endif
}

/* ---- the buffer ---- */
static char page_note[200];

#ifdef _WIN32
static int lock_right(void)
{
    HANDLE t;
    TOKEN_PRIVILEGES tp;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) return 0;
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    int ok = LookupPrivilegeValueA(NULL, "SeLockMemoryPrivilege", &tp.Privileges[0].Luid) &&
             AdjustTokenPrivileges(t, FALSE, &tp, sizeof tp, NULL, NULL) && GetLastError() == ERROR_SUCCESS;
    CloseHandle(t);
    return ok;
}
static char *buf_alloc(size_t *len, int large)
{
    if (large) {
        SIZE_T lp = GetLargePageMinimum();
        if (!lp) { fprintf(stderr, "memlat: --large: this Windows offers no large pages\n"); exit(1); }
        if (!lock_right()) {
            fprintf(stderr, "memlat: --large needs the \"Lock pages in memory\" right (secpol.msc > Local Policies >\n"
                            "User Rights Assignment > Lock pages in memory: add your user, then sign out and in)\n");
            exit(1);
        }
        *len = (*len + lp - 1) / lp * lp;
        char *p = VirtualAlloc(NULL, *len, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
        if (!p) {
            fprintf(stderr, "memlat: --large: %zu MB of large pages not available (error %lu): free memory, use --max\n"
                            "smaller, or restart Windows\n", *len >> 20, GetLastError());
            exit(1);
        }
        snprintf(page_note, sizeof page_note, "large (%zu KB, MEM_LARGE_PAGES)", (size_t)lp >> 10);
        return p;
    }
    char *p = VirtualAlloc(NULL, *len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    snprintf(page_note, sizeof page_note, "4 KB (normal)");
    return p;
}
#else
static void smaps_count(char *p, size_t len)
{
    FILE *f = fopen("/proc/self/smaps", "r");
    char l[256];
    int in = 0;
    unsigned long long huge = 0;
    while (f && fgets(l, sizeof l, f)) {
        unsigned long long a, b;
        if (sscanf(l, "%llx-%llx ", &a, &b) == 2 && strchr(l, '-') && l[0] != ' ')
            in = a < (uintptr_t)p + len && b > (uintptr_t)p;
        else if (in && !strncmp(l, "AnonHugePages:", 14)) huge += strtoull(l + 14, NULL, 10) << 10;
    }
    if (f) fclose(f);
    size_t n = strlen(page_note);
    snprintf(page_note + n, sizeof page_note - n, ": %llu of %zu MB huge", huge >> 20, len >> 20);
}
static char *buf_alloc(size_t *len, int large)
{
    const size_t hp = 2u << 20;
    *len = (*len + hp - 1) / hp * hp;
    char *m = mmap(NULL, *len + hp, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return NULL;
    char *p = (char *)(((uintptr_t)m + hp - 1) & ~(uintptr_t)(hp - 1));
    if (madvise(p, *len, large ? MADV_HUGEPAGE : MADV_NOHUGEPAGE)) {
        if (large) { fprintf(stderr, "memlat: --hugepages: madvise: %s (THP not in this kernel?)\n", strerror(errno)); exit(1); }
    }
    if (large) {
        FILE *f = fopen("/sys/kernel/mm/transparent_hugepage/enabled", "r");
        char s[128] = "";
        if (f) { if (!fgets(s, sizeof s, f)) s[0] = 0; fclose(f); }
        if (strstr(s, "[never]")) fprintf(stderr, "memlat: --hugepages: THP is \"never\" here; the buffer stays in 4 KB pages\n");
    }
    snprintf(page_note, sizeof page_note, large ? "2 MB asked for (MADV_HUGEPAGE)" : "4 KB (MADV_NOHUGEPAGE)");
    return p;
}
#endif

/* ---- the chains ---- */
static uint32_t *perm;

static void shuffle(uint32_t *a, size_t n)
{
    for (size_t i = 0; i < n; i++) a[i] = (uint32_t)i;
    for (size_t i = n - 1; i > 0; i--) { size_t j = rnd() % (i + 1); uint32_t t = a[i]; a[i] = a[j]; a[j] = t; }
}

/* Links the cycle into buf; returns its first element and its length. */
static void **build(char *buf, size_t ws, int page_mode, size_t *count)
{
    size_t pages = ws / PAGE;
    shuffle(perm, pages);
    void **first = NULL, **prev = NULL;
    size_t n = 0;
    for (size_t i = 0; i < pages; i++) {
        char *pg = buf + (size_t)perm[i] * PAGE;
        if (page_mode) {   /* one line per page, at a line that depends on the page (no cache-set pile-up) */
            void **e = (void **)(pg + ((perm[i] * 37u + 11u) % LPP) * LINE);
            if (prev) *prev = e; else first = e;
            prev = e; n++;
        } else {
            uint32_t lines[LPP];
            shuffle(lines, LPP);
            for (int k = 0; k < LPP; k++) {
                void **e = (void **)(pg + lines[k] * LINE);
                if (prev) *prev = e; else first = e;
                prev = e; n++;
            }
        }
    }
    *prev = first;
    *count = n;
    return first;
}

static void *volatile sink;
/* Follows the chain from *pp for `loads` loads and leaves *pp where it
 * stopped: the next run goes on from there, so a working set larger than
 * one run's loads is not re-read from the warm part. */
static double chase(void ***pp, size_t loads)
{
    void **p = *pp;
    double t = now_ns();
    for (size_t i = 0; i < loads; i += 8) {
        p = *p; p = *p; p = *p; p = *p; p = *p; p = *p; p = *p; p = *p;
    }
    t = now_ns() - t;
    sink = p;
    *pp = p;
    return t / (double)loads;
}

static int cmpd(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

static double measure(char *buf, size_t ws, int page_mode, int reps, size_t maxloads)
{
    size_t n;
    void **p = build(buf, ws, page_mode, &n);
    size_t loads = n * 4 > maxloads ? maxloads : n * 4;
    if (loads < (1u << 16)) loads = 1u << 16;
    loads = (loads + 7) & ~(size_t)7;
    chase(&p, n < maxloads ? ((n + 7) & ~(size_t)7) : maxloads);   /* warm up: caches and TLB */
    double r[64];
    if (reps > 64) reps = 64;
    for (int i = 0; i < reps; i++) r[i] = chase(&p, loads);
    qsort(r, (size_t)reps, sizeof r[0], cmpd);
    return r[reps / 2];
}

static double bandwidth(char *buf, size_t len, int reps)
{
    double best = 0;
    for (int i = 0; i < reps; i++) {
        const uint64_t *q = (const uint64_t *)buf;
        uint64_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        double t = now_ns();
        for (size_t k = 0; k < len / 8; k += 4) { s0 += q[k]; s1 += q[k + 1]; s2 += q[k + 2]; s3 += q[k + 3]; }
        t = now_ns() - t;
        sink = (void *)(uintptr_t)(s0 + s1 + s2 + s3);
        double gbs = (double)len / t;   /* bytes per ns = GB/s */
        if (gbs > best) best = gbs;
    }
    return best;
}

static void usage(void)
{
    fprintf(stderr,
        "usage: memlat [--min KB] [--max MB] [--cpu N] [--reps N] [--loads N] [--csv] [--quick]\n"
#ifdef _WIN32
        "              [--large]       buffer in large pages (needs the Lock pages in memory right)\n"
#else
        "              [--hugepages]   buffer in transparent huge pages (default: 4 KB, MADV_NOHUGEPAGE)\n"
#endif
        "defaults: --min 16 --max 1024 --cpu 0 --reps 5 --loads 4194304\n");
    exit(2);
}

int main(int argc, char **argv)
{
    size_t minkb = 16, maxmb = 1024, maxloads = 1u << 22;
    int cpu = 0, reps = 5, csv = 0, large = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--min") && v) { minkb = strtoull(v, NULL, 10); i++; }
        else if (!strcmp(a, "--max") && v) { maxmb = strtoull(v, NULL, 10); i++; }
        else if (!strcmp(a, "--cpu") && v) { cpu = atoi(v); i++; }
        else if (!strcmp(a, "--reps") && v) { reps = atoi(v); i++; }
        else if (!strcmp(a, "--loads") && v) { maxloads = strtoull(v, NULL, 10); i++; }
        else if (!strcmp(a, "--csv")) csv = 1;
        else if (!strcmp(a, "--quick")) { reps = 3; maxloads = 1u << 20; }
        else if (!strcmp(a, "--large") || !strcmp(a, "--hugepages")) large = 1;
        else usage();
    }
    if (minkb < 16) minkb = 16;
    if (maxmb < 1 || (maxmb << 10) < minkb || reps < 1 || maxloads < 8) usage();
    pin(cpu);
    size_t len = maxmb << 20;
    char *buf = buf_alloc(&len, large);
    while (!buf && maxmb > 16) {   /* not that much memory: halve */
        maxmb /= 2; len = maxmb << 20;
        fprintf(stderr, "memlat: cannot allocate the buffer; trying --max %zu\n", maxmb);
        buf = buf_alloc(&len, large);
    }
    if (!buf) { fprintf(stderr, "memlat: cannot allocate memory\n"); return 1; }
    memset(buf, 1, len);   /* touch: every page present (and huge, where it can be) before timing */
#ifndef _WIN32
    smaps_count(buf, len);
#endif
    perm = malloc(sizeof *perm * (len / PAGE));
    if (!perm) { fprintf(stderr, "memlat: out of memory\n"); return 1; }

    if (csv) printf("# memlat cpu=%d reps=%d loads=%zu pages=%s\nws_kb,line_ns,page_ns\n", cpu, reps, maxloads, page_note);
    else {
        printf("memlat: ns per dependent load, median of %d; CPU %d; buffer %zu MB, pages %s\n", reps, cpu, len >> 20, page_note);
        printf("%12s %10s %10s\n", "working set", "line", "page");
    }
    for (size_t kb = minkb; kb <= (maxmb << 10); kb *= 2) {
        double l = measure(buf, kb << 10, 0, reps, maxloads);
        double p = measure(buf, kb << 10, 1, reps, maxloads);
        if (csv) printf("%zu,%.2f,%.2f\n", kb, l, p);
        else if (kb < 1024) printf("%9zu KB %10.2f %10.2f\n", kb, l, p);
        else printf("%9zu MB %10.2f %10.2f\n", kb >> 10, l, p);
        fflush(stdout);
    }
    double bw = bandwidth(buf, len, reps);
    if (csv) printf("bw_mb,gb_per_s\n%zu,%.2f\n", len >> 20, bw);
    else printf("sequential read: %.2f GB/s over %zu MB (best of %d)\n", bw, len >> 20, reps);
    return 0;
}
