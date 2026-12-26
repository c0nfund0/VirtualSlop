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
/* A port access a CPU thread may answer without the device lock, the
 * loop's polls or interrupt injection, because it touches no device state:
 * a write to port 80h (no device takes it) and a 32-bit read of the ACPI PM
 * timer (dev_pm.h), each while the bus still sends that port there (bus.h
 * quick ports). 1 = answered (*val for a read). Any thread, no lock.
 * VSLOP_DEBUG=noquickio or nofast: never (every access the normal way);
 * nor with -iotrace. */
int machine_quick_io(uint16_t port, int sz, int write, uint32_t *val);
void machine_save_state(void);   /* at exit: -bios-vars and -tpm files, if behind */
extern int g_bios_fast;
void cmos_mem_sizes(void);
extern int g_trace;
void bios_trap(Regs *r, int vec);
/* The port-0xE0 trap runs the built-in BIOS's stubs (BIOS_FAST): accept it
 * only when the built-in BIOS is the firmware (no -bios image, no -kernel)
 * and the CPU is in real mode (cr0 PE = 0, cs.Base = F000h). A UEFI or
 * kernel guest building an F000-based segment must not reach it (AUD-22).
 * Both platforms ask here before calling bios_trap(). */
int machine_bios_trap_ok(uint64_t cr0, uint64_t cs_base);
void machine_reset(void);

#endif /* VSLOP_CORE_MACHINE_H */
