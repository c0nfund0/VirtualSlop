/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * fd_budget.h - one budget of host descriptors for everything a guest can
 * make vslop open (review D2, S5; CODING.md 2.5): virtio-fs's open files
 * and directories, across all shares, and the NAT's sockets together.
 * Each would stay under its own cap; together, and with 8 shares, they
 * could still run vslop out of descriptors, and then its own files (disk
 * images, snapshots, the control port) fail too.
 *
 * The budget is the host's descriptor limit less a reserve for vslop
 * itself (disk images and VirtualBox snapshot chains, the hypervisor's
 * descriptors per CPU, control port, serial, window):
 *   Linux    the RLIMIT_NOFILE soft limit, raised first towards the hard
 *            limit (up to 16384), less a quarter of it (at least 256)
 *   Windows  a fixed 16384 (handles are not scarce there; the number only
 *            keeps a guest from making millions)
 * A module that holds descriptors registers a function counting them
 * (fd_budget_add()); before opening one more it asks fd_budget_room().
 * Over the budget virtio-fs answers ENFILE and the NAT treats it as its
 * own cap (the quietest connection goes, or the new one is refused).
 * Lock held (all its users run under the device lock).
 */
#ifndef VSLOP_CORE_FD_BUDGET_H
#define VSLOP_CORE_FD_BUDGET_H
#include "core/base.h"

extern uint32_t g_fd_budget;        /* 0: from the host's limit at first use; tests set their own */
void     fd_budget_add(uint32_t (*count)(void));   /* the same function twice counts once */
uint32_t fd_budget_limit(void);
uint32_t fd_budget_used(void);
int      fd_budget_room(uint32_t n);                /* 1 = n more fit */

#endif /* VSLOP_CORE_FD_BUDGET_H */
