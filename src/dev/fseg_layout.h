/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * fseg_layout.h - where the built-in BIOS and Linux direct boot (-kernel)
 * put things in the F segment (F0000h-FFFFFh, reserved in the E820 map
 * together with the ACPI area at E0000h). Header-only: addresses and sizes,
 * shared by the modules that write there, so no two of them overlap.
 *
 *   F0100h-F08FFh  256 interrupt stubs, 8 bytes each      (machine.c)
 *   F0A00h-F0C00h  small BIOS data: iret stubs, floppy and
 *                  fixed-disk parameter tables             (machine.c)
 *   F0C00h-F0DFFh  BIOS fast path (BIOS_FAST[])           (machine.c)
 *   F0E00h-F0E0Fh  MP floating pointer                     (dev_ioapic.c)
 *   F0F00h-F0F23h  ACPI RSDP (ACPI 2.0, 36 bytes)          (dev_acpi.c)
 *   F1000h-F1017h  SMBIOS 3.0 entry point                  (dev_smbios.c)
 *   F1020h-F103Eh  SMBIOS 2.1 entry point                  (dev_smbios.c)
 *   F2000h-F3FFFh  SMBIOS structures                       (dev_smbios.c)
 *   F4000h-F47FFh  MP configuration table                  (dev_ioapic.c)
 *   F4800h-F4BFFh  PCI IRQ routing table "$PIR" (-noapic)  (dev_pci.c)
 *
 * The MP configuration table grows with the CPU count (MP_TABLE_SIZE), so
 * it has its own area, big enough for MP_MAX_CPUS; only its 16-byte
 * floating pointer has to sit at a fixed, 16-byte-aligned spot in this
 * segment, where operating systems scan for "_MP_".
 */
#ifndef VSLOP_DEV_FSEG_LAYOUT_H
#define VSLOP_DEV_FSEG_LAYOUT_H

#define FSEG_BIOS_FAST      0xF0C00u
#define FSEG_BIOS_FAST_MAX  0x200u
#define FSEG_MP_FP          0xF0E00u   /* 16 bytes */
#define FSEG_ACPI_RSDP      0xF0F00u   /* 36 bytes */
#define FSEG_SMB_EP3        0xF1000u   /* 24 bytes */
#define FSEG_SMB_EP21       0xF1020u   /* 31 bytes */
#define FSEG_SMB_TABLE      0xF2000u
#define FSEG_SMB_TABLE_MAX  0x2000u
#define FSEG_MP_TABLE       0xF4000u
#define FSEG_MP_TABLE_MAX   0x800u
#define FSEG_PIR            0xF4800u   /* 32 + 16 per slot: at most 32 slots */
#define FSEG_PIR_MAX        0x400u

/* MP configuration table: 44-byte header; 20 bytes per processor; two bus
 * entries, the I/O APIC, 16 I/O interrupt entries (ExtINT + 15 ISA IRQs)
 * and two local interrupt entries, 8 bytes each. */
#define MP_MAX_CPUS         64         /* the -smp limit of both platform files */
#define MP_TABLE_SIZE(ncpu) (44u + 20u * (ncpu) + 8u * (2u + 1u + 16u + 2u))

#if MP_TABLE_SIZE(MP_MAX_CPUS) > FSEG_MP_TABLE_MAX
#error "the MP table area is too small for MP_MAX_CPUS"
#endif
#if FSEG_BIOS_FAST + FSEG_BIOS_FAST_MAX > FSEG_MP_FP || FSEG_MP_FP + 16 > FSEG_ACPI_RSDP || \
    FSEG_ACPI_RSDP + 36 > FSEG_SMB_EP3 || FSEG_SMB_EP3 + 24 > FSEG_SMB_EP21 || \
    FSEG_SMB_EP21 + 31 > FSEG_SMB_TABLE || FSEG_SMB_TABLE + FSEG_SMB_TABLE_MAX > FSEG_MP_TABLE || \
    FSEG_MP_TABLE + FSEG_MP_TABLE_MAX > FSEG_PIR || FSEG_PIR + FSEG_PIR_MAX > 0xFFFF0u
#error "F segment areas overlap"
#endif

#endif /* VSLOP_DEV_FSEG_LAYOUT_H */
