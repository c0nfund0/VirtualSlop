/* SPDX-License-Identifier: GPL-3.0-or-later */
/* log.c - see log.h. */
#include "core/log.h"
#include <stdarg.h>
#include <stdio.h>

int g_log_level = LOG_NOTE;
void (*g_log_sink)(const char *line);
void vlog(int level, const char *fmt, ...)
{
    if (level > g_log_level && level != LOG_DEBUG) return;   /* a trace's line: its trace decided */
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (g_log_sink) { g_log_sink(line); return; }   /* vslop.exe -console-log when stderr cannot reach the file */
    fprintf(stderr, "vslop: %s\n", line);   /* one call: lines from two threads do not mix */
}

int log_take(volatile atom_t *count, int n)
{
    static volatile atom_t guard;
    if (ATOM_LOAD(count) >= n) return 0;
    while (ATOM_XCHG(&guard, 1)) { }   /* messages are rare: a spin for the few that race */
    int ok = *count < n;
    if (ok) ATOM_XCHG(count, *count + 1);
    ATOM_XCHG(&guard, 0);
    return ok;
}
