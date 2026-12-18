/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * machine.h - the machine: BIOS dispatch, INT 15h, reset, start-up and the I/O entry points.
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_CORE_MACHINE_H
#define VSLOP_CORE_MACHINE_H
#include "core/base.h"
#include "bios/regs.h"

void machine_poll(void);
extern int g_bios_fast;
void cmos_mem_sizes(void);
void bios_init(void);
extern int g_trace;
void bios_trap(Regs *r, int vec);

#endif /* VSLOP_CORE_MACHINE_H */
