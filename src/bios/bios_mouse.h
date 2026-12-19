/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * bios_mouse.h - BIOS PS/2 mouse services (INT 15h/C2h, IRQ 12).
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_BIOS_BIOS_MOUSE_H
#define VSLOP_BIOS_BIOS_MOUSE_H
#include "core/base.h"
#include "bios/regs.h"

extern int mq_n;
extern uint16_t mh_seg, mh_off;
extern volatile atom_t m_en;
extern volatile atom_t acc_dx, acc_dy, m_btn;
extern atom_t m_last_btn;
void mouse_flush(void);
void mouse_poll(void);
void int74(Regs *r);

#endif /* VSLOP_BIOS_BIOS_MOUSE_H */
