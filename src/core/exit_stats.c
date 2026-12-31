/* SPDX-License-Identifier: GPL-3.0-or-later */
/* exit_stats.c - see exit_stats.h. */
#include "core/exit_stats.h"
#include "core/base.h"
#include "core/boot_trace.h"
#include <stdio.h>
#include <string.h>

static const char *const xs_names[XS_N] = {
    "io fast", "io quick", "io emulator", "io bios", "mmio fast", "mmio emulator", "doorbell",
    "cpuid", "msr", "halt", "irq window", "eoi", "cancel", "other",
    "cpu0 loop", "  control point", "  machine_poll", "  inject", "lock wait",
};
typedef char xs_names_complete[sizeof xs_names / sizeof xs_names[0] == XS_N ? 1 : -1];

/* device lock (exit_stats.h) */
static struct { uint64_t n, ns, hv, out, run, out_n, mx; } xs[XS_N];   /* mx: the longest one (non-exit kinds) */
enum { XS_POLLS = 48 };
static struct { const char *name; uint64_t n, ns; } xs_poll[XS_POLLS];
static uint64_t xs_since, xs_hv_cur;
static int xs_dbg, xs_seen;

int xs_on(void) { return debug_on("exits", &xs_seen, &xs_dbg); }
uint64_t xs_start(void) { return xs_on() ? host_ns() : 0; }
static uint64_t xs_since_t(uint64_t now, uint64_t t0) { return now >= t0 ? now - t0 : 0; }

void xs_add(int kind, uint64_t t0)
{
    if (!t0 || kind < 0 || kind >= XS_N) return;
    uint64_t d = xs_since_t(host_ns(), t0);
    xs[kind].n++;
    xs[kind].ns += d;
    if (d > xs[kind].mx) xs[kind].mx = d;
}

void xs_cpu_init(XsCpu *c)
{
    memset(c, 0, sizeof *c);
    c->last = c->pend_kind = -1;
}
void xs_run_enter(XsCpu *c)
{
    if (!xs_on()) return;
    uint64_t now = host_ns();
    if (c->last == XS_IO_QUICK) c->quick.out += xs_since_t(now, c->ret);
    else if (c->last >= 0 && c->ret) { c->pend_kind = c->last; c->pend_out += xs_since_t(now, c->ret); }
    c->last = -1;
    c->enter = now;
}
void xs_run_exit(XsCpu *c)
{
    if (BT_ON()) bt_exit();   /* VSLOP_DEBUG=boot counts them too */
    if (!xs_on()) return;
    c->ret = host_ns();
    c->run_ns = c->enter ? xs_since_t(c->ret, c->enter) : 0;
}
uint64_t xs_handler_begin(void)
{
    if (!xs_on()) return 0;
    xs_hv_cur = 0;
    return host_ns();
}
void xs_hv_add(uint64_t t0)
{
    if (t0) xs_hv_cur += xs_since_t(host_ns(), t0);
}
void xs_quick_done(XsCpu *c, uint64_t h0, uint64_t hv_ns)
{
    if (!h0) return;
    c->quick.n++;
    c->quick.h += xs_since_t(host_ns(), h0);
    c->quick.hv += hv_ns;
    c->quick.run += c->run_ns;
    c->last = XS_IO_QUICK;
}
void xs_exit_done(XsCpu *c, int kind, uint64_t h0)
{
    if (!h0 || kind < 0 || kind >= XS_EXIT_KINDS) return;
    xs[kind].n++;
    xs[kind].ns += xs_since_t(host_ns(), h0);
    xs[kind].hv += xs_hv_cur;
    xs[kind].run += c->run_ns;
    xs_hv_cur = 0;
    if (c->pend_kind >= 0) { xs[c->pend_kind].out += c->pend_out; xs[c->pend_kind].out_n++; }
    c->pend_kind = -1; c->pend_out = 0;
    if (c->quick.n) {   /* what this CPU answered without the lock meanwhile */
        xs[XS_IO_QUICK].n += c->quick.n; xs[XS_IO_QUICK].ns += c->quick.h; xs[XS_IO_QUICK].hv += c->quick.hv;
        xs[XS_IO_QUICK].run += c->quick.run; xs[XS_IO_QUICK].out += c->quick.out;
        xs[XS_IO_QUICK].out_n += c->quick.n;
        memset(&c->quick, 0, sizeof c->quick);
    }
    c->last = kind;
}
void xs_poll_add(int dev, const char *name, uint64_t t0)
{
    if (!t0 || dev < 0 || dev >= XS_POLLS) return;
    xs_poll[dev].name = name;
    xs_poll[dev].n++;
    xs_poll[dev].ns += xs_since_t(host_ns(), t0);
}

static double xs_us(uint64_t ns, uint64_t n) { return n ? (double)ns / (double)n / 1000.0 : 0.0; }

static void xs_print(uint64_t now)
{
    double s = xs_since && now > xs_since ? (double)(now - xs_since) / 1e9 : 0.0;
    int any = 0;
    for (int k = 0; k < XS_N; k++) any |= xs[k].n != 0;
    if (any) {
        fprintf(stderr, "exits in %.1f s (average microseconds: handler, of it WHP register calls; exit->entry; in run):\n", s);
        for (int k = 0; k < XS_N; k++) {
            if (!xs[k].n) continue;
            if (k < XS_EXIT_KINDS)
                fprintf(stderr, "  %-14s %9llu %8.0f/s  handler %7.2f (regs %5.2f)  exit->entry %7.2f  in run %8.2f\n",
                        xs_names[k], (unsigned long long)xs[k].n, s > 0 ? (double)xs[k].n / s : 0.0,
                        xs_us(xs[k].ns, xs[k].n), xs_us(xs[k].hv, xs[k].n), xs_us(xs[k].out, xs[k].out_n),
                        xs_us(xs[k].run, xs[k].n));
            else
                fprintf(stderr, "  %-14s %9llu %8.0f/s  %7.2f  max %9.1f\n", xs_names[k], (unsigned long long)xs[k].n,
                        s > 0 ? (double)xs[k].n / s : 0.0, xs_us(xs[k].ns, xs[k].n), (double)xs[k].mx / 1000.0);
        }
        char line[1024];
        size_t at = 0;
        for (int d = 0; d < XS_POLLS; d++) {   /* the polls that take time (each timed: about 0.02 us of it is the clock) */
            if (!xs_poll[d].n || !xs_poll[d].name || xs_us(xs_poll[d].ns, xs_poll[d].n) < 0.03 || at >= sizeof line) continue;
            int w = snprintf(line + at, sizeof line - at, " %s %.2f", xs_poll[d].name, xs_us(xs_poll[d].ns, xs_poll[d].n));
            if (w < 0) break;
            at += (size_t)w;
        }
        if (at) fprintf(stderr, "  polls (us each):%s\n", line);
    }
    memset(xs, 0, sizeof xs);
    memset(xs_poll, 0, sizeof xs_poll);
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
