/* SPDX-License-Identifier: GPL-3.0-or-later */
/* "bundled:NAME": the UEFI firmware that comes with vslop.
 *
 * vm.cfg's `bios` and `bios-vars-from` (and -bios, -bios-vars-from) may name
 * one of the firmware files shipped next to vslop (the Windows zip) or in
 * its firmware/ folder (the Linux tarball) as bundled:NAME instead of a
 * path. A VM made that way follows vslop: unpacking a new version into a
 * new folder and deleting the old one no longer leaves every UEFI VM
 * pointing at a firmware file that is gone (owner, 2026-12-26). OVMF keeps
 * its variable store's layout, so an existing store (efivars.fd) works with
 * the newer code. Only the names below are accepted - never a path - so the
 * word cannot reach outside vslop's own folder.
 *
 * Shared by src/core/options.c (vslop) and src/manager_core.h (the manager
 * reads bundled:NAME as the file next to itself and writes any bundled
 * firmware path back as bundled:NAME). No host calls. */
#ifndef VSLOP_CORE_FW_BUNDLED_H
#define VSLOP_CORE_FW_BUNDLED_H
#include <stdint.h>
#include <string.h>

#define FW_BUNDLED_PREFIX "bundled:"
#define FW_BUNDLED_NAMES "OVMF.fd, OVMF_CODE.fd, OVMF_VARS.fd, OVMF_VARS_4M.ms.fd"

/* 1 if name is one of the firmware files vslop ships (case as shipped) */
static inline int fw_bundled_name(const char *name)
{
    static const char *const n[] = { "OVMF.fd", "OVMF_CODE.fd", "OVMF_VARS.fd", "OVMF_VARS_4M.ms.fd", NULL };
    for (int i = 0; n[i]; i++) if (!strcmp(name, n[i])) return 1;
    return 0;
}

/* v starts with bundled: - the name after it (checked or not), else NULL */
static inline const char *fw_bundled_of(const char *v)
{
    size_t l = sizeof FW_BUNDLED_PREFIX - 1;
    return v && !strncmp(v, FW_BUNDLED_PREFIX, l) ? v + l : NULL;
}

/* The size of the UEFI variable store (an EFI_SYSTEM_NV_DATA firmware
 * volume, fff12b8d-7696-4c8b-a985-2747075b4f50) at the start of a firmware
 * file of file_size bytes, from its first hn bytes (at least 64 needed), or
 * 0 if it does not start with one. A store shorter than the file is a
 * one-image firmware (OVMF.fd) whose store can become -bios-vars' FILE; one
 * as long as the file is a store alone (OVMF_VARS.fd). The length comes
 * from the file: checked against the file's size and the 4 KB erase unit
 * (dev_pflash.h's PFLASH_BLOCK). Used by dev_fw.c and the manager. */
static inline uint32_t fw_store_len(const unsigned char *p, size_t hn, unsigned long long file_size)
{
    static const unsigned char nv_guid[16] = {
        0x8D, 0x2B, 0xF1, 0xFF, 0x96, 0x76, 0x8B, 0x4C, 0xA9, 0x85, 0x27, 0x47, 0x07, 0x5B, 0x4F, 0x50 };
    if (hn < 64 || file_size < 64 || memcmp(p + 16, nv_guid, 16) || memcmp(p + 40, "_FVH", 4)) return 0;
    unsigned long long len = 0;
    for (int i = 7; i >= 0; i--) len = (len << 8) | p[32 + i];
    if (len < 4096 || len > file_size || len % 4096 || len > 0xFFFFFFFFull) return 0;
    return (uint32_t)len;
}
#endif
