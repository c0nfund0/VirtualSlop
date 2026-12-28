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
 *
 * ROMD, as QEMU's pflash_cfi01: while the chip is in read-array mode the
 * store's bytes (fw_vars, page-aligned, whole pages) are mapped into the
 * guest READ-ONLY at FW_BASE (hv_map_ram() with HV_MAP_READONLY, mapping
 * FW_FLASH_MAP_ID), so OVMF's scans of the store cost no exit (they were
 * hundreds of thousands of exits per boot). Writes still exit - a KVM
 * read-only slot gives KVM_EXIT_MMIO, a WHP read-only range a memory access
 * exit - and go to the command state machine as before; the guest can
 * change fw_vars only through it. A write that leaves array mode (status,
 * identifier, CFI query, a program or erase sequence) removes the mapping
 * before its exit returns, so that CPU's next read exits and sees the
 * register; the first read that exits in array mode again maps it again
 * (lazily: a run of byte programs costs one unmap and one map, not two per
 * byte). Programmed bytes land in fw_vars itself, so the mapped view is
 * always current. Reset maps it (array mode); a snapshot load maps it or
 * not as the loaded mode says. If the platform cannot map read-only (KVM
 * without KVM_CAP_READONLY_MEM), one line says so and every access exits,
 * as before.
 * Race, accepted as QEMU accepts it: while CPU A's command write is being
 * handled, CPU B may still read the array through the mapping until the
 * unmap is done, where real flash would already answer with status. OVMF
 * serialises its flash accesses (one FVB call at a time, under its own
 * lock), so it never reads the chip on one CPU while commanding it on
 * another; a guest that does only sees array bytes instead of a status
 * register, never host memory or a write that bypasses the state machine.
 */
#ifndef VSLOP_DEV_DEV_FW_H
#define VSLOP_DEV_DEV_FW_H
#include "core/base.h"
#include "core/snap_fmt.h"
#include "dev/dev_pflash.h"

#define FW_BASE (0x100000000ULL - fw_size)
#define FW_FLASH_MAP_ID 1   /* hv_map_ram() mapping number (dev_vga.h has 0) */
extern const char *g_bios_vars;
extern const char *g_bios_vars_from;
extern uint8_t *fw_vars;
extern PFlash fw_flash;
extern int fw_flash_mapped, fw_flash_romd_off;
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
