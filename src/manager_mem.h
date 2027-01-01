/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_mem.h - a VM's memory in vslop-manager: the most it can be given
 * while it runs (vm.cfg's mem-max), and the running VM's answer to `memory`
 * (docs/CONTROL_API.md), "memory start=N now=N asked=N max=N step=N
 * driver=running|none[ fixed: WHY]". The answer is the VM's (a sandboxed
 * process): every field is checked, its text is only shown. No Windows
 * here: tests/test_manager.c.
 */
#ifndef VSLOP_MANAGER_MEM_H
#define VSLOP_MANAGER_MEM_H
#include <stdio.h>
#include <string.h>
#include "manager_core.h"

#define MGR_MEM_MAX  (1ul << 24)   /* MB: as vslop's -mem-max */
#define MGR_MEM_STEP 128u          /* MB: the least a maximum must be above -m */

typedef struct {
    unsigned long start, now, asked, max, step;   /* MB */
    int driver;
    char why[240];   /* the size cannot be changed now: why; "" = it can */
} MgrMem;

static inline const char *mgr_mem_num(const char *s, const char *key, unsigned long *v)   /* "KEY=N ": what follows, NULL */
{
    size_t k = strlen(key);
    if (strncmp(s, key, k)) return NULL;
    s += k;
    int nd = 0;
    for (*v = 0; *s >= '0' && *s <= '9' && nd < 9; nd++) *v = *v * 10 + (unsigned long)(*s++ - '0');
    return nd && *s == ' ' ? s + 1 : NULL;
}
static inline int mgr_mem_parse(const char *s, MgrMem *m)
{
    memset(m, 0, sizeof *m);
    if (!(s = mgr_mem_num(s, "memory start=", &m->start)) || !(s = mgr_mem_num(s, "now=", &m->now)) || !(s = mgr_mem_num(s, "asked=", &m->asked)) ||
        !(s = mgr_mem_num(s, "max=", &m->max)) || !(s = mgr_mem_num(s, "step=", &m->step))) return 0;
    if (!strncmp(s, "driver=running", 14)) { m->driver = 1; s += 14; }
    else if (!strncmp(s, "driver=none", 11)) s += 11;
    else return 0;
    if (!m->start || m->now < m->start || m->asked < m->start || m->max < m->now || m->max < m->asked) return 0;
    if (!strncmp(s, " fixed: ", 8)) {
        size_t n = 0;
        for (s += 8; *s && *s != '\n' && n < sizeof m->why - 1; s++) m->why[n++] = (unsigned char)*s < 0x20 || *s == 0x7F ? '?' : *s;
        if (!n) return 0;
    }
    return 1;
}

/* Settings > System > the maximum: TEXT into vm.cfg's mem-max ("" = none);
 * mem-now, which vslop keeps there, is brought between vm->ram_mb and it.
 * 1 = done, 0 = why says what is wrong. */
static inline int mgr_mem_max_set(MgrVm *vm, const char *text, char *why, size_t n)
{
    unsigned long v = 0, now = 0;
    int nd = 0;
    char num[16];
    why[0] = 0;
    if (!text[0]) return mgr_other_set(vm, "mem-max", NULL) && mgr_other_set(vm, "mem-now", NULL);
    for (; nd < 9 && text[nd] >= '0' && text[nd] <= '9'; nd++) v = v * 10 + (unsigned long)(text[nd] - '0');
    if (!nd || text[nd] || v > MGR_MEM_MAX || v < (unsigned long)vm->ram_mb + MGR_MEM_STEP) {
        snprintf(why, n, "Maximum memory: at least %u MB more than the memory it starts with (%lu MB), or empty for a fixed size.", MGR_MEM_STEP,
                 (unsigned long)vm->ram_mb + MGR_MEM_STEP);
        return 0;
    }
    snprintf(num, sizeof num, "%lu", v);
    const char *o = mgr_other_get(vm, "mem-now");
    if (o) {
        for (nd = 0; nd < 9 && o[nd] >= '0' && o[nd] <= '9'; nd++) now = now * 10 + (unsigned long)(o[nd] - '0');
        if (now <= vm->ram_mb) mgr_other_set(vm, "mem-now", NULL);
        else if (now > v) mgr_other_set(vm, "mem-now", num);
    }
    if (!mgr_other_set(vm, "mem-max", num)) { snprintf(why, n, "Too many other options in vm.cfg."); return 0; }
    return 1;
}

#endif /* VSLOP_MANAGER_MEM_H */
