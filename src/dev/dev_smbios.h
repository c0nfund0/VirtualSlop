/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_smbios.h - SMBIOS (DMI) tables: what the machine is, for the OS.
 *
 * Included by vslop_core.h (before dev_fwcfg.h). Built at every reset from
 * the machine's configuration: RAM, CPU count, the -uuid option.
 *
 *   type 0    BIOS information - built-in BIOS only; a UEFI firmware (OVMF)
 *             adds its own when the tables have none
 *   type 1    system: manufacturer, product, serial, UUID (-uuid; all
 *             zeros = "not set", as on QEMU without -uuid)
 *   type 3    chassis
 *   type 4    one processor package with -smp cores, one thread each
 *             (the same topology as CPUID: cpu_topo.h)
 *   type 16   the physical memory array
 *   type 17   memory devices: one "DIMM" per 16 GB of RAM, as QEMU does;
 *             bigger DIMMs past 64 of them (1 TB), so the table stays small
 *   type 19   where RAM is: below 4 GB, and from 4 GB up
 *   type 32   boot status; type 127 the end
 *
 * Windows reads 16/17/19 for "installed memory" (its setup logged "Failed
 * to compute installed memory" without them) and type 1 for the machine's
 * identity.
 *
 * Handed over two ways:
 *  - UEFI firmware (-bios): fw_cfg files etc/smbios/smbios-tables (the
 *    structures) and etc/smbios/smbios-anchor (an SMBIOS 3.0 entry point,
 *    24 bytes, whose table size must equal the tables file's size; OVMF's
 *    SmbiosPlatformDxe checks that and installs the structures).
 *  - Built-in BIOS and Linux direct boot: the structures at SMB_TABLE and
 *    both a 3.0 ("_SM3_") and a 2.1 ("_SM_") entry point in the F segment,
 *    where an OS without UEFI searches (16-byte aligned, F0000h-FFFFFh).
 *
 * Not done: type 0's ROM details for -bios (OVMF's), processor ID/speeds
 * from the host CPU (the machine makes no CPUID calls; the ID is zero),
 * types 2 (baseboard), 11 (OEM strings) and 41 (onboard devices).
 *
 * The builder (smbios_build) uses only its arguments, so tests/test_smbios.c
 * drives it without the machine (SMBIOS_STANDALONE).
 */
#ifndef VSLOP_DEV_DEV_SMBIOS_H
#define VSLOP_DEV_DEV_SMBIOS_H
#include "core/base.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint64_t ram_low;        /* bytes of RAM from address 0 */
    uint64_t ram_high;       /* bytes of RAM from ram_high_base */
    uint64_t ram_high_base;
    int ncpu;
    uint8_t uuid[16];        /* in text order: 00112233-4455-6677-8899-aabbccddeeff */
    int bios_info;           /* add type 0 (the built-in BIOS) */
} SmbiosConfig;

#define SMB_DIMM_MAX (16ull << 30)    /* bytes per type 17 device ... */
#define SMB_DIMMS 64                  /* ... doubled until at most this many */
void smb_uuid_text(const uint8_t u[16], char out[37]);
int smbios_uuid_parse(const char *s, uint8_t u[16]);
uint32_t smbios_build(const SmbiosConfig *c, uint8_t *buf, uint32_t cap, uint16_t *count, uint16_t *maxsize);
void smbios_ep3(uint8_t e[24], uint32_t len, uint64_t addr);
void smbios_ep21(uint8_t e[31], uint32_t len, uint32_t addr, uint16_t count, uint16_t maxsize);
#ifndef SMBIOS_STANDALONE
extern uint8_t g_uuid[16];
void smbios_fwcfg_files(void (*add)(const char *, const void *, uint32_t));
void smbios_tables_write(void);
#endif

#endif /* VSLOP_DEV_DEV_SMBIOS_H */
