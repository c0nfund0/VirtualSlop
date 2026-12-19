/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * pic_pit.h - PIC (8259), PIT (8254) and port 61h.
 * (Split out of vslop_core.h.)
 */
#ifndef VSLOP_DEV_PIC_PIT_H
#define VSLOP_DEV_PIC_PIT_H
#include "core/base.h"
#include "core/snap_fmt.h"
/* ---------------------------------------- PIC (8259), ports 20h/21h, A0h/A1h
 * Stage 2 module, and the only way interrupts reach the guest: devices raise
 * lines with pic_set_irq(), and inject() delivers whatever the PIC has
 * pending at the vector the guest programmed (the built-in BIOS programs
 * 08h and 70h, as a PC BIOS does). Edge-triggered, fully nested, cascade on
 * IR2; no auto-EOI, special mask mode or rotation. The PIIX's edge/level
 * control registers (ELCR, 4D0h master / 4D1h slave) make an input
 * level-triggered: requesting while its line is high, so a shared PCI
 * INTx line that stays up after an EOI asks again (the built-in BIOS sets
 * them for the IRQs it routes PCI interrupts to, dev_pci.h). vCPU thread only: other
 * threads hand their input to a device's queue and kick() the vCPU. */
typedef struct {
    uint8_t irr, isr, imr;
    int init, icw_idx, icw_n;
    uint8_t vector_base;
    int read_isr;  /* OCW3 read-select: 0 = next command-port read gives IRR, 1 = ISR */
    uint8_t line;  /* current level of each IR input, for edge detection */
    uint8_t elcr;  /* PIIX ELCR (ports 4D0h/4D1h): 1 = level-triggered input, pending while its line is high */
} Pic;
extern Pic pic_m, pic_s;
void pic_set_irq(int irq, int level);
void pic_set_level(int irq, int level);   /* ELCR bit of irq: 1 = level-triggered */
int pic_pending(void);
void pic_eoi(int irq);
uint8_t pic_ack(void);
void pic_reset(Pic *p);
void pic_out(void *ctx, uint16_t port, int sz, uint32_t v);
void pic_register(Pic *p, uint16_t base);

/* ---------------------------------------------- PIT (8254), ports 40h-43h
 * Stage 2 module. Counts down in real time (host_ns()-based)
 * so "programs that read the timer directly" (polling counter 0/2 instead of
 * waiting for an IRQ0 that nothing generates yet) get a correct answer, with
 * no interrupt wiring needed for that to work. Modeled as a free-running
 * periodic countdown for every mode; exact for modes 2/3 (system tick, PC
 * speaker - overwhelmingly the common case) and an approximation for the
 * one-shot modes (0,1,4,5), which don't auto-restart on real hardware the
 * way this always does. BCD mode (command register bit 0) is accepted but
 * ignored; counting is always binary. */
typedef struct {
    uint16_t reload;      /* 0 means 65536, per real 8254 semantics */
    uint8_t rl;           /* 1 = LSB only, 2 = MSB only, 3 = LSB then MSB */
    uint8_t mode;
    uint8_t write_phase;  /* rl==3 writes: 0 = next byte is LSB, 1 = next is MSB */
    uint8_t write_lo;
    uint8_t read_phase;   /* rl==3 reads: 0 = next byte is LSB, 1 = next is MSB */
    int latched;
    uint16_t latch_val;
    uint64_t t0;          /* host_ns() when the count was last (re)loaded */
} Counter;
extern Counter pit_ctr[3];
extern volatile uint64_t pit_irq_at;
void pit_poll(void);
void pit_out(void *ctx, uint16_t port, int sz, uint32_t v);
void pit_init(void);
extern uint8_t port61;
extern uint64_t port61_t0;
extern uint64_t port61_read_at;
void port61_init(void);

/* snapshot sections (src/core/vslop_snap.c) */
void snap_save_pic(SnapBuf *out);
int snap_load_pic(SnapRd *r, int apply);
void snap_save_pit(SnapBuf *out, uint64_t now);
int snap_load_pit(SnapRd *r, uint64_t now, int apply);
void snap_save_port61(SnapBuf *out, uint64_t now);
int snap_load_port61(SnapRd *r, uint64_t now, int apply);

#endif /* VSLOP_DEV_PIC_PIT_H */
