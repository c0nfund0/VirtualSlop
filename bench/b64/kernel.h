/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * kernel.h - what the benchmark OS's files share: the boot information the
 * loaders hand over, the machine it found (ACPI, APIC, timers), and the
 * low-level helpers. kernel.c owns the state; kisr.c (built with
 * -mgeneral-regs-only, so an interrupt that returns never touches the
 * interrupted code's SSE/AVX registers) has the interrupt handling and
 * the APIC accessors; vmtests.c the virtualization tests.
 */
#ifndef VSLBENCH64_KERNEL_H
#define VSLBENCH64_KERNEL_H
#include <stdint.h>
#include <stddef.h>
#include "bench64.h"

#define KERNEL_BASE 0x200000ULL

/* Boot information at a fixed layout (boot16.S writes it from assembly). */
#define BI_MAGIC  0x49424256u   /* "VBBI" */
#define BI_MAXMEM 128
struct bi_mem { uint64_t base, len; uint32_t type, attr; };   /* E820 layout: 1 = usable */
struct bootinfo {
    uint32_t magic, type;           /* 1 BIOS, 2 UEFI */
    uint64_t rsdp;                  /* 0: search the BIOS area */
    uint64_t fb_base;               /* 0: VGA text mode at B8000h */
    uint32_t fb_w, fb_h, fb_pitch, fb_bpp;
    uint32_t fb_fmt;                /* 0 RGBX, 1 BGRX */
    uint32_t tramp;                 /* a free 4 KB page below 1 MB for the APs */
    uint32_t nmem, pad;
    uint64_t res0;
    struct bi_mem mem[BI_MAXMEM];
};
_Static_assert(sizeof(struct bootinfo) == 64 + 24 * BI_MAXMEM, "bootinfo layout");

/* the interrupt frame isr_common builds */
struct frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8, rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vec, err, rip, cs, rflags, rsp, ss;
};

/* vectors */
#define V_TIMER  0x40
#define V_WAKE   0x41
#define V_SELF   0x43
#define V_PING   0x44
#define V_PONG   0x45
#define V_SPUR   0xFF

/* ---- port I/O, MSRs, TSC ---- */
static inline uint8_t inb(uint16_t p) { uint8_t v; __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline uint32_t inl(uint16_t p) { uint32_t v; __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline void outb(uint16_t p, uint8_t v) { __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(p)); }
static inline uint16_t inw(uint16_t p) { uint16_t v; __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(p)); return v; }
static inline void outw(uint16_t p, uint16_t v) { __asm__ volatile("outw %0, %1" : : "a"(v), "Nd"(p)); }
static inline void outl(uint16_t p, uint32_t v) { __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"(p)); }
static inline uint64_t rdtsc(void) { uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); return ((uint64_t)hi << 32) | lo; }
static inline uint64_t rdmsr(uint32_t m) { uint32_t lo, hi; __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m)); return ((uint64_t)hi << 32) | lo; }
static inline void wrmsr(uint32_t m, uint64_t v) { __asm__ volatile("wrmsr" : : "c"(m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32))); }
static inline void cpu_relax(void) { __asm__ volatile("pause" ::: "memory"); }
static inline void sti(void) { __asm__ volatile("sti" ::: "memory"); }
static inline void cli(void) { __asm__ volatile("cli" ::: "memory"); }

/* ---- kentry.S ---- */
extern const uint64_t isr_table[256];
extern char tramp_start[], tramp_end[], tramp_cr3[], tramp_stack[], tramp_entry[];
void ap_entry64(void);
void gdt_load(void *gdtr);
int k_setjmp(uint64_t ctx[8]);
void k_longjmp(uint64_t ctx[8], int v) __attribute__((noreturn));
void k_pf_loop(void *unmapped, uint64_t n);
extern char k_pf_insn[], k_pf_resume[];
void k_int3_loop(uint64_t n);
void k_rdmsr_loop(uint32_t msr, uint64_t n);

/* ---- kisr.c: APIC and interrupts ---- */
extern int apic_x2;                     /* x2APIC mode */
extern volatile uint32_t *apic_mmio;    /* xAPIC registers */
uint32_t apic_rd(uint32_t reg);
void apic_wr(uint32_t reg, uint32_t v);
void apic_eoi(void);
uint32_t apic_id(void);
/* send an IPI: fixed delivery of `vec`, or the raw low word (INIT, SIPI) */
int apic_icr(uint32_t dest, uint32_t lo);
void apic_self_ipi(uint8_t vec);

enum { TM_OFF, TM_WATCHDOG, TM_TEST, TM_TICK };
extern volatile int timer_mode;
extern volatile uint64_t timer_fire_tsc, timer_count, self_count, pong_count, ticks;
extern volatile int ping_reply_to;     /* APIC id the AP answers a ping to */
/* the BSP's guard (bp_try): an exception or the watchdog ends the test */
extern volatile int guard_active;
extern uint64_t guard_jb[8];
extern char guard_why[64];
extern volatile int ap_fault[B64_MAXCPU];
int cpu_index(void);                    /* 0 = BSP; from the APIC id */
extern uint32_t cpu_apic[B64_MAXCPU];
extern int ncpu_found;
void panic_frame(const struct frame *f) __attribute__((noreturn));   /* kernel.c */

/* ---- kernel.c ---- */
extern double tsc_hz;                   /* TSC ticks per second */
extern double apic_hz;                  /* APIC timer ticks per second at divide 1 */
extern uint16_t pm_port;                /* ACPI PM timer, 0 if none */
extern uint32_t pm_mask;
extern volatile uint64_t *hpet;         /* HPET registers, 0 if none */
extern uint64_t ioapic_base;
extern int tsc_deadline;
extern uint8_t *pages4k_va;             /* the 4 KB-page region */
extern volatile int ap_idle_hlt;
int ap_count(void);                     /* APs that started */
void ap_wake_all(void);                 /* a wake-up IPI to every AP (after HLT idling) */
void kprintf(const char *fmt, ...) B_PRINTF(1, 2);
void *kmemset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);
void delay_us(uint64_t us);
/* Device registers at physical `phys`: an uncached mapping, the identity
 * map's own below its limit, else a window above 1 TB; NULL if out of room. */
void *mmio_map(uint64_t phys, uint64_t len);
/* Memory for the rest of the run (a NIC's rings and buffers), zeroed,
 * 4 KB aligned, physical = virtual; taken off the top of the test memory. */
void *kalloc_keep(uint64_t bytes);

/* ---- vmtests.c ---- */
void run_vm_tests(void);
void run_lost_monitor(void);        /* B64_MONITOR: never returns */

/* ---- net.c ---- */
void run_net_tests(void);
void run_gpu_tests(void);               /* gpu.c */
void run_disk_tests(void);              /* disk.c: only on a marked test disk */

#endif /* VSLBENCH64_KERNEL_H */
