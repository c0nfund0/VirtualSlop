/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * mem_pages.h - -mem-pages auto|large|small: whether guest RAM sits in
 * large (2 MB) host pages.
 *
 * Why: the guest's memory accesses go through two translations, the
 * guest's page tables and the hypervisor's (EPT/NPT, "SLAT"). When the host
 * backs guest RAM with 4 KB pages the second level is 4 KB too, so the TLB
 * covers little of a large working set and every miss walks both levels.
 * With 2 MB host pages the hypervisor can use 2 MB entries: the TLB covers
 * 512 times as much and a walk is a level shorter. tools/memlat measures it.
 *
 * What the platforms do with it (the allocation is theirs; this module
 * holds the decision, the sizes and the stat line):
 *   Linux/KVM   the RAM buffer is aligned to 2 MB and madvise(MADV_HUGEPAGE)
 *               asks for transparent huge pages; KVM then maps 2 MB in its
 *               EPT/NPT. Needs THP "always" or "madvise" (no privilege);
 *               the kernel fills it as the guest touches memory, and may
 *               give 4 KB pages where it finds no free 2 MB piece. `stat`
 *               counts how much is huge now (/proc/self/smaps).
 *   Windows/WHP VirtualAlloc(MEM_LARGE_PAGES), all at start, which needs
 *               the "Lock pages in memory" right (SeLockMemoryPrivilege);
 *               vslop enables it for that one call and then removes it from
 *               its token. Large pages are locked: never paged out.
 *
 * Modes (owner, 2026-12-19: an option, off by default):
 *   small  the default: never tries (vslop's behaviour before)
 *   large  asked for: when they cannot be had, vslop explains why and what
 *          an administrator has to do (mem_pages_explain()), then refuses
 *          to start - except in the Windows window, where a dialog offers
 *          "continue with normal pages" or cancel
 *   auto   tries, and falls back to small pages with a one-line note
 *
 * Alignment: the buffer starts on a large-page boundary, so low RAM (from
 * guest address 0) and high RAM (from 4 GB, which only exists when low RAM
 * is the full RAM_LOW_MAX of 3 GB) both start on one, as their guest
 * addresses do; mp_ranges_aligned() checks that.
 */
#ifndef VSLOP_CORE_MEM_PAGES_H
#define VSLOP_CORE_MEM_PAGES_H
#include <stddef.h>
#include <stdint.h>

enum { MP_AUTO, MP_LARGE, MP_SMALL };
extern int g_mem_pages;                  /* -mem-pages, MP_SMALL by default */
int mem_pages_option(const char *v);     /* 1 = a valid value, now set */
const char *mem_pages_name(int mode);

#define MP_LARGE_PAGE (2ull << 20)       /* what the platforms ask for */

/* What the platform's RAM allocation got. */
typedef struct {
    int large;          /* 1: large pages (Windows: all of it; Linux: asked for) */
    uint64_t page;      /* their size in bytes */
    uintptr_t start;    /* the buffer and its size (rounded up) */
    uint64_t bytes;
    char why[256];      /* not large: why, for the note and `stat` */
} MemPagesState;
extern MemPagesState mem_pages;
/* The platform's count of guest RAM bytes in large pages right now (Linux:
 * transparent huge pages come and go); NULL: all of it when large. */
extern int (*mem_pages_probe)(uint64_t *huge);

uint64_t mp_align_up(uint64_t n, uint64_t a);   /* a: a power of two */
/* After trying (large_ok = the attempt worked, or 0 when not tried): */
enum { MP_DO_SMALL, MP_DO_LARGE, MP_DO_REFUSE };
int mp_decide(int mode, int large_ok);
/* 1 = with the buffer at `host`, low RAM at guest 0 and high RAM at 4 GB
 * (when there is any) each start on a `page` boundary in both spaces */
int mp_ranges_aligned(uintptr_t host, uint64_t low, uint64_t high, uint64_t page);
/* Large-page bytes in [start, start + len), from the text of
 * /proc/self/smaps (AnonHugePages of each mapping that overlaps it, at most
 * the overlap); 0 = no mapping there in the text. */
int mp_smaps_huge(const char *text, uintptr_t start, uint64_t len, uint64_t *huge);
/* `stat`'s line: "memory: N MB, large pages: ..." (no newline). */
void mem_pages_stat(char *buf, size_t n, uint64_t ram_bytes);
/* Why large pages failed, and what to do, for people: `reason` is one of
 * MP_WHY_*; `detail` the system's words (an error number, THP's setting).
 * Fills mem_pages.why with the short form (stat, auto's note) and returns
 * the long one (static buffer): what was asked, why it needs an
 * administrator (or not), how to grant it, and how to start without. */
enum { MP_WHY_PRIVILEGE, MP_WHY_MEMORY, MP_WHY_UNSUPPORTED, MP_WHY_THP_NEVER, MP_WHY_OTHER };
const char *mem_pages_explain(int reason, uint64_t bytes, const char *detail);
/* After the allocation: mode auto and no large pages: the one-line note;
 * large pages in use: a line saying so (and, on Windows, that the memory
 * is locked). */
void mem_pages_report(void);

#endif /* VSLOP_CORE_MEM_PAGES_H */
