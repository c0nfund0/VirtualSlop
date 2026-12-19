/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * machine.h - the machine: BIOS dispatch, INT 15h, reset, start-up and the I/O entry points.
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_CORE_MACHINE_H
#define VSLOP_CORE_MACHINE_H
#include "core/base.h"
#include "bios/regs.h"

/* The disks the options name (-hda, -fda, -cdrom, -guest-tools, core/options.h's
 * vm_opts), opened before the devices register; dies with a message if one
 * cannot be. Also starts -disk-reserve's watch. */
void machine_open_disks(void);
void legacy_devices_register(void);
void machine_poll(void);
void machine_save_state(void);   /* at exit: -bios-vars and -tpm files, if behind */
extern int g_bios_fast;
void cmos_mem_sizes(void);
extern int g_trace;
void bios_trap(Regs *r, int vec);
void machine_reset(void);

#endif /* VSLOP_CORE_MACHINE_H */
