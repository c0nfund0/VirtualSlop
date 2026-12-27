/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmtests.c - vslbench64's virtualization-mechanism tests: what each kind
 * of VM exit, interrupt and exception costs. Each reports nanoseconds per
 * operation (lower is better). On bare metal most are tens of nanoseconds;
 * under a hypervisor the ones that leave the guest (port I/O, MMIO to an
 * emulated device, RDMSR of an intercepted MSR, HLT) cost microseconds, and
 * how many depends on where the VM program answers them (in the hypervisor,
 * the host kernel or a user-mode process such as vslop).
 *
 *   rdmsr_apicbase  RDMSR of IA32_APIC_BASE (intercepted by every VMM)
 *   pio_in          IN from port 0x230 (nothing there: the VMM's default path)
 *   pio_out80       OUT to port 0x80 (the POST-code port)
 *   pmtimer_read    IN from the ACPI PM timer (a real emulated device)
 *   mmio_ioapic     a read of the I/O APIC's data window
 *   mmio_hole_rd/wr a read/write at 0xFEF00000 (no device in any machine
 *                   we know of: the VMM's unassigned-MMIO path)
 *   hpet_read       a read of the HPET's main counter
 *   hlt_wake        APIC timer armed to fire at once, then HLT: one full
 *                   sleep/wake round trip
 *   irq_timer       how late the APIC timer interrupt arrives after its
 *                   programmed time (TSC-deadline when the CPU has it,
 *                   else one-shot measured from after the count write)
 *   self_ipi        an IPI to this CPU, until its handler ran
 *   ipi_rt_spin/hlt an IPI to another CPU and its IPI back, with that CPU
 *                   spinning / halted
 *   pf              a page fault on an unmapped address whose handler
 *                   skips the instruction (guest-only: no VMM involved
 *                   with nested paging)
 *   int3            a breakpoint exception and IRET
 *   cr3_write       reloading CR3 (TLB flush)
 *   invlpg          INVLPG of one page
 */
#include "kernel.h"

int ap_first(void);
void delay_us(uint64_t us);

static double per_op(b_fn f, void *c)
{
    double r = b_rate(f, c, b_seconds);
    return r > 0 ? 1e9 / r : B_NAV;
}

static double na(const char *why)
{
    int i = 0;
    for (; i < (int)sizeof b_note - 1 && why[i]; i++) b_note[i] = why[i];
    b_note[i] = 0;
    return B_NAV;
}

/* ---- loops ---- */
static uint64_t f_rdmsr(void *c, uint64_t n) { (void)c; k_rdmsr_loop(0x1B, n); return 0; }
static uint64_t f_in(void *c, uint64_t n)
{
    uint16_t p = (uint16_t)(uintptr_t)c;
    for (uint64_t i = 0; i < n; i++) (void)inb(p);
    return 0;
}
static uint64_t f_inl(void *c, uint64_t n)
{
    uint16_t p = (uint16_t)(uintptr_t)c;
    for (uint64_t i = 0; i < n; i++) (void)inl(p);
    return 0;
}
static uint64_t f_out80(void *c, uint64_t n) { (void)c; for (uint64_t i = 0; i < n; i++) outb(0x80, 0); return 0; }
static uint64_t f_mrd(void *c, uint64_t n)
{
    volatile uint32_t *p = c;
    for (uint64_t i = 0; i < n; i++) (void)*p;
    return 0;
}
static uint64_t f_mwr(void *c, uint64_t n)
{
    volatile uint32_t *p = c;
    for (uint64_t i = 0; i < n; i++) *p = 0;
    return 0;
}
static uint64_t f_mrd64(void *c, uint64_t n)
{
    volatile uint64_t *p = c;
    for (uint64_t i = 0; i < n; i++) (void)*p;
    return 0;
}
static uint64_t f_pf(void *c, uint64_t n) { (void)c; k_pf_loop((void *)0x8000000000ULL, n); return 0; }
static uint64_t f_int3(void *c, uint64_t n) { (void)c; k_int3_loop(n); return 0; }
static uint64_t f_cr3(void *c, uint64_t n)
{
    (void)c;
    for (uint64_t i = 0; i < n; i++) __asm__ volatile("mov %%cr3, %%rax; mov %%rax, %%cr3" ::: "rax", "memory");
    return 0;
}
static uint64_t f_invlpg(void *c, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) __asm__ volatile("invlpg (%0)" : : "r"(c) : "memory");
    return 0;
}

static void timer_oneshot(void)
{
    timer_mode = TM_TEST;
    apic_wr(0x3E0, 0xB);                     /* divide by 1 */
    apic_wr(0x320, V_TIMER);                 /* one-shot, unmasked */
}

static uint64_t f_hlt(void *c, uint64_t n)
{
    (void)c;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t c0 = timer_count;
        apic_wr(0x380, 1);
        for (;;) {
            cli();
            if (timer_count != c0) break;
            __asm__ volatile("sti; hlt" ::: "memory");
        }
        sti();
    }
    return 0;
}

