/* SPDX-License-Identifier: GPL-3.0-or-later */
/* exit_stats.c - see exit_stats.h. */
#include "core/exit_stats.h"
#include "core/base.h"
#include <stdio.h>
#include <string.h>

static const char *const xs_names[XS_N] = {
    "io fast", "io emulator", "io bios", "mmio fast", "mmio emulator", "doorbell",
    "cpuid", "msr", "halt", "irq window", "eoi", "cancel", "other", "cpu0 loop", "lock wait",
};
/* device lock (exit_stats.h) */
static struct { uint64_t n, ns; } xs[XS_N];
static uint64_t xs_since;
static int xs_dbg, xs_seen;

int xs_on(void) { return debug_on("exits", &xs_seen, &xs_dbg); }
uint64_t xs_start(void) { return xs_on() ? host_ns() : 0; }

void xs_add(int kind, uint64_t t0)
{
    if (!t0 || kind < 0 || kind >= XS_N) return;
    uint64_t now = host_ns();
    xs[kind].n++;
    xs[kind].ns += now >= t0 ? now - t0 : 0;
}

static void xs_print(uint64_t now)
{
    double s = xs_since && now > xs_since ? (double)(now - xs_since) / 1e9 : 0.0;
    char line[1024];
    size_t at = 0;
    for (int k = 0; k < XS_N; k++) {
        if (!xs[k].n || at >= sizeof line) continue;
        int w = snprintf(line + at, sizeof line - at, "%s%s %llu (%.0f/s) %.2f us", at ? " | " : "", xs_names[k],
                         (unsigned long long)xs[k].n, s > 0 ? (double)xs[k].n / s : 0.0,
                         (double)xs[k].ns / (double)xs[k].n / 1000.0);
        if (w < 0) break;
        at += (size_t)w;
    }
    if (at) fprintf(stderr, "exits in %.1f s: %s\n", s, line);
    memset(xs, 0, sizeof xs);
    xs_since = now;
}

void xs_tick(void)
{
    if (!xs_on()) return;
    uint64_t now = host_ns();
    if (!xs_since) { xs_since = now; return; }
    if (now - xs_since >= 5000000000ULL) xs_print(now);
}

void xs_report(void)
{
    if (xs_on() && xs_since) xs_print(host_ns());
}
