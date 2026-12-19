/* SPDX-License-Identifier: GPL-2.0-or-later */
/* mem_pages.c - see mem_pages.h. */
#include "core/mem_pages.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/log.h"

int g_mem_pages = MP_SMALL;
MemPagesState mem_pages;
int (*mem_pages_probe)(uint64_t *huge);

static const char *const mp_names[] = { "auto", "large", "small" };

int mem_pages_option(const char *v)
{
    for (int i = 0; i < 3; i++)
        if (!strcmp(v, mp_names[i])) { g_mem_pages = i; return 1; }
    return 0;
}

const char *mem_pages_name(int mode) { return mode >= 0 && mode < 3 ? mp_names[mode] : "?"; }

uint64_t mp_align_up(uint64_t n, uint64_t a) { return (n + a - 1) & ~(a - 1); }

int mp_decide(int mode, int large_ok)
{
    if (mode == MP_SMALL) return MP_DO_SMALL;
    if (large_ok) return MP_DO_LARGE;
    return mode == MP_LARGE ? MP_DO_REFUSE : MP_DO_SMALL;
}

int mp_ranges_aligned(uintptr_t host, uint64_t low, uint64_t high, uint64_t page)
{
    if (!page || (page & (page - 1))) return 0;
    if (host & (page - 1)) return 0;                         /* low RAM: guest 0 */
    if (high && ((host + low) & (page - 1))) return 0;       /* high RAM: guest 4 GB */
    return 1;
}

/* smaps: a header line "start-end perms ..." per mapping, then "Key: N kB"
 * lines. */
int mp_smaps_huge(const char *text, uintptr_t start, uint64_t len, uint64_t *huge)
{
    uint64_t lo = 0, hi = 0, sum = 0;
    int in = 0, found = 0;
    *huge = 0;
    for (const char *l = text; l && *l; ) {
        const char *nl = strchr(l, '\n');
        char *e;
        unsigned long long a = strtoull(l, &e, 16);
        if (e != l && *e == '-') {
            unsigned long long b = strtoull(e + 1, &e, 16);
            lo = a > start ? a : start;
            hi = b < start + len ? b : start + len;
            in = b > a && lo < hi;
            found |= in;
        } else if (in && !strncmp(l, "AnonHugePages:", 14)) {
            uint64_t kb = strtoull(l + 14, NULL, 10) << 10;
            sum += kb < hi - lo ? kb : hi - lo;
        }
        l = nl ? nl + 1 : NULL;
    }
    *huge = sum;
    return found;
}

void mem_pages_stat(char *buf, size_t n, uint64_t ram_bytes)
{
    int k = snprintf(buf, n, "memory: %llu MB, large pages: ", (unsigned long long)(ram_bytes >> 20));
    if (k < 0 || (size_t)k >= n) return;
    buf += k; n -= (size_t)k;
    uint64_t huge = 0;
    if (!mem_pages.large) snprintf(buf, n, "no (%s)", mem_pages.why[0] ? mem_pages.why : "-mem-pages small");
    else if (mem_pages_probe && mem_pages_probe(&huge))
        snprintf(buf, n, "yes (%llu MB, %llu of %llu MB in them now)", (unsigned long long)(mem_pages.page >> 20),
                 (unsigned long long)(huge >> 20), (unsigned long long)(ram_bytes >> 20));
    else snprintf(buf, n, "yes (%llu MB)", (unsigned long long)(mem_pages.page >> 20));
}

const char *mem_pages_explain(int reason, uint64_t bytes, const char *detail)
{
    static char t[1400];
    const char *d = detail && *detail ? detail : "no details";
    unsigned long long mb = (unsigned long long)(bytes >> 20);
    switch (reason) {
    case MP_WHY_PRIVILEGE:
        snprintf(mem_pages.why, sizeof mem_pages.why, "this account lacks the Windows right \"Lock pages in memory\"");
        snprintf(t, sizeof t,
            "-mem-pages large: large pages for guest memory need the Windows right \"Lock pages in memory\"\n"
            "(SeLockMemoryPrivilege), and this account does not have it. Large-page memory is locked in RAM\n"
            "and cannot be paged out, so Windows keeps it for accounts an administrator allows.\n"
            "vslop itself does not need to run as administrator: an administrator grants the right once\n"
            "(secpol.msc > Local Policies > User Rights Assignment > Lock pages in memory > Add User or Group:\n"
            "your user), then sign out and in again. Without it, start without -mem-pages large\n"
            "(normal pages), or with -mem-pages auto (large pages when they can be had).");
        break;
    case MP_WHY_MEMORY:
        snprintf(mem_pages.why, sizeof mem_pages.why, "%llu MB of free memory in 2 MB pieces not found (%s)", mb, d);
        snprintf(t, sizeof t,
            "-mem-pages large: Windows could not find %llu MB of free physical memory in 2 MB pieces (%s).\n"
            "Large pages are whole 2 MB blocks of RAM, all taken when the VM starts, and once the computer\n"
            "has run for a while its free memory is broken up into small pieces. Close other programs, give\n"
            "the VM fewer MB (-m), or restart Windows and start the VM early; or start without\n"
            "-mem-pages large.", mb, d);
        break;
    case MP_WHY_UNSUPPORTED:
        snprintf(mem_pages.why, sizeof mem_pages.why, "not supported here (%s)", d);
        snprintf(t, sizeof t,
            "-mem-pages large: this system offers no large pages for programs (%s). Start without\n"
            "-mem-pages large.", d);
        break;
    case MP_WHY_THP_NEVER:
        snprintf(mem_pages.why, sizeof mem_pages.why, "transparent huge pages are off on this host (%s)", d);
        snprintf(t, sizeof t,
            "-mem-pages large: transparent huge pages are switched off on this host\n"
            "(/sys/kernel/mm/transparent_hugepage/enabled: %s). vslop needs no privilege to use them, but\n"
            "switching them on is root's choice: echo madvise | sudo tee /sys/kernel/mm/transparent_hugepage/enabled\n"
            "(until the next boot; transparent_hugepage=madvise on the kernel command line keeps it).\n"
            "Or start without -mem-pages large.", d);
        break;
    default:
        snprintf(mem_pages.why, sizeof mem_pages.why, "%s", d);
        snprintf(t, sizeof t, "-mem-pages large: large pages could not be used (%s). Start without -mem-pages large.", d);
        break;
    }
    return t;
}

void mem_pages_report(void)
{
    if (mem_pages.large) {
#ifdef _WIN32
        vlog(LOG_NOTE, "guest RAM in large pages (%llu MB): %llu MB locked in memory, never paged out",
             (unsigned long long)(mem_pages.page >> 20), (unsigned long long)(mem_pages.bytes >> 20));
#else
        vlog(LOG_NOTE, "guest RAM: transparent huge pages (%llu MB) asked for", (unsigned long long)(mem_pages.page >> 20));
#endif
    } else if (g_mem_pages != MP_SMALL)
        vlog(LOG_NOTE, "-mem-pages %s: normal pages, because %s", mem_pages_name(g_mem_pages), mem_pages.why);
}