static uint64_t f_self(void *c, uint64_t n)
{
    (void)c;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t c0 = self_count;
        apic_self_ipi(V_SELF);
        while (self_count == c0) cpu_relax();
    }
    return 0;
}

static uint64_t f_ping(void *c, uint64_t n)
{
    uint32_t ap = (uint32_t)(uintptr_t)c;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t c0 = pong_count;
        apic_icr(ap, V_PING);
        while (pong_count == c0) cpu_relax();
    }
    return 0;
}

/* ---- tests ---- */
static double t_rdmsr(const btest *t) { (void)t; return per_op(f_rdmsr, 0); }
static double t_pio_in(const btest *t) { (void)t; return per_op(f_in, (void *)(uintptr_t)0x230); }
static double t_out80(const btest *t) { (void)t; return per_op(f_out80, 0); }
static double t_pm(const btest *t)
{
    (void)t;
    if (!pm_port) return na("no ACPI PM timer");
    return per_op(f_inl, (void *)(uintptr_t)pm_port);
}
static double t_ioapic(const btest *t)
{
    (void)t;
    if (!ioapic_base) return na("no I/O APIC");
    volatile uint32_t *io = (volatile uint32_t *)(uintptr_t)ioapic_base;
    io[0] = 1;                               /* select the version register */
    return per_op(f_mrd, (void *)(io + 4));
}
#define HOLE ((void *)(uintptr_t)0xFEF00000ULL)
static double t_hole_rd(const btest *t) { (void)t; return per_op(f_mrd, HOLE); }
static double t_hole_wr(const btest *t) { (void)t; return per_op(f_mwr, HOLE); }
static double t_hpet(const btest *t)
{
    (void)t;
    if (!hpet) return na("no HPET");
    return per_op(f_mrd64, (void *)(hpet + 0xF0 / 8));
}
static double t_hlt(const btest *t)
{
    (void)t;
    timer_oneshot();
    double v = per_op(f_hlt, 0);
    apic_wr(0x380, 0);
    timer_mode = TM_OFF;
    return v;
}

static double t_irq(const btest *t)
{
    (void)t;
    timer_oneshot();
    double sum = 0;
    uint64_t n = 0, end = bp_ns() + (uint64_t)(b_seconds * 1e9);
    double ticks_per_apic = tsc_hz / apic_hz;
    uint32_t cnt = (uint32_t)(apic_hz * 20e-6);
    if (cnt < 1) cnt = 1;
    if (tsc_deadline) apic_wr(0x320, (2u << 17) | V_TIMER);
    while (bp_ns() < end) {
        uint64_t c0 = timer_count, due;
        if (tsc_deadline) {
            due = rdtsc() + (uint64_t)(tsc_hz * 20e-6);
            wrmsr(0x6E0, due);
        } else {
            apic_wr(0x380, cnt);
            due = rdtsc() + (uint64_t)((double)cnt * ticks_per_apic);
        }
        uint64_t lim = rdtsc() + (uint64_t)tsc_hz;
        while (timer_count == c0 && rdtsc() < lim) cpu_relax();
        if (timer_count == c0) { timer_mode = TM_OFF; return na("timer did not fire"); }
        sum += (double)(int64_t)(timer_fire_tsc - due);
        n++;
    }
    if (tsc_deadline) wrmsr(0x6E0, 0);
    apic_wr(0x380, 0);
    timer_mode = TM_OFF;
    return n ? sum / (double)n * 1e9 / tsc_hz : B_NAV;
}

static double t_self(const btest *t) { (void)t; return per_op(f_self, 0); }

