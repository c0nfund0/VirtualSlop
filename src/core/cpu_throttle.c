/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cpu_throttle.c - see cpu_throttle.h. */
#include "core/cpu_throttle.h"
#include "core/cpu_prio.h"
#include "dev/dev_cpuhp.h"

#define THR_SAVE_NS 10000000   /* of the limit's share, saved up at most */

int thr_milli(int pct, int lps)
{
    if (pct < 1 || pct >= 100) return 0;
    int m = pct * (lps < 1 ? 1 : lps) * 10;
    return m < THR_MILLI_MIN ? THR_MILLI_MIN : m;
}

int thr_step(ThrBudget *b, int milli, uint64_t dt_ns, uint64_t used_ns)
{
    const int64_t cap = (int64_t)THR_SAVE_NS * milli / 1000;
    if (dt_ns > 1000000000u) dt_ns = 1000000000u;   /* the host slept, or this thread waited: not a second's budget and more */
    b->bal += (int64_t)(dt_ns / 1000) * milli - (int64_t)used_ns;
    if (b->bal > cap) b->bal = cap;
    if (b->bal <= 0) b->held = 1;
    else if (b->bal >= cap / 2) b->held = 0;
    return b->held;
}

uint32_t thr_tick_ms(int milli, int ncpu)
{
    int t = milli / 50 / (ncpu < 1 ? 1 : ncpu);   /* 20 ms of the limit, spread over the CPUs that use it at once */
    return t < 1 ? 1 : t > 5 ? 5 : (uint32_t)t;
}

volatile atom_t cpu_throttle_hold;
static volatile atom_t thr_pct, thr_measuring;
static int thr_lps = 1;
static const CpuThrottleOps *thr_ops;
static void *thr_ev, *thr_cpu_ev[64];
static volatile atom_t thr_running;

static void thr_account(int on) { if (thr_ops->account) thr_ops->account(on); }

/* What the CPUs used since the last call with these times. */
static uint64_t thr_used(uint64_t last[64], uint64_t dt)
{
    uint64_t sum = 0;
    for (int i = 0; i < g_ncpu && i < 64; i++) {
        uint64_t v = thr_ops->used_ns(i), d = v > last[i] ? v - last[i] : 0;
        last[i] = v;
        if (d <= dt + 20000000) sum += d;   /* more than the time there was: a new thread's first look */
    }
    return sum;
}

static void thr_hold(int on)
{
    if (ATOM_XCHG(&cpu_throttle_hold, on) == on) return;
    if (on) thr_ops->kick(1);
    else for (int i = 0; i < 64; i++) if (thr_cpu_ev[i]) host_event_set(thr_cpu_ev[i]);
}

static void thr_thread(void *arg)
{
    (void)arg;
    static uint64_t last[64];
    ThrBudget b = { 0, 0 };
    int on = 0;
    uint64_t t0 = 0;
    while (!g_quit) {
        int milli = cpu_throttle_milli(), n = cpu_on_count();
        if (!milli || milli >= n * 1000) {
            thr_hold(0);
            if (on) { on = 0; if (!ATOM_LOAD(&thr_measuring)) thr_account(0); }
            host_event_wait(thr_ev, 1000);
            continue;
        }
        if (!on) {
            on = 1;
            thr_account(1);
            thr_ops->kick(1);        /* the platform counts from a CPU's next entry */
            t0 = host_ns();
            thr_used(last, 0);
            b = (ThrBudget){ 0, 0 };
        }
        thr_account(1);   /* cpu_throttle_measure() may have ended it */
        host_event_wait(thr_ev, thr_tick_ms(milli, n));
        uint64_t t = host_ns(), dt = t - t0;
        t0 = t;
        thr_hold(thr_step(&b, milli, dt, thr_used(last, dt)));
    }
    thr_hold(0);
}

static int thr_start(void)
{
    if (ATOM_LOAD(&thr_running)) return 1;
    if (!thr_ops) return 0;
    if (!thr_ev) thr_ev = host_event_new();
    for (int i = 0; i < 64; i++) if (!thr_cpu_ev[i]) thr_cpu_ev[i] = host_event_new();
    if (!thr_ev || !host_thread(thr_thread, NULL)) return 0;
    ATOM_XCHG(&thr_running, 1);
    return 1;
}

void cpu_throttle_init(int lps, const CpuThrottleOps *ops)
{
    thr_ops = ops;
    thr_lps = lps < 1 ? 1 : lps;
    if (!g_cpu_limit) return;
    if (!cpu_throttle_set(g_cpu_limit)) {
        fprintf(stderr, "vslop: -cpu-limit %d: cannot start its thread; running without a limit\n", g_cpu_limit);
        return;
    }
    int m = cpu_throttle_milli();
    if (m) fprintf(stderr, "vslop: CPU limit: %d%% of this computer's CPU time (%d.%d of its %d logical processors)%s\n", g_cpu_limit,
                   m / 1000, m % 1000 / 100, thr_lps, cpu_throttle_slows(cpu_on_count()) ? "" : ": more than this VM's CPUs can use");
}

int cpu_throttle_set(int pct)
{
    if (pct < 0 || pct > 100) return 0;
    if (pct && pct < 100 && !thr_start()) return 0;
    ATOM_XCHG(&thr_pct, pct);
    if (thr_ev) host_event_set(thr_ev);
    return 1;
}
int cpu_throttle_lps(void) { return thr_lps; }
int cpu_throttle_milli(void) { return thr_milli((int)ATOM_LOAD(&thr_pct), thr_lps); }
int cpu_throttle_pct(void) { return (int)ATOM_LOAD(&thr_pct); }
int cpu_throttle_slows(int ncpu) { int m = cpu_throttle_milli(); return m && m < ncpu * 1000; }

int cpu_throttle_measure(uint32_t ms)
{
    uint64_t last[64];
    if (!thr_ops) return 0;
    memset(last, 0, sizeof last);
    ATOM_XCHG(&thr_measuring, 1);
    thr_account(1);
    thr_ops->kick(1);
    host_sleep_ms(5);
    uint64_t t0 = host_ns();
    thr_used(last, 0);
    host_sleep_ms(ms);
    uint64_t dt = host_ns() - t0, used = thr_used(last, dt);
    ATOM_XCHG(&thr_measuring, 0);
    if (!cpu_throttle_slows(cpu_on_count())) thr_account(0);
    return dt ? (int)(used * 1000 / dt) : 0;
}

void cpu_throttle_wait(int cpu, uint32_t ms)
{
    if (cpu >= 0 && cpu < 64 && thr_cpu_ev[cpu]) host_event_wait(thr_cpu_ev[cpu], ms);
    else host_sleep_ms(1);
}
