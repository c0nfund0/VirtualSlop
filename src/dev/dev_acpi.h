/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_acpi.h - ACPI tables, built by vslop at every reset.
 *
 * Included by vslop_core.h. Written only when the guest has APICs (g_apic).
 *
 *   FACS  firmware control (no S3/S4: just the required structure)
 *   DSDT  the device tree, in AML: PCI root bridge with its resources and
 *         interrupt routing, the ISA devices (keyboard, mouse, COM1, RTC,
 *         PIT), the CPUs, and the S5 (soft off) sleep type
 *   FADT  where the power-management registers are (dev_pm.h), SCI = IRQ 9,
 *         reset through port CF9h
 *   MADT  local APICs (one per CPU), the I/O APIC, ISA IRQ0 -> GSI 2, NMI
 *   TPM2  with -tpm: the TPM 2.0's CRB control area (dev_tpm.h); the DSDT
 *         then has the device \_SB.TPM_ (MSFT0101) too, and an SSDT gives
 *         it the physical presence / memory clear _DSM (src/dev/tpm_ppi.asl)
 *   SPCR  the serial console: COM1 (3F8h, IRQ 4, 115200 8N1). Windows'
 *         Emergency Management Services (bcdedit /ems on) find their port
 *         through it on UEFI machines; Linux can use it with "earlycon"
 *   RSDT, XSDT and the root pointer (RSDP, ACPI 2.0 form)
 *
 * The tables are built in one buffer with offsets for pointers; the list of
 * pointers and checksums says how to place it anywhere:
 *  - built-in BIOS: copied to E0000h (reserved in the memory map), the RSDP
 *    to F0F00h, where an OS searches for "RSD PTR ";
 *  - UEFI firmware (-bios): handed over through fw_cfg (dev_fwcfg.h) as the
 *    files etc/acpi/tables and etc/acpi/rsdp plus etc/table-loader, the
 *    commands QEMU's firmware interface uses to allocate, link and checksum
 *    them. The firmware then installs them for the OS.
 */
#ifndef VSLOP_DEV_DEV_ACPI_H
#define VSLOP_DEV_DEV_ACPI_H
#include "core/base.h"

#define ACPI_MAX  0x10000u   /* ... up to 64 KB */
extern uint8_t acpi_buf[ACPI_MAX];
extern uint32_t acpi_next;        /* "etc/acpi/rsdp" */

typedef struct { uint8_t in_rsdp; uint32_t off; uint8_t size; } AcpiPtr;
extern AcpiPtr acpi_ptrs[64];
extern int acpi_nptrs, acpi_nsums;
void acpi_build(void);
void acpi_fwcfg_files(void (*add)(const char *, const void *, uint32_t));
void acpi_tables_write(void);

#endif /* VSLOP_DEV_DEV_ACPI_H */
