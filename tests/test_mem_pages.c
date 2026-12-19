/* SPDX-License-Identifier: GPL-3.0-or-later */
/* -mem-pages without a hypervisor (src/core/mem_pages.c): the option, the
 * decision after an attempt, the alignment of low and high RAM, the smaps
 * count, the stat line and the explanations. Run by tests/test_mem_pages.sh. */
#include <stdio.h>
#include <string.h>
#include "core/mem_pages.h"

static int fails;
#define EXPECT(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
#define MB (1ull << 20)

static uint64_t probe_val;
static int probe(uint64_t *h) { *h = probe_val; return 1; }

int main(void)
{
    char b[600];
    /* the option; small is the default (owner, 2026-12-19) */
    EXPECT(g_mem_pages == MP_SMALL);
    EXPECT(mem_pages_option("large") && g_mem_pages == MP_LARGE);
    EXPECT(mem_pages_option("auto") && g_mem_pages == MP_AUTO);
    EXPECT(!mem_pages_option("huge") && g_mem_pages == MP_AUTO);
    EXPECT(!mem_pages_option("") && !mem_pages_option("Large"));
    EXPECT(mem_pages_option("small") && g_mem_pages == MP_SMALL);
    EXPECT(!strcmp(mem_pages_name(MP_LARGE), "large") && !strcmp(mem_pages_name(7), "?"));

    /* the decision */
    EXPECT(mp_decide(MP_SMALL, 0) == MP_DO_SMALL && mp_decide(MP_SMALL, 1) == MP_DO_SMALL);
    EXPECT(mp_decide(MP_AUTO, 1) == MP_DO_LARGE && mp_decide(MP_AUTO, 0) == MP_DO_SMALL);
    EXPECT(mp_decide(MP_LARGE, 1) == MP_DO_LARGE && mp_decide(MP_LARGE, 0) == MP_DO_REFUSE);

    /* sizes */
    EXPECT(mp_align_up(0, 2 * MB) == 0);
    EXPECT(mp_align_up(1, 2 * MB) == 2 * MB);
    EXPECT(mp_align_up(513 * MB, 2 * MB) == 514 * MB);
    EXPECT(mp_align_up(512 * MB, 2 * MB) == 512 * MB);
    EXPECT(mp_align_up(3072 * MB + 1024 * MB + 4 * MB + 1, 2 * MB) == 4102 * MB);   /* -m 4096 + 4 MB firmware + 1 */

    /* alignment: -m 513 (no high RAM), -m 4096 (3 GB low, 1 GB high) */
    EXPECT(mp_ranges_aligned(0x40000000u, 513 * MB, 0, 2 * MB));
    EXPECT(mp_ranges_aligned(0x40000000u, 3072 * MB, 1024 * MB, 2 * MB));
    EXPECT(!mp_ranges_aligned(0x40001000u, 512 * MB, 0, 2 * MB));
    EXPECT(!mp_ranges_aligned(0x40000000u, 513 * MB, 1024 * MB, 2 * MB));   /* high part would be misplaced */
    EXPECT(!mp_ranges_aligned(0x40000000u, 512 * MB, 0, 3 * MB));
    EXPECT(!mp_ranges_aligned(0x40000000u, 512 * MB, 0, 0));

    /* smaps: two mappings overlap the RAM range, one outside */
    const char *sm =
        "7f0000000000-7f0000200000 rw-p 00000000 00:00 0\n"
        "Size:               2048 kB\n"
        "AnonHugePages:      2048 kB\n"
        "7f0000400000-7f0040400000 rw-p 00000000 00:00 0\n"
        "Size:            1048576 kB\n"
        "Rss:              900000 kB\n"
        "AnonHugePages:    819200 kB\n"
        "VmFlags: rd wr mr mw me ac sd hg\n"
        "7f0040400000-7f0080400000 rw-p 00000000 00:00 0\n"
        "AnonHugePages:      4096 kB\n";
    uint64_t h = 1;
    EXPECT(mp_smaps_huge(sm, 0x7f0000400000ull, 2048 * MB, &h) && h == 800 * MB + 4 * MB);
    EXPECT(mp_smaps_huge(sm, 0x7f0000400000ull, 1024 * MB, &h) && h == 800 * MB);
    EXPECT(!mp_smaps_huge(sm, 0x7f1000000000ull, 1024 * MB, &h) && h == 0);
    EXPECT(mp_smaps_huge(sm, 0x7f0000400000ull, 1 * MB, &h) && h == 1 * MB);   /* never more than the overlap */
    EXPECT(!mp_smaps_huge("", 0, 1, &h));

    /* stat */
    memset(&mem_pages, 0, sizeof mem_pages);
    mem_pages_stat(b, sizeof b, 2048 * MB);
    EXPECT(!strcmp(b, "memory: 2048 MB, large pages: no (-mem-pages small)"));
    mem_pages.large = 1; mem_pages.page = 2 * MB;
    mem_pages_stat(b, sizeof b, 2048 * MB);
    EXPECT(!strcmp(b, "memory: 2048 MB, large pages: yes (2 MB)"));
    mem_pages_probe = probe; probe_val = 1900 * MB;
    mem_pages_stat(b, sizeof b, 2048 * MB);
    EXPECT(!strcmp(b, "memory: 2048 MB, large pages: yes (2 MB, 1900 of 2048 MB in them now)"));
    mem_pages_stat(b, 10, 2048 * MB);   /* truncates, does not overrun */
    EXPECT(strlen(b) == 9);

    /* the explanations: what an administrator has to do, plainly */
    memset(&mem_pages, 0, sizeof mem_pages);
    const char *t = mem_pages_explain(MP_WHY_PRIVILEGE, 4096 * MB, NULL);
    EXPECT(strstr(t, "Lock pages in memory") && strstr(t, "SeLockMemoryPrivilege") && strstr(t, "secpol.msc"));
    EXPECT(strstr(t, "does not need to run as administrator") && strstr(t, "cannot be paged out") && strstr(t, "sign out"));
    EXPECT(strstr(mem_pages.why, "Lock pages in memory"));
    mem_pages_stat(b, sizeof b, 4096 * MB);
    EXPECT(strstr(b, "large pages: no (this account lacks"));
    t = mem_pages_explain(MP_WHY_MEMORY, 4096 * MB, "VirtualAlloc error 1450");
    EXPECT(strstr(t, "4096 MB") && strstr(t, "error 1450") && strstr(t, "fewer MB") && strstr(t, "restart"));
    t = mem_pages_explain(MP_WHY_THP_NEVER, 512 * MB, "always madvise [never]");
    EXPECT(strstr(t, "[never]") && strstr(t, "no privilege") && strstr(t, "sudo tee"));
    t = mem_pages_explain(MP_WHY_OTHER, 512 * MB, NULL);
    EXPECT(strstr(t, "no details"));

    if (fails) { printf("test_mem_pages: %d FAILED\n", fails); return 1; }
    printf("test_mem_pages: all checks passed\n");
    return 0;
}
