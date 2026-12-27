/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * cpu_prio.h - how much of the host's CPU the guest CPUs' threads get
 * (-priority, vm.cfg "priority"): the values, the default and the
 * "auto" rule. No host calls; the Windows platform (src/vslop.c) applies
 * the choice to the threads that run guest CPUs (the
 * WHvRunVirtualProcessor loops) and to nothing else: the window, the 3D
 * renderer and the disk and file helpers stay at normal priority, so a
 * busy guest cannot starve the host's own desktop through them. The Linux
 * build accepts the option and keeps normal (a note for any other value).
 *
 * Why (owner's measurement, 2026-12, AMD 7800X3D, 16 threads, lost-time
 * monitor in every guest CPU): at normal priority a browser speed test
 * on the host took 10-27% of each guest CPU's time, stalls up to 19 ms;
 * with the process at high priority (start /high) 1.0%, longest 1.3 ms.
 * Windows gave the guest CPUs' cores to the host's normal threads.
 * Per value, the same test with 4 guest CPUs (lost time, longest stall):
 * normal 4.4%, 18.8 ms; highest 6.6%, 10.4 ms (no help: a normal-class
 * thread's dynamic boosts - I/O completion, foreground, GUI - reach 15 and
 * beat its base 10); mmcss 3.2%, every stall cut at about 2 ms (MMCSS
 * lets a thread that never sleeps run 80% and holds it back 20%: 738
 * stalls over 1 ms); high (start /high, base 13) 1.0%, 1.3 ms.
 *
 * Values:
 *   normal   as before: nothing set
 *   above    THREAD_PRIORITY_ABOVE_NORMAL
 *   highest  THREAD_PRIORITY_HIGHEST
 *   critical THREAD_PRIORITY_TIME_CRITICAL: base 15 in the normal class,
 *            the most a normal-class thread gets, above every boost
 *   mmcss    the Multimedia Class Scheduler's "Games" task (avrt.dll);
 *            highest when the service refuses (a note). Throttled: a
 *            guest CPU that keeps running stalls about 2 ms at a time
 *   high     the whole process in HIGH_PRIORITY_CLASS (as start /high;
 *            for comparison: the window and helpers rise too)
 *   auto     the default: cpu_prio_auto() below
 *
 * -cpu-limit PERCENT (vm.cfg "cpu-limit"; 1-100, none by default): a hard
 * cap on the whole vslop process's CPU time, in Windows' own measure: a
 * percentage of all of this computer's logical processors together (on 16
 * of them, 25 is 4 processors' worth, so a -smp 4 guest is not slowed by
 * it; 12 would hold it to about half). Windows applies it to the job
 * object the sandbox puts vslop in (src/host/sandbox_win.c,
 * JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP): once the share of a scheduling
 * interval is used up, every thread of vslop waits for the next one, so a
 * busy guest stalls by design. For background VMs, not for a desktop.
 *
 * tests/test_cpu_prio.c.
 */
#ifndef VSLOP_CORE_CPU_PRIO_H
#define VSLOP_CORE_CPU_PRIO_H

enum { PRIO_AUTO, PRIO_NORMAL, PRIO_ABOVE, PRIO_HIGHEST, PRIO_MMCSS, PRIO_HIGH, PRIO_CRITICAL, PRIO_COUNT };

/* The default when neither -priority nor vm.cfg names one. The final
 * default is chosen from the owner's measurements on Windows: change it
 * here only. */
#define PRIO_DEFAULT PRIO_AUTO

extern int g_cpu_prio;         /* PRIO_*: what the options asked for (PRIO_DEFAULT without) */
extern int g_cpu_prio_given;   /* 1: -priority or vm.cfg named it */

extern int g_cpu_limit;        /* -cpu-limit: 1-100, 0 = none */

/* "1".."100" (decimal digits only, no sign or spaces): the percent, else -1. */
int cpu_limit_parse(const char *v);

/* "normal", "above"...: the PRIO_* value, or -1 (exact lower-case words). */
int cpu_prio_parse(const char *v);
/* The option's word for a PRIO_* value ("?" outside the range). */
const char *cpu_prio_name(int p);

/* auto: critical while the host keeps at least two logical processors
 * the guest does not have (guest CPUs <= host logical processors - 2),
 * else above: time-critical threads on every core but one would leave the
 * desktop too little (a 4-thread laptop: -smp 2 critical, -smp 3 or 4
 * above). host_lps < 1 (unknown): above. */
int cpu_prio_auto(int guest_cpus, int host_lps);
/* What the guest CPUs' threads get: asked, with auto resolved. */
int cpu_prio_resolve(int asked, int guest_cpus, int host_lps);

#endif /* VSLOP_CORE_CPU_PRIO_H */
