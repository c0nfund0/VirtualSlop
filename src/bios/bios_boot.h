/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * bios_boot.h - boot: equipment word, boot devices, El Torito, the boot sector.
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_BIOS_BIOS_BOOT_H
#define VSLOP_BIOS_BIOS_BOOT_H
#include "core/base.h"
#include "bios/regs.h"

uint16_t equip_word(void);
void equip_update(void);
void guest_halt(Regs *r);
void do_boot(Regs *r);

#endif /* VSLOP_BIOS_BIOS_BOOT_H */
