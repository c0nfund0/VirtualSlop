/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_cpu.h - a running VM's CPUs for vslop-manager and live_cpu_win.h (0.7):
 * the control port's `cpu` answer (docs/CONTROL_API.md), "KEY VALUE"
 * lines. The answer is the VM's (a sandboxed process): numbers are taken
 * only within their range, the reason is cut and shown only.
 */
#ifndef VSLOP_MANAGER_CPU_H
#define VSLOP_MANAGER_CPU_H

#include <string.h>

typedef struct {
    int count, asked, max;    /* CPUs there now, asked for, possible */
    int change;               /* 1 = the count can change now; else why */
    int limit;                /* percent of the host; 0 = none */
    int refused;              /* the guest kept a CPU it was asked for */
    int host;                 /* the host's logical processors; 0 = not said */
    char why[240];
} MgdCpu;

/* s, a whole number 1..max with nothing around it; else 0 */
static inline int mgd_cpu_num(const char *s, int max)
{
    int n = 0, k = 0;
    for (; k < 4 && s[k] >= '0' && s[k] <= '9'; k++) n = n * 10 + (s[k] - '0');
    return k && k < 4 && !s[k] && n <= max ? n : 0;
}
/* 1 = an answer with all that is needed */
static inline int mgd_cpu_parse(const char *s, MgdCpu *c)
{
    int seen = 0;
    memset(c, 0, sizeof *c);
    while (*s) {
        const char *e = strchr(s, '\n');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        char l[300];
        size_t n = len < sizeof l ? len : sizeof l - 1;
        for (size_t i = 0; i < n; i++) l[i] = (unsigned char)s[i] < 0x20 || s[i] == 0x7F ? '?' : s[i];
        l[n] = 0;
        if (!strncmp(l, "count ", 6)) seen |= (c->count = mgd_cpu_num(l + 6, 64)) ? 1 : 0;
        else if (!strncmp(l, "asked ", 6)) seen |= (c->asked = mgd_cpu_num(l + 6, 64)) ? 2 : 0;
        else if (!strncmp(l, "max ", 4)) seen |= (c->max = mgd_cpu_num(l + 4, 64)) ? 4 : 0;
        else if (!strncmp(l, "host-cpus ", 10)) c->host = mgd_cpu_num(l + 10, 999);
        else if (!strncmp(l, "refused ", 8)) c->refused = mgd_cpu_num(l + 8, 999) != 0;
        else if (!strcmp(l, "change yes")) c->change = 1, seen |= 8;
        else if (!strncmp(l, "change no ", 10)) {
            size_t w = strlen(l + 10);
            if (w >= sizeof c->why) w = sizeof c->why - 1;
            memcpy(c->why, l + 10, w);
            c->why[w] = 0;
            c->change = 0;
            seen |= 8;
        } else if (!strcmp(l, "limit off")) c->limit = 0, seen |= 16;
        else if (!strncmp(l, "limit ", 6)) seen |= (c->limit = mgd_cpu_num(l + 6, 100)) ? 16 : 0;
        if (!e) break;
        s = e + 1;
    }
    return seen == 31;
}

#endif /* VSLOP_MANAGER_CPU_H */
