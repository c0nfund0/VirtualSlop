/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * cpu_throttle.h - the CPU limit (-cpu-limit, vm.cfg "cpu-limit", the
 * control port's `cpu limit`): how much of the host's CPU time the guest
 * CPUs may use together, set at the start and changed while the guest
 * runs. The same on Windows (WHP) and Linux (KVM), and for every guest:
 * the guest takes no part in it.
 *
 * What the number means: a percentage of all of this computer's logical
 * processors together, as since 0.6.4. On 16 of them, 25 is 4 processors'
 * worth: a VM with 4 CPUs is not slowed, one with 8 gets half. 100 (or
 * none) is no limit. Only the guest CPUs' threads count and are held back.
 * The window, the control port and the disk, network and 3D helpers are
 * neither (until 0.7 the whole process was capped by a Windows job object,
 * which also stopped threads that held the device lock).
 *
 * How: one budget for all the guest CPUs. A thread adds the limit's share
 * of the time gone by, takes off what the CPUs used (the platform says:
 * CpuThrottleOps) and, when the budget is used up, raises a flag and
 * takes the CPUs out of the guest. A CPU looks at the flag before each
 * guest entry, with the device lock NOT held, and waits until the budget
 * is positive again; it still answers pause, snapshots, reset and
 * power-off meanwhile, and CPU 0 keeps serving the timers and devices. To
 * the guest a wait is what a busy host is: its clocks (TSC, timers) run on.
 *
 * Numbers: looks every 1 to 5 ms, more often the smaller the limit is for
 * the CPUs there are, so one wait stays in the tens of milliseconds; at
 * most 10 ms of the limit's share is saved up while the guest is idle; at
 * least a tenth of one processor is given, whatever the percentage, so
 * that a small limit on a small host does not make the guest unusable.
 *
 * Why not something of the host's: a partition's processor properties can
 * only be set before WHvSetupPartition(), and Hyper-V's own caps do not
 * work with the root scheduler, the only one on client Windows
 * (docs/CPU_HOTPLUG.md); a job object holds the whole process; cgroups need
 * a delegated group.
 *
 * Nothing here is the guest's to write. tests/test_cpuhp.c.
 */
#ifndef VSLOP_CORE_CPU_THROTTLE_H
#define VSLOP_CORE_CPU_THROTTLE_H
#include "core/base.h"

/* The budget alone (no clock, no threads). Rates in thousandths of one
 * host processor. */
#define THR_MILLI_MIN 100
typedef struct { int64_t bal; int held; } ThrBudget;
int  thr_milli(int pct, int lps);          /* a percentage of lps processors, at least THR_MILLI_MIN; 0 for none (0 or 100) */
int  thr_step(ThrBudget *b, int milli, uint64_t dt_ns, uint64_t used_ns);   /* 1 = the CPUs wait */
uint32_t thr_tick_ms(int milli, int ncpu); /* how long until the next look */

/* The platform's part (src/vslop.c, src/vslop_kvm.c; any thread). */
typedef struct {
    /* CPU cpu's time in use so far, in ns, never going back while its
     * thread lives; 0 = no such CPU */
    uint64_t (*used_ns)(int cpu);
    /* 1: from now on times are needed (called on the thread that will ask
     * for them); 0: not; or NULL */
    void (*account)(int on);
    void (*kick)(int all);     /* every CPU out of the guest (ctl_plat_kick()) */
} CpuThrottleOps;

/* Before the CPUs start: the host's logical processors, the platform, and
 * -cpu-limit's value (g_cpu_limit) in force. */
void cpu_throttle_init(int lps, const CpuThrottleOps *ops);
/* Any thread, the lock not needed: pct 1-100, or 0 for none. 0 = refused
 * (no thread for it): the limit as it was. */
int  cpu_throttle_set(int pct);
int  cpu_throttle_lps(void);
/* The limit in thousandths of a processor, 0 = none; and whether it is
 * less than what ncpu guest CPUs can use. */
int  cpu_throttle_milli(void);
int  cpu_throttle_pct(void);   /* as it was set, 0 = none */
int  cpu_throttle_slows(int ncpu);
/* The guest CPUs' use of the host over the next ms milliseconds, in
 * thousandths of a processor. Sleeps; the lock NOT held. */
int  cpu_throttle_measure(uint32_t ms);

/* A CPU's thread, the lock NOT held, before a guest entry: held: do not
 * enter; wait (at most ms) and go round the loop again. */
extern volatile atom_t cpu_throttle_hold;
#define cpu_throttle_held() (ATOM_LOAD(&cpu_throttle_hold) != 0)
void cpu_throttle_wait(int cpu, uint32_t ms);

#endif /* VSLOP_CORE_CPU_THROTTLE_H */
