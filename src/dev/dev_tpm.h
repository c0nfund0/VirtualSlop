/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_tpm.h - TPM 2.0 (Trusted Platform Module), CRB interface (-tpm FILE).
 *
 * Included by vslop_core.h. Windows 11 requires a TPM 2.0; UEFI firmware
 * (OVMF's Tcg2 driver), Windows (tpm.sys) and Linux (tpm_crb) find this one
 * through ACPI (dev_acpi.h: a TPM2 table, and a device MSFT0101 in the DSDT)
 * and talk to it through memory-mapped registers.
 *
 * Only the interface is vslop's own code. The TPM itself - every TPM 2.0
 * command, its keys and its non-volatile memory - is libtpms, the TCG
 * reference implementation as packaged by IBM/Stefan Berger (the library
 * QEMU's swtpm uses; https://github.com/stefanberger/libtpms). libtpms is
 * under the TCG/IBM BSD-style licence and uses OpenSSL 3 (Apache-2.0) for
 * cryptography; both are compatible with vslop's GPL-3.0-or-later (see
 * README.md, "Licences of linked libraries"). Without VSLOP_TPM this file adds no device and
 * -tpm says the build has none.
 *
 * Command Response Buffer interface (TCG PC Client Platform TPM Profile,
 * "PTP", section 6.5), locality 0 at FED40000h. Offsets in each 4 KB
 * locality page:
 *   00h LOC_STATE   bit 0 tpmEstablished (1: no dynamic launch), 1
 *                   locAssigned, 2-4 activeLocality, 7 tpmRegValidSts
 *   08h LOC_CTRL    write: 1 requestAccess, 2 relinquish, 4 seize,
 *                   8 resetEstablishmentBit
 *   0Ch LOC_STS     0 granted, 1 beenSeized
 *   30h INTF_ID     interface type/version CRB, 64-byte transfers, CRB only,
 *                   vendor 1014h (IBM, libtpms' manufacturer id), device 1
 *   40h CTRL_REQ    write: 1 cmdReady, 2 goIdle; reads 0 (the request is done
 *                   at once, and drivers wait for the bit to clear)
 *   44h CTRL_STS    0 tpmSts (fatal error), 1 tpmIdle
 *   48h CTRL_CANCEL (kept; a command always finishes)
 *   4Ch CTRL_START  (write 1: run the command in the buffer;
 *                   reads 1 until the response is there)
 *   50h INT_ENABLE  54h INT_STS: kept, no interrupts (drivers poll)
 *   58h CMD_SIZE    5Ch/60h CMD address  64h RSP_SIZE  68h RSP address:
 *                   the one buffer at 80h-FFFh, for command and response
 * Only locality 0 exists (INTF_ID CapLocality = 0); the other four pages
 * show LOC_STATE and read zero elsewhere.
 *
 * A command runs on a worker thread of its own, without the device lock
 * (SEC-006, review D23): RSA key generation (TPM2_CreatePrimary) takes up
 * to a second, and under the lock it stopped every other CPU and the
 * window. The write to CTRL_START copies the command and hands it over;
 * START reads 1 until the response is in the buffer (the CRB "command
 * still running" state every driver polls for). Rules in dev_tpm.c
 * ("The command worker"). Without a thread, in the START write as before.
 *
 * Physical presence interface (PPI 1.3, as QEMU gives OVMF): a 400h-byte
 * area at FED45000h, plain memory that the firmware, the ACPI _DSM
 * (src/dev/tpm_ppi.asl) and the OS share; OVMF finds it through the fw_cfg
 * file etc/tpm/config { le32 address, u8 TPM version 2, u8 PPI version
 * 1 (1.30) }. The OS asks for an operation (clear the TPM, change PCR
 * banks...) through _DSM, the firmware carries it out at the next boot,
 * with a confirmation prompt on its console where the operation needs
 * one. The area outlives a guest reset (that is the point) but not vslop.
 * Memory clear (MOR, the _DSM's second UUID): vslop zeroes all RAM at
 * every reset anyway (gpa_clear_all()), so the request is always met.
 *
 * Permanent state (seeds, NV indices, hierarchy settings: libtpms'
 * "permall" blob) lives in the -tpm FILE: read when vslop starts, written
 * whole (atomically, through the platform's host_save_file()) after
 * libtpms stores it - at most once a second (SEC-013: a guest looping NV
 * writes must not rewrite the file thousands of times), at once before a
 * snapshot is taken and at exit. If vslop itself crashes, the last second's
 * NV changes can be missing from the file. Volatile state is not kept: a
 * vslop restart or a guest reset is a TPM power cycle, as on a PC.
 *
 * -tpm-protect user (Windows): the file is encrypted for the Windows user
 * with DPAPI (src/dev/tpm_file.h has the format); decrypted once at the
 * start, before the sandbox, and encrypted at every write. A file in the
 * other form than asked for is converted at the start; one that cannot be
 * decrypted stops vslop (never a new, empty TPM in its place).
 *
 * Machine snapshots and saved states hold the TPM's permanent state too
 * (since 2026-12-27; SNAP_T_TPM1), and a load writes it back to the -tpm FILE:
 * loading one rolls back the TPM's counters with the rest of the machine.
 * With -tpm-protect user that copy is encrypted in the snapshot as in the
 * file (DPAPI, this Windows user, the VM's UUID), so a copied VM folder's
 * snapshots do not hand out the TPM's seeds; a snapshot that does not
 * open here is refused before anything changes. The rest of the snapshot
 * (the guest's RAM, the TPM's volatile state) is not encrypted
 * (docs/USAGE.md "Encrypting the TPM's state").
 */
#ifndef VSLOP_DEV_DEV_TPM_H
#define VSLOP_DEV_DEV_TPM_H
#include "core/base.h"
#include "core/snap_fmt.h"
#define TPM_MMIO_BASE 0xFED40000u
#define TPM_MMIO_SIZE 0x5000u          /* five localities; only 0 is implemented */
#define CRB_LOC_STATE   0x00
#define CRB_LOC_CTRL    0x08
#define CRB_LOC_STS     0x0C
#define CRB_INTF_ID     0x30
#define CRB_CTRL_REQ    0x40
#define CRB_CTRL_STS    0x44
#define CRB_CTRL_START  0x4C
#define CRB_CMD_SIZE    0x58
#define CRB_CMD_LADDR   0x5C
#define CRB_CMD_HADDR   0x60
#define CRB_RSP_SIZE    0x64
#define CRB_RSP_ADDR    0x68
#define CRB_DATA        0x80
#define CRB_DATA_SIZE   (0x1000u - CRB_DATA)
#define TPM_CTRL_AREA   (TPM_MMIO_BASE + CRB_CTRL_REQ)   /* for the ACPI TPM2 table */
extern const char *g_tpm_path;
extern int g_tpm_none;      /* -tpm none: no TPM, not even the default one */
extern int g_tpm;
/* The default TPM (machine_open_disks()): with -bios and -hda but no -tpm,
 * the state goes in DISK.tpm (win11.img.tpm, DEV.vbox.tpm). why_not: the
 * reason there is none (a read-only or -vbox-snapshot disk), said in a
 * note; NULL: use it. A build without libtpms says so once and goes on. */
void tpm_default(const char *disk, const char *why_not);
#ifdef VSLOP_TPM
#include <libtpms/tpm_library.h>
#include <libtpms/tpm_error.h>
#include <libtpms/tpm_memory.h>
#include <libtpms/tpm_nvfilename.h>
void tpm_fwcfg_files(void (*add)(const char *, const void *, uint32_t));
void tpm_reset(void);
void tpm_register(void);
#else  /* built without libtpms */
void tpm_reset(void);
void tpm_fwcfg_files(void (*add)(const char *, const void *, uint32_t));
void tpm_register(void);
#endif
/* The state file: at most once a second machine_poll() hands a copy to
 * the TPM's writer thread, which writes it off the device lock and apart
 * from the command worker (a slow write never holds up a command) (again in 5 s
 * after a failed write, a full host drive); at exit (machine_save_state())
 * whatever is pending is written at once. */
void tpm_state_poll(void);
void tpm_state_save(void);
/* control port stat, lock held: commands, the slowest (and how long it
 * was queued), a command or write under way now, the state file writes */
void tpm_stat(char *out, size_t n);
void snap_save_tpm(SnapBuf *out);
int snap_load_tpm(SnapRd *r, int apply);    /* SNAP_T_TPM: no TPM, or an older vslop's (a hash of the permanent state) */
int snap_load_tpm1(SnapRd *r, int apply);
/* A snapshot file was written (snap_save_ex()): with a TPM it holds the
 * TPM's permanent state, so it is made this user's only, as the -tpm FILE
 * is (Windows: the folder's access list until now; POSIX: nothing to do,
 * host_save_file() made it 0600, and the sandbox has no chmod). */
void tpm_snap_saved(const char *path);   /* SNAP_T_TPM1: with the permanent state (dev_tpm.c has the layout) */

#endif /* VSLOP_DEV_DEV_TPM_H */
