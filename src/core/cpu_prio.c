/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cpu_prio.c - see cpu_prio.h. */
#include "core/cpu_prio.h"
#include <string.h>

int g_cpu_prio = PRIO_DEFAULT;
int g_cpu_prio_given;
int g_cpu_limit;

static const char *const prio_names[PRIO_COUNT] = { "auto", "normal", "above", "highest", "mmcss", "high", "critical" };

int cpu_prio_parse(const char *v)
{
    if (!v) return -1;
    for (int i = 0; i < PRIO_COUNT; i++)
        if (!strcmp(v, prio_names[i])) return i;
    return -1;
}

const char *cpu_prio_name(int p)
{
    return p >= 0 && p < PRIO_COUNT ? prio_names[p] : "?";
}

int cpu_prio_auto(int guest_cpus, int host_lps)
{
    if (host_lps < 1) return PRIO_ABOVE;
    return guest_cpus <= host_lps - 2 ? PRIO_CRITICAL : PRIO_ABOVE;
}

int cpu_prio_resolve(int asked, int guest_cpus, int host_lps)
{
    if (asked == PRIO_AUTO || asked < 0 || asked >= PRIO_COUNT) return cpu_prio_auto(guest_cpus, host_lps);
    return asked;
}

int cpu_limit_parse(const char *v)
{
    if (!v || !*v || strlen(v) > 3) return -1;
    int n = 0;
    for (const char *c = v; *c; c++) {
        if (*c < '0' || *c > '9') return -1;
        n = n * 10 + (*c - '0');
    }
    return n >= 1 && n <= 100 ? n : -1;
}
