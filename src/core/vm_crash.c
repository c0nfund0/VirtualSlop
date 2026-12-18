/* SPDX-License-Identifier: GPL-2.0-or-later */
/* vm_crash.c - see vm_crash.h. */
#include "core/vm_crash.h"

int g_on_crash = VM_CRASH_AUTO;
volatile atom_t vm_crashed;
static volatile atom_t crash_claim;      /* taken by the first crash, until cleared */
static char crash_why[256];              /* written once, before vm_crashed is set */

int vm_crash_option(int argc, char **argv, int *i)
{
    if (strcmp(argv[*i], "-on-crash") || *i + 1 >= argc) return 0;
    const char *v = argv[++*i];
    if (!strcmp(v, "stop")) g_on_crash = VM_CRASH_STOP;
    else if (!strcmp(v, "exit")) g_on_crash = VM_CRASH_EXIT;
    else die("-on-crash takes stop or exit, not %s", v);
    return 1;
}

void vm_crash_policy(int watched)
{
    if (g_on_crash == VM_CRASH_AUTO) g_on_crash = watched ? VM_CRASH_STOP : VM_CRASH_EXIT;
}

int vm_crash_set(const char *reason)
{
    if (ATOM_XCHG(&crash_claim, 1)) return 0;
    snprintf(crash_why, sizeof crash_why, "%s", reason && *reason ? reason : "unknown");
    ATOM_XCHG(&vm_crashed, 1);
    return 1;
}

const char *vm_crash_reason(void) { return vm_crashed ? crash_why : ""; }

void vm_crash_clear(void)
{
    if (!crash_claim) return;
    ATOM_XCHG(&vm_crashed, 0);
    crash_why[0] = 0;
    ATOM_XCHG(&crash_claim, 0);
}

int vm_crash_test(void)
{
    static int seen, on, fired_gen;
    if (!debug_on("crashtest", &seen, &on) || fired_gen == dbg_gen) return 0;
    fired_gen = dbg_gen;
    return 1;
}
