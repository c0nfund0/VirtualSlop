/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * exit_stats.h - VSLOP_DEBUG=exits: what each kind of exit to vslop costs.
 * The platform layers (src/vslop.c, src/vslop_kvm.c) time the handling of
 * each exit, from the moment the hypervisor returns until the handler is
 * done, by kind and by path (vslop's own fast path, the hypervisor's
 * instruction emulator, a doorbell that never stopped the vCPU), plus CPU
 * 0's housekeeping between two runs (polls, interrupt injection). Every 5
 * seconds, and when the run ends, one line per kind seen: count, per
 * second, and the average time in microseconds. Off: one test of a flag
 * per exit, nothing timed.
 *
 * Callers hold the device lock (every exit handler does), so the counters
 * need no atomics; xs_tick() is called by CPU 0's loop, also locked.
 */
#ifndef VSLOP_CORE_EXIT_STATS_H
#define VSLOP_CORE_EXIT_STATS_H
#include <stdint.h>

enum {
    XS_IO_FAST,       /* IN/OUT handled directly (no emulator) */
    XS_IO_EMU,        /* port I/O through the hypervisor's emulator (string I/O) */
    XS_IO_BIOS,       /* the built-in BIOS's service port */
    XS_MMIO_FAST,     /* device memory access decoded by mmio_insn.c (or by KVM) */
    XS_MMIO_EMU,      /* device memory access through the emulator */
    XS_DOORBELL,      /* a queue notify that arrived as a doorbell / ioeventfd, not an exit */
    XS_CPUID, XS_MSR, XS_HALT, XS_IRQWIN, XS_EOI, XS_CANCEL, XS_OTHER,
    XS_LOOP,          /* CPU 0 between two runs: control point, machine_poll(), inject() */
    XS_LOCK,          /* waiting for the device lock after an exit (another thread had it) */
    XS_N
};
int xs_on(void);                          /* VSLOP_DEBUG=exits */
uint64_t xs_start(void);                  /* host_ns() if on, else 0 */
void xs_add(int kind, uint64_t t0);       /* one of `kind`, begun at t0 (from xs_start(); 0: not counted) */
void xs_tick(void);                       /* CPU 0's loop: the line every 5 s */
void xs_report(void);                     /* the line now (the end of the run), if on */
#endif
