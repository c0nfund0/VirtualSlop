/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_pm.h - ACPI power management: the PIIX4 power-management function.
 *
 * Included by vslop_core.h. PCI function 00:01.3 (8086:7113), as on QEMU's
 * "pc" machine. Its configuration register 40h (PMBA) places a 64-byte block
 * of I/O ports, enabled by bit 0 of register 80h (PMREGMISC). The ACPI
 * tables (dev_acpi.h, FADT) point the OS at these registers:
 *
 *   +00h PM1 status     +02h PM1 enable     +04h PM1 control
 *   +08h PM timer: 24-bit counter at 3.579545 MHz, the clock UEFI firmware
 *        (OVMF) and Windows use for delays and to calibrate other timers
 *   +0Ch GPE0 status    +0Eh GPE0 enable    (general-purpose events: bit 2
 *        CPU hot-plug, dev_cpuhp.h)
 *
 * Writing PM1 control with SLP_EN and sleep type 0 (S5, soft off) powers the
 * machine off. SCI_EN reads as 1: the machine is always in ACPI mode (the
 * FADT has no SMI command port).
 *
 * The power button is ACPI's fixed-feature one (the FADT's PWR_BUTTON flag
 * is clear, so no DSDT device is needed): pm_power_button() - from any
 * thread: the control port's "shutdown", a service being stopped - sets
 * PWRBTN_STS (PM1 status bit 8) on the vCPU thread's next machine_poll();
 * while the OS has PWRBTN_EN set in PM1 enable, that raises the SCI (IRQ 9,
 * level, active high), until the OS writes the status bit back to clear it.
 * The OS then does what its power-button setting says (Windows: shut down;
 * Linux: logind/acpid power off, or a desktop's dialog first).
 * pm_shutdown(seconds) presses it and, if the guest has not switched itself
 * off within that time, switches the machine off as "poweroff" does.
 * pm_shutdown_later(seconds, press_in) presses it only press_in seconds
 * from now (when the guest agent took the shutdown: src/ctl/agent.c
 * agent_clean_shutdown()); pm_press_now() brings that press forward.
 */
#ifndef VSLOP_DEV_DEV_PM_H
#define VSLOP_DEV_DEV_PM_H
#include "core/base.h"
#include "core/snap_fmt.h"
#define PM_IO_DEFAULT 0xB000u   /* where the built-in BIOS and Linux boot place it */
extern uint16_t pm1_sts, pm1_en, pm1_cnt, gpe_sts, gpe_en;
extern volatile atom_t g_poweroff;
extern volatile atom_t pm_pwrbtn_presses;
uint16_t pm_base(void);
uint64_t pm_vns(void);
int pm_timer_quick(uint16_t port, int sz, uint32_t *v);   /* any thread: 1 = *v is the timer read at `port` */
void pm_pci_add(void);
void pm_enable_default(void);
void pm_gpe_raise(int bit);        /* CPU 0's thread, the lock held */
void pm_power_button(void);
void pm_poll(void);
int pm_shutdown(unsigned seconds);
int pm_shutdown_later(unsigned seconds, unsigned press_in);
void pm_press_now(void);
void snap_save_pm(SnapBuf *out);
int snap_load_pm(SnapRd *r, int apply);

#endif /* VSLOP_DEV_DEV_PM_H */
