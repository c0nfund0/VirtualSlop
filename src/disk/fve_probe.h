/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * fve_probe.h - does a disk hold a Windows volume that uses BitLocker?
 * Read-only, for the manager's engine switch (docs/HCS_ENGINE.md
 * "Switching the engine of a Windows VM that uses BitLocker"): each engine
 * has its own virtual TPM, so Windows asks for the recovery key after a
 * switch.
 *
 * What is looked at: the partition table (MBR, with its extended chain,
 * or GPT behind a protective MBR; 512-byte or 4 KB logical sectors) and
 * the first sector of each partition, or of the whole disk when it has no
 * table. A BitLocker volume's boot sector has the OEM id "-FVE-FS-" at
 * byte 3 (Microsoft's FVE volume header; Windows Vista and later, and
 * BitLocker To Go). Nothing else is claimed: a volume found is one that
 * "uses BitLocker", whether its protector is the TPM or not.
 *
 * The disk is untrusted: every offset is checked against its size, at most
 * FVE_GPT_MAX GPT entries of 128..1024 bytes (a multiple of 8) and
 * FVE_EBR_MAX extended boot records are read, an EBR chain must move
 * forward, and nothing is allocated from a size the disk gives. The
 * caller's reader gives bytes of the virtual disk (raw, VDI, VHD, VHDX:
 * the manager's readers); this file opens nothing.
 */
#ifndef VSLOP_DISK_FVE_PROBE_H
#define VSLOP_DISK_FVE_PROBE_H
#include <stddef.h>
#include <stdint.h>

#define FVE_GPT_MAX 256
#define FVE_EBR_MAX 64

/* 1 = all n bytes of the virtual disk at off read */
typedef int (*FveRead)(void *ctx, uint64_t off, void *buf, uint32_t n);

enum { FVE_UNKNOWN = -1, FVE_NONE = 0, FVE_FOUND = 1 };

/* The disk of size bytes. FVE_FOUND (*found: how many volumes), FVE_NONE
 * (*volumes: how many were looked at), or FVE_UNKNOWN with why (a read
 * failed, the table is broken: never taken as "no BitLocker"). found and
 * volumes may be NULL. */
int fve_scan(FveRead rd, void *ctx, uint64_t size, int *found, int *volumes, char *why, size_t whyn);

/* 1 = the 512 bytes at p are a BitLocker volume's first sector */
int fve_is_bitlocker(const uint8_t *p);

#endif /* VSLOP_DISK_FVE_PROBE_H */
