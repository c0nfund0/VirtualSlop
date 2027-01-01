/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ctl_cpu.h - the running machine's CPUs: how many there are and how much
 * of the host they may use, both changed while the guest runs. The control
 * port's `cpu`, `cpu count N`, `cpu limit PERCENT|off`
 * (docs/CONTROL_API.md), the VM window's Machine menu and, through its
 * control pipe, vslop-manager. The work is core/cpu_throttle.h's (the
 * limit, any guest) and dev/dev_cpuhp.h's (the count, -max-cpus and a
 * guest that takes part).
 *
 * With -config a value that was taken is written to vm.cfg ("smp",
 * "cpu-limit"), so the next start has it, as `disk attach` does.
 *
 * Attackers: a control client: numbers only, bounded here. The guest gives
 * nothing to this module but its _OST status byte, shown as "refused".
 */
#ifndef VSLOP_CTL_CTL_CPU_H
#define VSLOP_CTL_CTL_CPU_H
#include "ctl/control.h"

/* Any thread but a guest CPU's, the lock NOT held. 1 = done or asked for,
 * 0 = refused, nothing changed; msg says what. ctl_cpu_count() waits up to
 * 3 s for the guest. percent 0: no limit. */
int ctl_cpu_count(int n, char *msg, size_t msgn);
int ctl_cpu_limit(int percent, char *msg, size_t msgn);
/* Why the count cannot change, or NULL */
const char *ctl_cpu_fixed(void);
/* `cpu`'s text: one "KEY VALUE" a line. Takes about a fifth of a second. */
void ctl_cpu_text(CtlOut *o);

#endif /* VSLOP_CTL_CTL_CPU_H */
