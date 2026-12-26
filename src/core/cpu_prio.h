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
 *
 * Values:
 *   normal   as before: nothing set
 *   above    THREAD_PRIORITY_ABOVE_NORMAL
 *   highest  THREAD_PRIORITY_HIGHEST
 *   mmcss    the Multimedia Class Scheduler's "Games" task (avrt.dll);
 *            highest when the service refuses (a note)
 *   high     the whole process in HIGH_PRIORITY_CLASS (as start /high;
 *            for comparison: the window and helpers rise too)
 *   auto     the default: cpu_prio_auto() below
 * tests/test_cpu_prio.c.
 */
#ifndef VSLOP_CORE_CPU_PRIO_H
#define VSLOP_CORE_CPU_PRIO_H

enum { PRIO_AUTO, PRIO_NORMAL, PRIO_ABOVE, PRIO_HIGHEST, PRIO_MMCSS, PRIO_HIGH, PRIO_COUNT };

/* The default when neither -priority nor vm.cfg names one. The final
 * default is chosen from the owner's measurements on Windows: change it
 * here only. */
#define PRIO_DEFAULT PRIO_AUTO

extern int g_cpu_prio;         /* PRIO_*: what the options asked for (PRIO_DEFAULT without) */
extern int g_cpu_prio_given;   /* 1: -priority or vm.cfg named it */

/* "normal", "above"...: the PRIO_* value, or -1 (exact lower-case words). */
int cpu_prio_parse(const char *v);
/* The option's word for a PRIO_* value ("?" outside the range). */
const char *cpu_prio_name(int p);

/* auto: mmcss, but above when the guest has at least as many CPUs as the
 * host has logical processors less one (a 4-thread laptop with -smp 3 or 4
 * keeps one core's worth for its own desktop: MMCSS threads would take
 * it). host_lps < 1 (unknown): mmcss. */
int cpu_prio_auto(int guest_cpus, int host_lps);
/* What the guest CPUs' threads get: asked, with auto resolved. */
int cpu_prio_resolve(int asked, int guest_cpus, int host_lps);

#endif /* VSLOP_CORE_CPU_PRIO_H */