static double ipi_rt(int hlt)
{
    int ap = ap_first();
    if (ap < 0) return na("one CPU");
    ping_reply_to = (int)apic_id();
    ap_idle_hlt = hlt;
    apic_icr((uint32_t)ap, V_WAKE);
    delay_us(1000);
    double v = per_op(f_ping, (void *)(uintptr_t)(uint32_t)ap);
    ap_idle_hlt = 1;                         /* back to the default */
    ap_wake_all();
    return v;
}
static double t_ipi_spin(const btest *t) { (void)t; return ipi_rt(0); }
static double t_ipi_hlt(const btest *t) { (void)t; return ipi_rt(1); }
static double t_pf(const btest *t) { (void)t; return per_op(f_pf, 0); }
static double t_int3(const btest *t) { (void)t; return per_op(f_int3, 0); }
static double t_cr3(const btest *t) { (void)t; return per_op(f_cr3, 0); }
static double t_invlpg(const btest *t)
{
    (void)t;
    return per_op(f_invlpg, pages4k_va ? (void *)pages4k_va : (void *)0x400000);
}

static double t_host_only(const btest *t) { (void)t; return na("host only"); }

/* Lost time: what made the owner's desktop VM feel sluggish (2026-12-26).
 * Each CPU reads the TSC in a loop with interrupts off; a step over 20 us
 * is time the CPU did not run the guest - the host had it (an exit, a
 * vCPU thread waiting for a core, a lock held elsewhere). The guest's own
 * interrupts are off, so all of it is the host's. */
/* Stalls are also counted by length for the monitor (B64_MONITOR): over
 * 20 us, 100 us, 1 ms and 5 ms. */
#define LOST_BUCKETS 4
static const double lost_edge[LOST_BUCKETS] = { 20e-6, 100e-6, 1e-3, 5e-3 };
static struct { uint64_t lost, worst, ticks, n[LOST_BUCKETS]; } lost_r[B64_MAXCPU];
static uint64_t lost_worst;                 /* ticks: the last all-CPU run's longest */
static void lost_job(int idx, void *arg)
{
    (void)arg;
    uint64_t dur = (uint64_t)(tsc_hz * b_seconds), thr = (uint64_t)(tsc_hz * 20e-6), edge[LOST_BUCKETS];
    for (int i = 0; i < LOST_BUCKETS; i++) edge[i] = (uint64_t)(tsc_hz * lost_edge[i]);
    uint64_t n[LOST_BUCKETS] = { 0 };
    cli();
    uint64_t t0 = rdtsc(), last = t0, lost = 0, worst = 0;
    while (last - t0 < dur) {
        uint64_t t = rdtsc(), d = t - last;
        if (d > thr) {
            lost += d;
            if (d > worst) worst = d;
            for (int i = 0; i < LOST_BUCKETS && d > edge[i]; i++) n[i]++;
        }
        last = t;
    }
    sti();
    lost_r[idx].lost = lost; lost_r[idx].worst = worst; lost_r[idx].ticks = last - t0;
    for (int i = 0; i < LOST_BUCKETS; i++) lost_r[idx].n[i] = n[i];
}
static double lost_pct(int n)
{
    kmemset(lost_r, 0, sizeof lost_r);
    if (bp_parallel(n, lost_job, 0)) return na("a CPU did not finish");
    double sum = 0;
    lost_worst = 0;
    for (int i = 0; i < n; i++) {
        if (lost_r[i].ticks) sum += 100.0 * (double)lost_r[i].lost / (double)lost_r[i].ticks;
        if (lost_r[i].worst > lost_worst) lost_worst = lost_r[i].worst;
    }
    return sum / n;
}
/* lost_1cpu and lost_allcpu: three runs, the median (one host hiccup in a
 * run does not decide the row); stall_max_allcpu: the longest stall of
 * the three all-CPU runs (bench/README.md). */
