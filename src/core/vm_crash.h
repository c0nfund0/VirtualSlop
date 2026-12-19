/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vm_crash.h - the machine "crashed": the hypervisor failed, or the guest
 * did something vslop cannot handle (an exit reason it does not know, an
 * instruction the hypervisor's emulator could not emulate on a device's
 * memory, KVM's internal errors). SECURITY.md SEC-009, docs/REVIEW_PLAN.md
 * WP-G.
 *
 *   -on-crash stop|exit   stop: every CPU stays where it is (the control
 *                         port's pause), the reason is kept, and the owner
 *                         decides: the control port (stat says
 *                         "crashed: REASON"; regs, read, screen, snapshot
 *                         save, reset, poweroff), the window (title says
 *                         CRASHED; Machine > Reset or Right Ctrl+R) and -attach stay up. exit:
 *                         vslop ends with the message, as before this
 *                         option. Default: stop when something can look at
 *                         the stopped machine (-control, a window, -attach,
 *                         -service), exit otherwise (scripted runs).
 *
 * After a crash vslop's exit code is nonzero (as the old exit's) unless the
 * machine was reset since. machine_reset() clears the crash: a fresh VM.
 * Start-up errors (bad options, files that do not open, a hypervisor that
 * refuses to create the VM) still end vslop through die().
 *
 * VSLOP_DEBUG=crashtest: the next VM exit (once per change of VSLOP_DEBUG,
 * e.g. the control port's `debug crashtest`) is treated as one vslop
 * cannot handle, for tests.
 *
 * vm_crashed and the reason are set once (the first crash wins) from any
 * CPU thread; cleared under the device lock by machine_reset().
 */
#ifndef VSLOP_CORE_VM_CRASH_H
#define VSLOP_CORE_VM_CRASH_H
#include "core/base.h"

enum { VM_CRASH_AUTO, VM_CRASH_STOP, VM_CRASH_EXIT };
extern int g_on_crash;                    /* -on-crash; AUTO until vm_crash_policy() */
extern volatile atom_t vm_crashed;        /* 1: crashed; every CPU stays parked (control.c) */

int  vm_crash_option(int argc, char **argv, int *i);   /* -on-crash: 1 = taken */
void vm_crash_policy(int watched);        /* after the options: AUTO -> STOP if watched, else EXIT */
int  vm_crash_set(const char *reason);    /* 1 = this is the first crash (print it) */
const char *vm_crash_reason(void);        /* "" when not crashed */
void vm_crash_clear(void);                /* machine_reset(), lock held */
int  vm_crash_test(void);                 /* VSLOP_DEBUG=crashtest fires now (once); lock held */

#endif /* VSLOP_CORE_VM_CRASH_H */
