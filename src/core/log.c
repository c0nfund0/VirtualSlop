/* SPDX-License-Identifier: GPL-3.0-or-later */
/* log.c - see log.h. */
#include "core/log.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

int g_log_level = LOG_NOTE;
void vlog(int level, const char *fmt, ...)
{
    if (level > g_log_level && level != LOG_DEBUG) return;   /* a trace's line: its trace decided */
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "vslop: %s\n", line);   /* one call: lines from two threads do not mix */
    log_ring_add(line);
}

/* The last LOG_RING lines of the GPU-PV path (gpup, vpci, vmbus), for the
 * control port's "gpup log". */
#define LOG_RING 512
#define LOG_RING_W 320
static char ring[LOG_RING][LOG_RING_W];
static unsigned ring_n;   /* lines stored since start */
static volatile atom_t ring_guard;
void log_ring_add(const char *line)
{
    if (strncmp(line, "gpup", 4) && strncmp(line, "vpci", 4) && strncmp(line, "vmbus", 5) && strncmp(line, "note: VSLOP_GPUP", 16)) return;
    while (ATOM_XCHG(&ring_guard, 1)) { }
    snprintf(ring[ring_n % LOG_RING], LOG_RING_W, "%s", line);
    ring_n++;
    ATOM_XCHG(&ring_guard, 0);
}
size_t log_ring_get(unsigned n, char *out, size_t outn)
{
    size_t at = 0;
    if (!outn) return 0;
    out[0] = 0;
    while (ATOM_XCHG(&ring_guard, 1)) { }
    unsigned have = ring_n < LOG_RING ? ring_n : LOG_RING;
    if (n > have) n = have;
    /* the newest lines that fit: an older one is left out, never a newer */
    size_t need = 0;
    unsigned fit = 0;
    while (fit < n) {
        size_t l = strlen(ring[(ring_n - 1 - fit) % LOG_RING]) + 1;
        if (need + l + 1 > outn) break;
        need += l; fit++;
    }
    n = fit;
    for (unsigned i = ring_n - n; i != ring_n && at + 2 < outn; i++) {
        int k = snprintf(out + at, outn - at, "%s\n", ring[i % LOG_RING]);
        if (k < 0) break;
        at += (size_t)k < outn - at ? (size_t)k : outn - at - 1;
    }
    ATOM_XCHG(&ring_guard, 0);
    return at;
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
