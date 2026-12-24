/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * bench64.h - what vslbench64's shared part (bench64.c, work.S) needs from
 * its platform, and what it offers. Two platforms implement it: the
 * benchmark OS (kernel.c: bare metal or a VM, no operating system) and
 * vslbench-host (host.c: Linux or Windows user process). Both run the same
 * CPU, memory and multi-CPU tests with the same code and print the same
 * results block, so their numbers compare directly (bench/compare64.py).
 *
 * Results block (bench/README.md "vslbench64"), one record per line:
 *   VSLBENCH64 v1 begin
 *   VSLBENCH64 v1 env KEY VALUE...        (VALUE is the rest of the line)
 *   VSLBENCH64 v1 result NAME UNIT VALUE  (VALUE a number, or n/a, fault,
 *                                          timeout followed by a reason)
 *   VSLBENCH64 v1 end
 * UNIT ending in "/s": higher is better; "ns": lower is better.
 */
#ifndef VSLBENCH64_BENCH64_H
#define VSLBENCH64_BENCH64_H
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

#define B64_VERSION  "1"
#if defined(_WIN32)
#define B_PRINTF(a, b) __attribute__((format(gnu_printf, a, b)))
#else
#define B_PRINTF(a, b) __attribute__((format(printf, a, b)))
#endif
#define B64_MAXCPU   64

/* ---- the platform: kernel.c or host.c ---- */
uint64_t bp_ns(void);                 /* monotonic nanoseconds */
void bp_out(const char *s);           /* progress text (screen + serial, or stdout) */
/* Memory for one test, 4 KB aligned, valid until bp_mem_reset(); NULL when
 * there is not enough. pages4k: from memory mapped with 4 KB pages (the
 * TLB test); otherwise the largest pages the platform has. */
void *bp_mem(uint64_t bytes, int pages4k);
void bp_mem_reset(void);
int bp_mem_bigpages(void);            /* 1 when ordinary bp_mem() memory uses 2 MB pages */
int bp_ncpu(void);                    /* CPUs that can run jobs */
/* Run fn(0..n-1, arg) on n CPUs at once (index 0 on the calling CPU) and
 * wait for all. 0 when every one finished. */
int bp_parallel(int n, void (*fn)(int idx, void *arg), void *arg);
/* Run t(arg) so that a fault or a hang ends only that test: 0 when it
 * returned, else -1 with the reason in why ("fault #GP", "timeout"). */
int bp_try(void (*t)(void *arg), void *arg, double max_s, char *why, size_t whyn);

/* ---- shared (bench64.c) ---- */
int b_vsnprintf(char *buf, size_t n, const char *fmt, va_list ap);
int b_snprintf(char *buf, size_t n, const char *fmt, ...) B_PRINTF(3, 4);
void b_printf(const char *fmt, ...) B_PRINTF(1, 2);

typedef uint64_t (*b_fn)(void *ctx, uint64_t n);
extern double b_seconds;      /* how long each test repeats its unit (default 2) */
/* Units per second of fn(ctx, n) (n units per call), repeated for about
 * `seconds`; 0 when the clock did not move. */
double b_rate(b_fn fn, void *ctx, double seconds);

enum { B_OK, B_NA, B_FAULT, B_TIMEOUT };
void b_result(const char *name, const char *unit, int status, double value, const char *note);
void b_env(const char *key, const char *fmt, ...) B_PRINTF(2, 3);
void b_block(void);           /* print the results block */
/* The note for a B_NA result the running test can set before returning B_NAV */
extern char b_note[64];
#define B_NAV (-1.0e300)

typedef struct btest {
    const char *name, *unit;
    double (*run)(const struct btest *t);   /* the value, or B_NAV with b_note */
    uint64_t arg;
    double max_s;                           /* the watchdog's limit; 0: default */
} btest;
void b_run(const btest *t);

/* the CPU, memory and multi-CPU tests both platforms run */
void b_run_common(void);
void b_run_smp(void);
/* the results so far, for an on-screen summary */
int b_nresults(void);
int b_result_text(int i, char *t, size_t n);
/* CPUID helpers */
void b_cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]);
int b_has_sse42(void);
int b_has_avx2fma(void);              /* AVX2 + FMA, and the OS saves ymm */
void b_cpu_name(char *out, size_t n); /* the brand string, spaces kept */
void b_hv_vendor(char *out, size_t n);/* leaf 0x40000000's 12 bytes, printable only */
int b_hv_bit(void);                   /* CPUID.1:ECX[31] */
void b_cpuid_max(uint32_t *basic, uint32_t *ext);   /* the highest leaves */

/* ---- work.S ---- */
uint64_t w_alu(uint64_t n);
uint64_t w_muldiv(uint64_t n);
uint64_t w_branch(uint64_t n);
uint64_t w_sse2(uint64_t n);
uint64_t w_avx2(uint64_t n);
uint64_t w_crc32(const void *buf, uint64_t bytes, uint64_t passes);
uint64_t w_read(const void *buf, uint64_t bytes);
uint64_t w_write(void *buf, uint64_t bytes);
uint64_t w_copy(void *dst, const void *src, uint64_t bytes);
void *w_chase(void *p, uint64_t n);
uint64_t w_cpuid(uint64_t n);
uint64_t w_rdtsc(uint64_t n);
uint64_t w_touch(void *buf, uint64_t pages);

#endif /* VSLBENCH64_BENCH64_H */