#define LOST_RUNS 3
static uint64_t lost_worst3;                /* ticks: the longest of the last three all-CPU runs */
static double lost_median3(int n, uint64_t *worst)
{
    double v[LOST_RUNS];
    *worst = 0;
    for (int r = 0; r < LOST_RUNS; r++) {
        v[r] = lost_pct(n);
        if (v[r] < 0) return v[r];          /* not available: say why once */
        if (lost_worst > *worst) *worst = lost_worst;
    }
    for (int i = 1; i < LOST_RUNS; i++)     /* three values: sort, take the middle */
        for (int j = i; j > 0 && v[j - 1] > v[j]; j--) { double x = v[j]; v[j] = v[j - 1]; v[j - 1] = x; }
    return v[LOST_RUNS / 2];
}
static double t_lost1(const btest *t)
{
    (void)t;
    uint64_t w;
    return lost_median3(1, &w);
}
static double t_lostall(const btest *t)
{
    (void)t;
    if (bp_ncpu() < 2) return na("one CPU");
    return lost_median3(bp_ncpu(), &lost_worst3);
}
static double t_stall(const btest *t)
{
    (void)t;
    return lost_worst3 ? (double)lost_worst3 * 1e6 / tsc_hz : na("no all-CPU run");
}

/* B64_MONITOR: the lost-time test over and over, one line a second on
 * the screen and COM1, until the VM is switched off: to watch what the
 * host's other work (another VM, a browser, a download) does to a guest.
 * Each line: seconds since start, lost time on every CPU at once (and per
 * CPU), the longest stall, how many stalls were longer than 100 us, 1 ms
 * and 5 ms, and the longest stall since start. */
void run_lost_monitor(void)
{
    int n = bp_ncpu();
    uint64_t t_start = rdtsc(), worst_all = 0;
    b_seconds = 1.0;
    kprintf("Lost-time monitor: %d CPUs spin with interrupts off, one line a second. Switch the VM off to stop.\n", n);
    kprintf("  time   lost   per CPU                      stall   >100us >1ms >5ms  worst so far\n");
    for (;;) {
        double pct = lost_pct(n);
        uint64_t c[LOST_BUCKETS] = { 0 };
        for (int i = 0; i < n; i++)
            for (int k = 0; k < LOST_BUCKETS; k++) c[k] += lost_r[i].n[k];
        if (lost_worst > worst_all) worst_all = lost_worst;
        char per[64] = "", *p = per;
        for (int i = 0; i < n && i < 8; i++) {
            double v = lost_r[i].ticks ? 100.0 * (double)lost_r[i].lost / (double)lost_r[i].ticks : 0;
            p += b_snprintf(p, (size_t)(per + sizeof per - p), "%5.2f ", v);
        }
        double secs = (double)(rdtsc() - t_start) / tsc_hz;
        kprintf("%6.0fs %5.2f%%  %-28s %7.0fus %6llu %4llu %4llu  %7.0fus\n", secs, pct, per,
                (double)lost_worst * 1e6 / tsc_hz, (unsigned long long)c[1], (unsigned long long)c[2],
                (unsigned long long)c[3], (double)worst_all * 1e6 / tsc_hz);
    }
}

void run_vm_tests(void)
{
    static const btest list[] = {
        { "pf_os",          "ns", t_host_only, 0, 0 },
        { "rdmsr_apicbase", "ns", t_rdmsr, 0, 0 },
        { "pio_in",         "ns", t_pio_in, 0, 0 },
        { "pio_out80",      "ns", t_out80, 0, 0 },
        { "pmtimer_read",   "ns", t_pm, 0, 0 },
        { "mmio_ioapic",    "ns", t_ioapic, 0, 0 },
        { "mmio_hole_rd",   "ns", t_hole_rd, 0, 0 },
        { "mmio_hole_wr",   "ns", t_hole_wr, 0, 0 },
        { "hpet_read",      "ns", t_hpet, 0, 0 },
        { "hlt_wake",       "ns", t_hlt, 0, 0 },
        { "irq_timer",      "ns", t_irq, 0, 0 },
        { "self_ipi",       "ns", t_self, 0, 0 },
        { "ipi_rt_spin",    "ns", t_ipi_spin, 0, 0 },
        { "ipi_rt_hlt",     "ns", t_ipi_hlt, 0, 0 },
        { "pf",             "ns", t_pf, 0, 0 },
        { "int3",           "ns", t_int3, 0, 0 },
        { "cr3_write",      "ns", t_cr3, 0, 0 },
        { "invlpg",         "ns", t_invlpg, 0, 0 },
        { "lost_1cpu",      "%",  t_lost1, 0, 0 },
        { "lost_allcpu",    "%",  t_lostall, 0, 0 },
        { "stall_max_allcpu", "us", t_stall, 0, 0 },
    };
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) b_run(&list[i]);
}
