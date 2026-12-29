/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * guest_mem.h - the one place where guest-physical addresses become host
 * pointers. Included by vslop_core.h right after `ram`, `ram_size` and
 * `ram_high` are declared.
 *
 * Why this file exists: guest RAM is one block of vslop's own memory, so a
 * host pointer is just `ram + address`. If the address comes from the guest
 * and the range check is wrong, the guest reads or writes vslop's memory: a
 * VM escape. The first security review found two (SECURITY.md SEC-001,
 * SEC-002); both were a hand-written `a + n <= ram_size` that wraps around
 * for addresses near 2^64, and there were six separately written copies of
 * the check. Now there is one, here, and nothing else may compute
 * `ram + x` or index `ram[x]` (tests/test_guest_mem.sh enforces that; the
 * platform layers' RAM setup is the only exception, marked "guest-ram-setup").
 *
 * Layout (see vslop_core.h): low RAM is guest-physical [0, ram_size) at
 * ram[0 ...]; high RAM is [RAM_HIGH_BASE, RAM_HIGH_BASE + ram_high) at
 * ram[ram_size ...]. The two are not contiguous in the guest, so a range
 * that crosses from one into the other is refused.
 *
 * Rules for callers:
 *  - A guest-chosen address goes through gpa_ptr()/gpa_read()/gpa_write(),
 *    and the pointer is used for exactly the n bytes that were checked.
 *  - Read a structure that lives in guest memory once, into a local copy
 *    (gpa_read), then validate and use the copy: another guest CPU can change
 *    the original at any time (SEC-005).
 *  - Addresses vslop itself chooses (BIOS data area, ACPI tables, the kernel
 *    loader's buffers) use gpa_fixed(), which stops vslop with a message if
 *    the range is not in low RAM instead of corrupting memory.
 *
 * No arithmetic here forms a + n: every comparison is of the form
 * `n <= limit - a` after `a <= limit`, which cannot wrap.
 */

/* Host pointer to guest-physical [a, a + n) in low or high RAM, or NULL if
 * any byte of the range is not RAM. n == 0 is allowed (nothing to access). */
#ifndef VSLOP_CORE_GUEST_MEM_H
#define VSLOP_CORE_GUEST_MEM_H
#include "core/base.h"

uint8_t *gpa_ptr(uint64_t a, uint64_t n);
uint8_t *gpa_low(uint64_t a, uint64_t n);
int chk(uint64_t a, uint64_t n);
int gpa_read(uint64_t a, void *dst, uint64_t n);
int gpa_write(uint64_t a, const void *src, uint64_t n);
uint8_t *gpa_fixed(uint64_t a, uint64_t n);
void gpa_clear_all(void);
uint64_t gpa_total(void);
void gpa_save_all(void *dst);
void gpa_load_all(const void *src);
/* For the snapshot file only (src/core/vslop_snap.c), every vCPU parked:
 * bytes [off, off + n) of RAM in the file's order (low RAM, then the RAM
 * above 4 GB), so a save writes and a load reads them in place, in
 * pieces, without a copy of the whole. NULL when the range is not inside. */
uint8_t *gpa_ram_span(uint64_t off, uint64_t n);
/* GPU-P route A (docs/GPUP_PLAN.md "Route A: guest RAM as a section"):
 * guest-physical [a, a + n) as whole 4 KB pages of RAM, for a host object
 * made over the guest's own pages. a and n page aligned, n > 0, all of it
 * in low RAM or all of it in high RAM (never across the hole below 4 GB,
 * never firmware, device memory or the IoSpace); then the host pointer,
 * contiguous for all n bytes, and *off its offset in the RAM buffer's file
 * order (gpa_ram_span()'s), which is also its offset in the platform's
 * section when guest RAM is one (host_ram_section()). NULL otherwise. */
#define GPA_PAGE 4096u
uint8_t *gpa_ram_pages(uint64_t a, uint64_t n, uint64_t *off);
/* The same for a guest's page list (guest page frame numbers, in the
 * order the host object sees them: SETEXISTINGSYSMEMPAGES): every page
 * checked as above, then neighbours whose buffer offsets follow each other
 * merged into runs {off, bytes}. Returns the number of runs (1..max_runs),
 * or 0 when count is 0, a page is not RAM, or more than max_runs runs
 * would be needed (nothing in runs[] to be used then). */
typedef struct { uint64_t off, bytes; } GpaRun;
uint32_t gpa_pfn_runs(const uint64_t *pfn, uint32_t count, GpaRun *runs, uint32_t max_runs);
/* Route A's choice for one guest allocation's page list (docs/GPUP_PLAN.md
 * "Route A: the hybrid"). The host driver takes an existing-system-memory
 * allocation only over one region of host memory (test73), so:
 *   GPA_PLAN_ONE     the pages are one run of the section: one host
 *                    allocation straight over [off, off + bytes);
 *   GPA_PLAN_WINDOW  the runs lie in a window of the section no larger
 *                    than win_max_x times the allocation (and at most
 *                    HOST_RAM_VIEW_PAGES): one host allocation over the
 *                    window [off, off + bytes), the guest's GPU mappings
 *                    split into one per run (runs[i] -> window offset
 *                    runs[i].off - off); the whole window is pinned;
 *   GPA_PLAN_COPY    anything else (more than max_runs runs, or a window
 *                    too large): route B's buffer and copies;
 *   GPA_PLAN_REFUSE  no pages, or a page that is not guest RAM.
 * nruns: the runs filled in (0 for COPY past max_runs, and REFUSE).
 * max_runs bounds both the runs and the GPU mappings one allocation may
 * need. off/bytes: ONE and WINDOW's range of the section; COPY's bytes
 * the allocation's size. Returns kind. */
enum { GPA_PLAN_REFUSE, GPA_PLAN_COPY, GPA_PLAN_ONE, GPA_PLAN_WINDOW };
typedef struct { int kind; uint32_t nruns; uint64_t off, bytes; } GpaPlan;
int gpa_pfn_plan(const uint64_t *pfn, uint32_t count, GpaRun *runs, uint32_t max_runs, uint32_t win_max_x, GpaPlan *p);
uint8_t rd8(uint32_t a);
void wr8(uint32_t a, uint8_t v);
uint16_t rd16(uint32_t a);
void wr16(uint32_t a, uint16_t v);
uint32_t rd32(uint32_t a);
void wr32(uint32_t a, uint32_t v);
uint16_t rd16_p(const uint8_t *p);
uint32_t rd32_p(const uint8_t *p);

/* A 16-bit field the guest may change while vslop reads it, or read while
 * vslop writes it (a virtqueue's ring indexes): one aligned 16-bit load or
 * store, never a copy. gpa_read()'s memcpy() may move the two bytes one at
 * a time - in the MinGW build it is msvcrt's memcpy(), called out of line -
 * and an index the driver moves from 0x97FF to 0x9800 meanwhile then reads
 * as 0x98FF (virtio-net on WHP, 2026-12-18: "available index ran ahead of
 * the queue", the network dead until a reboot). A field at an odd address
 * is the guest's own doing and gets no such promise. 1 = done, 0 = not RAM.
 * Inline here so each stays one move in its caller (tests/test_guest_mem.sh
 * disassembles tests/test_ring_access.c to check). */
MAYBE_UNUSED static inline int gpa_ld16(uint64_t a, uint16_t *v)
{
    const uint8_t *g = gpa_ptr(a, 2);
    if (!g) return 0;
    if ((uintptr_t)g & 1) memcpy(v, g, 2);
    else *v = *(const volatile uint16_t *)(const void *)g;
    return 1;
}
MAYBE_UNUSED static inline int gpa_st16(uint64_t a, uint16_t v)
{
    uint8_t *g = gpa_ptr(a, 2);
    if (!g) return 0;
    if ((uintptr_t)g & 1) memcpy(g, &v, 2);
    else *(volatile uint16_t *)(void *)g = v;
    return 1;
}

/* For descriptor rings whose "done"/"valid" bit lives in one word of a
 * bigger entry (xHCI's cycle bit, e1000e's DD): that word is read first or
 * written last, as one 32-bit access, with a full fence between it and the
 * rest - neither the compiler nor a byte-wise memcpy() may let the guest see
 * the bit with stale fields beside it, or vslop take a stale field beside a
 * fresh bit. p comes from gpa_ptr(); a word at an unaligned address is the
 * guest's own doing and is copied. */
#if defined(_MSC_VER) && !defined(__clang__)
#define gm_fence() __faststorefence()   /* what <windows.h>'s MemoryBarrier() is on x64; <intrin.h> via plat.h */
#else
#define gm_fence() __sync_synchronize()
#endif
MAYBE_UNUSED static inline uint32_t gm_ld32(const uint8_t *p)
{
    uint32_t v;
    if ((uintptr_t)p & 3) memcpy(&v, p, 4);
    else v = *(const volatile uint32_t *)(const void *)p;
    return v;
}
MAYBE_UNUSED static inline void gm_st32(uint8_t *p, uint32_t v)
{
    if ((uintptr_t)p & 3) memcpy(p, &v, 4);
    else *(volatile uint32_t *)(void *)p = v;
}

#endif /* VSLOP_CORE_GUEST_MEM_H */
