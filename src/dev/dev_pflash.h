/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_pflash.h - the UEFI variable store as a CFI flash chip (-bios-vars).
 *
 * OVMF keeps its UEFI variables (boot entries, Secure Boot keys) in the
 * lowest part of its firmware image, the "varstore" firmware volume. On
 * QEMU that part is a flash chip (QEMU's pflash_cfi01, Intel command set),
 * and OVMF's QemuFlashFvbServicesRuntimeDxe only writes variables there if
 * the chip answers flash commands; on plain memory it keeps them in RAM
 * and they are gone at the next start. This file is that chip: a pure
 * state machine over a byte buffer, no host or hypervisor calls, so the
 * unit test and the fuzz target (tests/test_fw_vars.c,
 * tests/fuzz/fuzz_pflash.c) run it as it is. dev_fw.h puts it on the
 * memory bus and saves the buffer to the -bios-vars file.
 *
 * What OVMF does with it (OvmfPkg/QemuFlashFvbServicesRuntimeDxe/QemuFlash.c):
 *   detection: at a byte that is not 00h/50h/70h, write 50h (clear status)
 *     and read: flash returns the array byte again (RAM would return 50h);
 *     then write 70h (read status) and read: flash returns status 00h,
 *     then write FFh (read array).
 *   write:     per byte, 10h (program) then the byte; FFh at the end.
 *   erase:     20h then D0h at the block's start; status is read back.
 * Reads in array mode return the bytes; any write is a command. Only
 * what OVMF and a CFI query need is here, as QEMU's model does:
 *   00h/FFh/F0h read array, 10h/40h program, 20h/28h + D0h block erase,
 *   50h clear status, 60h + 01h/D0h/2Fh lock bits (accepted, no effect),
 *   70h read status, 90h read identifier, 98h CFI query.
 * Programming stores the value as QEMU does, not AND-ing it the way real
 * flash cells work: OVMF always writes old & new itself.
 *
 * Hostile guest: every access is clipped to the buffer (offsets come from
 * the bus range check, and again here), access sizes are 1..8, unknown
 * commands go back to array mode. Nothing returns host addresses.
 */
#ifndef VSLOP_DEV_DEV_PFLASH_H
#define VSLOP_DEV_DEV_PFLASH_H
#include "core/base.h"
#define PFLASH_BLOCK 4096u   /* OVMF's PcdOvmfFirmwareBlockSize; erase unit */

typedef struct {
    uint8_t *mem;        /* the varstore bytes, len of them */
    uint32_t len;        /* a multiple of PFLASH_BLOCK */
    uint8_t cmd;         /* last command: decides what reads return */
    uint8_t wcycle;      /* 1 = the command waits for its second write */
    uint8_t status;      /* status register: 80h ready, 10h/20h errors */
    uint32_t writes;     /* bytes programmed or erased since pflash_take_dirty() */
} PFlash;
void pflash_init(PFlash *f, uint8_t *mem, uint32_t len);
void pflash_reset(PFlash *f);
uint64_t pflash_read(PFlash *f, uint32_t off, int size);
void pflash_write(PFlash *f, uint32_t off, int size, uint64_t val);
uint32_t pflash_take_dirty(PFlash *f);
/* Read-array mode: every read returns the buffer's bytes, so the platform
 * may map the buffer read-only instead of taking an exit per read
 * (dev_fw.h, "ROMD"). Any other mode answers reads with registers. */
static inline int pflash_array_mode(const PFlash *f) { return f->cmd == 0xFF || f->cmd == 0x00; }

#endif /* VSLOP_DEV_DEV_PFLASH_H */
