/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_fw.h - external firmware (-bios) loading and its persistent variable
 * store (-bios-vars), for Secure Boot (docs/ROADMAP.md Stage 4b item 7).
 *
 * Included by vslop_core.h, right after guest_mem.h (fw_init() calls
 * gpa_fixed()) and cmos_mem_sizes() are available; fw_img/fw_mem/fw_size/
 * fw_flash_len themselves are declared earlier, next to ram_size/ram_high,
 * since the platform layers need them to size and map guest memory.
 *
 * A PC firmware image such as OVMF (UEFI) instead of the built-in BIOS. It
 * sits just below 4 GB, where the CPU's first instruction (FFFFFFF0h) is,
 * and its last 128 KB also appear at E0000h-FFFFFh, as on a PC.
 *
 * Without -bios-vars, an image with a variable store of its own gets a
 * flash chip over that store as below, kept in memory only (0.4.3): OVMF
 * detects flash, so its variables survive a guest reset, and are lost when
 * vslop exits (nothing is written; a read-only system OVMF.fd is fine).
 * Up to 0.4.2 the whole image was plain memory: OVMF found no flash and
 * kept its variables where a reset lost them - older OVMF builds hid that
 * by saving them to \NvVars on the guest's EFI partition, edk2 2024 and
 * later do not, and shim's fallback then looped (create the boot entry,
 * reset, entry gone). An image without a store is still all memory.
 *
 * -bios-vars FILE turns the image's variable store - its first firmware
 * volume, the one with EFI_SYSTEM_NV_DATA_FV_GUID - into a flash chip
 * (dev_pflash.h, the command set of QEMU's pflash_cfi01 that OVMF probes
 * for). The rest of the image stays memory. OVMF then writes its variables
 * through flash commands, and FILE holds the variable store and nothing
 * else - the same bytes as QEMU's OVMF_VARS.fd. Two ways to give it:
 *
 *   -bios OVMF.fd -bios-vars my.vars        one image with a variable store
 *       in it: the first run starts from the image's own store and creates
 *       my.vars; later runs use my.vars.
 *   -bios OVMF_CODE.fd -bios-vars my.vars   split images, as QEMU's
 *       -pflash pair: my.vars must exist; copy OVMF_VARS.fd (the one built
 *       with that CODE file) to it first. It goes right below the code.
 *   ... -bios-vars my.vars -bios-vars-from OVMF_VARS.ms.fd   either form:
 *       while my.vars does not exist, start from a copy of the template
 *       (read only; e.g. a store with Microsoft's Secure Boot keys) and
 *       create my.vars at once. Once my.vars exists the template is unused.
 *       For a VM manager that can only name files, not copy them.
 *
 * FILE is refused if it is not a variable store (no header, wrong GUID, or
 * a size other than the header says), or not the size of the image's own
 * store. Files from before this flash existed (the whole image, which OVMF
 * never wrote to) are refused too, with a note to delete them.
 *
 * Saving: the whole store is written to FILE (atomically, through
 * host_save_file()) a second after the guest stops writing, at the latest
 * ten seconds after its first unsaved write, and at exit. A hard kill loses
 * at most that. Snapshots carry the store (section FWV, snap_save_fwvars() below).
 */
#ifndef VSLOP_DEV_DEV_FW_H
#define VSLOP_DEV_DEV_FW_H
#include "core/base.h"
#include "core/snap_fmt.h"
#include "dev/dev_pflash.h"

#define FW_BASE (0x100000000ULL - fw_size)
extern const char *g_bios_vars;
extern const char *g_bios_vars_from;
extern uint8_t *fw_vars;
extern PFlash fw_flash;
extern uint64_t fw_vars_first, fw_vars_last;
extern int fw_vars_create;
extern int fw_vars_failed;
void fw_load(const char *path);
#ifdef SNAP_T_FWV   /* in vslop: the snapshot section (vslop_snap_dev.h) */
void snap_save_fwvars(SnapBuf *out);
int snap_load_fwvars(SnapRd *r, int apply);
#endif
void fw_init(void);
void fw_vars_poll(void);
void fw_vars_save(void);

#endif /* VSLOP_DEV_DEV_FW_H */
