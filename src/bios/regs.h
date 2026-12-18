/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * regs.h - real-mode registers, stack helpers, interrupt injection.
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_BIOS_REGS_H
#define VSLOP_BIOS_REGS_H
#include "core/base.h"
/* ------------------------------------------------------------- registers */
typedef struct Regs {
    uint64_t rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, rip, rfl;
    SegReg es, cs, ss, ds;
} Regs;
void set_seg(SegReg *s, uint16_t sel);
void push16(Regs *r, uint16_t v);
void stk_flags(Regs *r, uint16_t set, uint16_t clr);
#define CF_SET(r) stk_flags(r, 1, 0)
#define CF_CLR(r) stk_flags(r, 0, 1)
#define ZF(r, on) do { if (on) stk_flags(r, 0x40, 0); else stk_flags(r, 0, 0x40); } while (0)
void inject(void);
void guest_int(Regs *r, int vec, uint16_t retoff);

#endif /* VSLOP_BIOS_REGS_H */
