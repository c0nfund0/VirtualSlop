/* SPDX-License-Identifier: GPL-2.0-or-later */
/* regs.c - see regs.h. */
#include "bios/regs.h"
#include "core/guest_mem.h"
#include "dev/pic_pit.h"

void set_seg(SegReg *s, uint16_t sel)
{ s->Selector = sel; s->Base = (uint64_t)sel << 4; }

void push16(Regs *r, uint16_t v)
{
    uint16_t sp = (uint16_t)r->rsp - 2;
    SETW(r->rsp, sp);
    wr16(((uint32_t)r->ss.Selector << 4) + sp, v);
}
/* edit the FLAGS image that IRET will restore */
void stk_flags(Regs *r, uint16_t set, uint16_t clr)
{
    uint32_t a = ((uint32_t)r->ss.Selector << 4) + (uint16_t)(r->rsp + 4);
    wr16(a, (uint16_t)((rd16(a) & ~clr) | set));
}

/* ------------------------------------------------ interrupt injection */
/* Deliver the PIC's highest-priority request if the CPU can take it now,
 * else ask the hypervisor for an exit as soon as it can. vCPU thread. */
void inject(void)
{
    if (!pic_pending()) return;
    if (hv_intr_ready()) hv_intr_inject(pic_ack());
    else hv_intr_window();
}

/* push an INT frame and enter guest vector `vec`, returning to F000:retoff */
void guest_int(Regs *r, int vec, uint16_t retoff)
{
    push16(r, (uint16_t)r->rfl);
    push16(r, 0xF000);
    push16(r, retoff);
    uint32_t t = rd32((uint32_t)vec * 4);
    r->rip = t & 0xFFFF;
    set_seg(&r->cs, (uint16_t)(t >> 16));
    r->rfl &= ~0x300ULL;
}
