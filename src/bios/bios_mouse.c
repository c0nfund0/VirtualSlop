/* SPDX-License-Identifier: GPL-3.0-or-later */
/* bios_mouse.c - see bios_mouse.h. */
#include "bios/bios_mouse.h"
#include "dev/pic_pit.h"
/* ------------------------------------------------------------------ mouse */
typedef struct { uint8_t st; int16_t x, y; } MPkt;
static MPkt mq[16];
int mq_n;
uint16_t mh_seg, mh_off;
volatile atom_t m_en;
volatile atom_t acc_dx, acc_dy, m_btn;
atom_t m_last_btn;

void mouse_flush(void)
{
    atom_t dx = ATOM_XCHG(&acc_dx, 0), dy = ATOM_XCHG(&acc_dy, 0);
    atom_t b = m_btn;
    if (!m_en || (!dx && !dy && b == m_last_btn)) { if (!m_en) m_last_btn = b; return; }
    m_last_btn = b;
    int first = 1;
    while (first || dx || dy) {
        first = 0;
        int sx = (int)(dx > 255 ? 255 : dx < -255 ? -255 : dx);
        int sy = (int)(dy > 255 ? 255 : dy < -255 ? -255 : dy);
        dx -= sx; dy -= sy;
        MPkt p;
        p.st = (uint8_t)(8 | (b & 7) | (sx < 0 ? 0x10 : 0) | (-sy < 0 ? 0x20 : 0));
        p.x = (int16_t)sx;
        p.y = (int16_t)(-sy);  /* PS/2: Y up is positive */
        LOCK();
        if (mq_n < 16) mq[mq_n++] = p;
        UNLOCK();
    }
    kick();
}
/* One mouse packet per IRQ12; the next is raised once int74() has handled
 * this one (vCPU thread, from machine_poll()). These packets bypass the
 * keyboard controller: only DOS, through INT 15h/C2, asks for them. */
void mouse_poll(void)
{
    LOCK(); int n = mq_n; UNLOCK();
    if (!n || (pic_s.irr | pic_s.isr) & 0x10) return;
    pic_set_irq(12, 0); pic_set_irq(12, 1); pic_set_irq(12, 0);
}

void int74(Regs *r)
{
    MPkt p;
    int have = 0;
    LOCK();
    if (mq_n) { p = mq[0]; memmove(mq, mq + 1, (size_t)(mq_n - 1) * sizeof(MPkt)); mq_n--; have = 1; }
    UNLOCK();
    pic_eoi(12);
    if (!have || !m_en || (!mh_seg && !mh_off)) return;
    push16(r, p.st);
    push16(r, (uint16_t)p.x);
    push16(r, (uint16_t)p.y);
    push16(r, 0);
    push16(r, 0xF000);
    push16(r, 0x0A00);  /* stub: add sp,8 ; iret */
    r->rip = mh_off;
    set_seg(&r->cs, mh_seg);
}
