/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ctl_memory.h - the memory of the running machine: the control port's
 * `memory` and `memory set SIZE` (docs/CONTROL_API.md), the VM window's
 * Machine > Memory and, through its control pipe, vslop-manager. The
 * device is dev/dev_virtio_mem.h; how it was chosen: docs/LIVE_MEMORY.md.
 *
 * The size asked for and the size there are two numbers: the driver in
 * the guest does the work, in its own time, and gives back only what it
 * can empty. `memory set` therefore answers what was asked for, and
 * `memory` both.
 *
 * Races. The size is changed under the device lock, which every request of
 * the guest and every reset holds too. A snapshot sets its busy flag and
 * then waits for the lock once: it is seen here (refused), or it starts
 * after the change and saves it. A paused machine takes a new size: the
 * driver learns it when it runs. Growing is refused unless the host has
 * the memory at that moment; should it be gone when the guest takes it,
 * the size asked for goes back to the one before (dev_virtio_mem.c).
 *
 * Attackers: a control client: SIZE is bounded by -m and -mem-max, and it
 * writes one line of vm.cfg, a number. The guest gives the size there
 * (always between -m and what was asked for at some time) and nothing else.
 */
#ifndef VSLOP_CTL_CTL_MEMORY_H
#define VSLOP_CTL_CTL_MEMORY_H
#include "dev/dev_virtio_mem.h"

/* Any thread, the lock NOT held. */
/* The state, and why `memory set` cannot work now: NULL = it can. */
const char *ctl_memory(VmemInfo *out);
/* SIZE as -resize takes it (MB, or with M, G, T). 1 = asked for, and
 * mem-now in vm.cfg; 0 = refused, nothing changed. msg says what or why. */
int ctl_memory_set(const char *size, char *msg, size_t msgn);
/* "start=1024 now=1536 asked=2048 max=4096 step=2 driver=running" or
 * "... driver=none", MB; then " fixed: WHY" when it cannot be set now */
void ctl_memory_line(char *out, size_t n);
/* vm.cfg's KEY = VAL (its last line of that key, or a new one at the end);
 * note: what became of it, for a reply ("" without -config). */
void ctl_cfg_set(const char *key, const char *val, char *note, size_t noten);

#endif /* VSLOP_CTL_CTL_MEMORY_H */
