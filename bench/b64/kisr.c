/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * kisr.c - the benchmark OS's interrupt handling and local APIC access.
 *
 * Built with -mgeneral-regs-only: a handler that returns to the interrupted
 * code must not change its SSE/AVX registers, and nothing here saves them.
 * Paths that never return (a test ended by a fault or the watchdog, a
 * panic) may call into the rest of the kernel.
 *
 * Exceptions: a #PF at k_pf_insn (the page-fault test) resumes at
 * k_pf_resume; #BP (the INT3 test) returns; any other exception on the
 * bootstrap CPU while a test runs under bp_try() ends that test with
 * "fault #XX"; on an application processor it parks the CPU and the
 * bootstrap CPU's wait reports it; otherwise it is a panic.
 */
#include "kernel.h"

int apic_x2;
volatile uint32_t *apic_mmio;
volatile int timer_mode;
volatile uint64_t timer_fire_tsc, timer_count, self_count, pong_count, ticks;
volatile int ping_reply_to;
volatile int guard_active;
uint64_t guard_jb[8];
char guard_why[64];
volatile int ap_fault[B64_MAXCPU];
uint32_t cpu_apic[B64_MAXCPU];
int ncpu_found;

uint32_t apic_rd(uint32_t reg)
{
    if (apic_x2) return (uint32_t)rdmsr(0x800 + (reg >> 4));
    return apic_mmio[reg >> 2];
}

void apic_wr(uint32_t reg, uint32_t v)
{
    if (apic_x2) wrmsr(0x800 + (reg >> 4), v);
    else apic_mmio[reg >> 2] = v;
}

void apic_eoi(void) { apic_wr(0xB0, 0); }

uint32_t apic_id(void)
{
    return apic_x2 ? (uint32_t)rdmsr(0x802) : apic_rd(0x20) >> 24;
}

int apic_icr(uint32_t dest, uint32_t lo)
{
    if (apic_x2) {
        wrmsr(0x830, ((uint64_t)dest << 32) | lo);
        return 0;
    }
    for (int i = 0; i < 1000000 && (apic_rd(0x300) & (1u << 12)); i++) cpu_relax();
    apic_wr(0x310, dest << 24);
    apic_wr(0x300, lo);
    return 0;
}

void apic_self_ipi(uint8_t vec)
{
    if (apic_x2) wrmsr(0x83F, vec);
    else apic_icr(0, (1u << 18) | vec);       /* shorthand "self", fixed */
}

int cpu_index(void)
{
    uint32_t id = apic_id();
    for (int i = 0; i < ncpu_found; i++) if (cpu_apic[i] == id) return i;
    return 0;
}

/* hex for the fault reason, without the SSE-using formatter */
static void hexs(char *d, const char *pre, uint64_t v, const char *post)
{
    int k = 0;
    while (*pre && k < 40) d[k++] = *pre++;
    int nd = 2;
    for (uint64_t t = v >> 8; t && nd < 16; t >>= 4) nd++;
    for (int i = nd - 1; i >= 0; i--) d[k++] = "0123456789ABCDEF"[(v >> (4 * i)) & 15];
    while (*post && k < 62) d[k++] = *post++;
    d[k] = 0;
}

static const char *const exc_name[32] = {
    "DE", "DB", "NMI", "BP", "OF", "BR", "UD", "NM", "DF", "09", "TS", "NP", "SS", "GP", "PF", "15",
    "MF", "AC", "MC", "XM", "VE", "CP", "22", "23", "24", "25", "26", "27", "HV", "VC", "SX", "31" };

void isr_dispatch(struct frame *f);
void isr_dispatch(struct frame *f)
{
    uint64_t v = f->vec;
    if (v < 32) {
        if (v == 14 && f->rip == (uint64_t)(uintptr_t)k_pf_insn) { f->rip = (uint64_t)(uintptr_t)k_pf_resume; return; }
        if (v == 3) return;
        if (v == 2) return;                                     /* NMI: ignore */
        int idx = cpu_index();
        if (idx != 0) {                                          /* an AP: park it */
            ap_fault[idx] = (int)v + 1;
            for (;;) __asm__ volatile("cli; hlt");
        }
        if (guard_active) {
            char pre[16] = "fault #";
            const char *n = exc_name[v];
            pre[7] = n[0]; pre[8] = n[1]; pre[9] = ' '; pre[10] = 'r'; pre[11] = 'i'; pre[12] = 'p'; pre[13] = '='; pre[14] = 0;
            hexs(guard_why, pre, f->rip, "");
            guard_active = 0;
            k_longjmp(guard_jb, 2);
        }
        panic_frame(f);
    }
    switch (v) {
    case V_TIMER:
        if (timer_mode == TM_TEST) { timer_fire_tsc = rdtsc(); timer_count++; }
        else if (timer_mode == TM_TICK) ticks++;
        else if (timer_mode == TM_WATCHDOG && guard_active && cpu_index() == 0) {
            apic_eoi();
            timer_mode = TM_OFF;
            guard_active = 0;
            hexs(guard_why, "timeout rip=", f->rip, "");
            k_longjmp(guard_jb, 3);
        }
        apic_eoi();
        return;
    case V_SELF: self_count++; apic_eoi(); return;
    case V_PING:                                                 /* on an AP: answer */
        apic_icr((uint32_t)ping_reply_to, V_PONG);
        apic_eoi();
        return;
    case V_PONG: pong_count++; apic_eoi(); return;
    case V_SPUR: return;                                         /* no EOI for spurious */
    default:
        if (v >= 0x20 && v < 0x30) {                             /* the 8259s (masked): */
            if (v == 0x27 || v == 0x2F) return;                  /* spurious IRQ 7/15 */
            if (v >= 0x28) outb(0xA0, 0x20);
            outb(0x20, 0x20);
            return;
        }
        apic_eoi();
        return;
    }
}
