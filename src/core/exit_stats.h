/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * exit_stats.h - VSLOP_DEBUG=exits: what each kind of exit to vslop costs.
 * The platform layers (src/vslop.c, src/vslop_kvm.c) time each exit by kind
 * and by path (vslop's own fast path, the hypervisor's instruction
 * emulator, a doorbell that never stopped the vCPU, a port answered
 * without the device lock), in three parts:
 *   handler      vslop's handler for it, from taking the device lock (or,
 *                without the lock, from the return) until it is done; of
 *                that, the time in the hypervisor's register calls (WHP)
 *   exit->entry  from the hypervisor's return to the next entry: the
 *                handler, the wait for the lock, CPU 0's loop
 *   in run       inside the hypervisor's run call: the hypervisor's own
 *                exit and entry, and the guest's time since the last exit
 * Plus CPU 0's loop between two runs (control point, machine_poll() and
 * each device's poll in it, interrupt injection) and the wait for the
 * device lock after an exit; these lines give the longest one too (max,
 * microseconds: docs/DISK_LOCKING.md). Every 5 seconds, and
 * when the run ends, a block of lines on stderr. Off: one test of a flag
 * per exit, nothing timed.
 *
 * Each CPU thread keeps its own XsCpu (only that thread touches it); the
 * totals are added under the device lock (xs_exit_done(), xs_add(),
 * xs_hv_add(), xs_poll_add()), so they need no atomics; xs_tick() is
 * called by CPU 0's loop, also locked.
 */
#ifndef VSLOP_CORE_EXIT_STATS_H
#define VSLOP_CORE_EXIT_STATS_H
#include <stdint.h>

enum {
    XS_IO_FAST,       /* IN/OUT handled directly (no emulator) */
    XS_IO_QUICK,      /* IN/OUT answered without the device lock (machine_quick_io()) */
    XS_IO_EMU,        /* port I/O through the hypervisor's emulator (string I/O) */
    XS_IO_BIOS,       /* the built-in BIOS's service port */
    XS_MMIO_FAST,     /* device memory access decoded by mmio_insn.c (or by KVM) */
    XS_MMIO_EMU,      /* device memory access through the emulator */
    XS_DOORBELL,      /* a queue notify that arrived as a doorbell / ioeventfd, not an exit */
    XS_CPUID, XS_MSR, XS_HALT, XS_IRQWIN, XS_EOI, XS_CANCEL, XS_OTHER,
    XS_LOOP,          /* CPU 0 between two runs: control point, machine_poll(), inject() */
    XS_LOOP_CTL,      /*   of which the control point */
    XS_LOOP_POLL,     /*   machine_poll() */
    XS_LOOP_INJECT,   /*   interrupt injection */
    XS_LOCK,          /* waiting for the device lock after an exit (another thread had it) */
    XS_N
};
#define XS_EXIT_KINDS (XS_OTHER + 1)   /* the kinds that are exits */

typedef struct XsCpu {
    uint64_t enter, ret;     /* host_ns() at the last run's entry and return */
    int last;                /* the last exit's kind, -1 none */
    int pend_kind;           /* a locked exit whose exit->entry time waits for the lock */
    uint64_t pend_out;
    uint64_t run_ns;         /* the run that ended in the exit being handled */
    struct { uint64_t n, h, hv, run, out; } quick;   /* lock-free exits, not yet added */
} XsCpu;

int xs_on(void);                          /* VSLOP_DEBUG=exits */
uint64_t xs_start(void);                  /* host_ns() if on, else 0 */
void xs_add(int kind, uint64_t t0);       /* one of `kind`, begun at t0 (from xs_start(); 0: not counted) */
void xs_tick(void);                       /* CPU 0's loop: the lines every 5 s */
void xs_report(void);                     /* the lines now (the end of the run), if on */

void xs_cpu_init(XsCpu *c);
void xs_run_enter(XsCpu *c);              /* just before the hypervisor's run call; any lock */
void xs_run_exit(XsCpu *c);               /* just after it returns */
uint64_t xs_handler_begin(void);          /* lock held: the handler starts (xs_start() value) */
void xs_exit_done(XsCpu *c, int kind, uint64_t h0);   /* lock held: the exit is handled */
/* No lock: an exit answered without it, its handler begun at h0, hv_ns of
 * it in register calls; added at this CPU's next xs_exit_done(). */
void xs_quick_done(XsCpu *c, uint64_t h0, uint64_t hv_ns);
void xs_hv_add(uint64_t t0);              /* lock held: a register call begun at t0, for the exit being handled */
void xs_poll_add(int dev, const char *name, uint64_t t0);   /* lock held: machine_poll()'s device `dev` */
#endif
