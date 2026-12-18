/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_ioapic.h - I/O APIC (82093AA-style), and the MP table that tells a
 * guest about it.
 *
 * Included by vslop_core.h. Only present when the platform gives the guest
 * a local APIC (g_apic): the hypervisor emulates each CPU's local APIC and
 * vslop the I/O APIC, which turns interrupt lines into APIC messages through
 * the platform's hv_msi_pin(). The 8259 PIC stays connected as well, through
 * LINT0 in "virtual wire" mode, so DOS and BIOS code see no difference; an
 * operating system that switches to the I/O APIC masks the PIC.
 *
 * 24 inputs at 0xFEC00000. ISA IRQ n is input n, except the timer (IRQ0),
 * which is input 2, as on PCs; the MP table and, later, ACPI say so.
 */
#ifndef VSLOP_DEV_DEV_IOAPIC_H
#define VSLOP_DEV_DEV_IOAPIC_H
#include "core/base.h"
#include "core/snap_fmt.h"
#define IOAPIC_BASE 0xFEC00000ull
#define IOAPIC_PINS 24
extern int g_apic;
extern int g_ncpu;   /* virtual CPUs; APIC ids 0..g_ncpu-1; more than one needs g_apic */

/* platform: deliver the APIC message (MSI address/data form) for I/O APIC input `pin` */
void hv_msi_pin(int pin, uint64_t addr, uint32_t data);
struct ioa_state {
    uint8_t id, sel;
    uint64_t redir[IOAPIC_PINS];
    uint32_t level;           
};
extern struct ioa_state ioa;
void ioapic_set_irq(int pin, int level);
void ioapic_eoi(uint8_t vector);
void ioapic_isa_irq(int irq, int level);
uint8_t ioapic_id(int ncpu);   /* the I/O APIC's 4-bit id for ncpu CPUs (register, MP table, MADT) */
void mp_table_write(void);
void ioapic_reset(void);
void ioapic_register(void);
void snap_save_ioapic(SnapBuf *out);
int snap_load_ioapic(SnapRd *r, int apply);

#endif /* VSLOP_DEV_DEV_IOAPIC_H */
