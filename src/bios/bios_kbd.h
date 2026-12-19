/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * bios_kbd.h - BIOS keyboard services (INT 09h/16h).
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_BIOS_BIOS_KBD_H
#define VSLOP_BIOS_BIOS_KBD_H
#include "core/base.h"
#include "bios/regs.h"

void int09(void);
int int16(Regs *r);

#endif /* VSLOP_BIOS_BIOS_KBD_H */
