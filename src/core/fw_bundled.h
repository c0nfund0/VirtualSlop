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
#endif
