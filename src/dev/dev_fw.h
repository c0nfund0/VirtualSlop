/* SPDX-License-Identifier: GPL-2.0-or-later */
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
 * Without -bios-vars the whole image is writable memory, as it always was:
 * OVMF finds no flash and keeps its UEFI variables in RAM, so they last
 * until vslop exits. Every existing setup (the Windows 11 and Ubuntu test
 * guests, the tests that share a read-only system OVMF.fd) runs this way,
 * unchanged.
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
 *
 * FILE is refused if it is not a variable store (no header, wrong GUID, or
 * a size other than the header says), or not the size of the image's own
 * store. Files from before this flash existed (the whole image, which OVMF
 * never wrote to) are refused too, with a note to delete them.
 *
 * Saving: the whole store is written to FILE (atomically, through
 * host_save_file()) a second after the guest stops writing, at the latest
 * ten seconds after its first unsaved write, and at exit. A hard kill loses
 * at most that. Snapshots (vslop_snap.h) do not carry the store yet.
 */
#ifndef VSLOP_DEV_DEV_FW_H
#define VSLOP_DEV_DEV_FW_H
#include "core/base.h"
#include "dev/dev_pflash.h"

#define FW_BASE (0x100000000ULL - fw_size)
extern const char *g_bios_vars;
extern uint8_t *fw_vars;
extern PFlash fw_flash;
extern uint64_t fw_vars_first, fw_vars_last;
extern int fw_vars_create;
extern int fw_vars_failed;
void fw_load(const char *path);
void fw_init(void);
void fw_vars_poll(void);
void fw_vars_save(void);

#endif /* VSLOP_DEV_DEV_FW_H */
