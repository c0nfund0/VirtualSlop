/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vslop_snap_dev.h - snapshot sections for the device modules after
 * Stage 2 (Stage V, third increment, 2026-12-18): I/O APIC, PCI
 * configuration space, power management, fw_cfg, the built-in BIOS's own
 * video/mouse state, VGA (registers and framebuffer), disk identities,
 * IDE, AHCI, xHCI with the USB tablet and keyboard, e1000e, virtio-gpu,
 * virtio-fs and the TPM. Included by vslop_snap.h.
 *
 * Every loader takes `apply`: 0 parses and checks only (snap_apply()'s
 * first pass, so a bad or mismatched file is refused before anything in
 * the running machine changes), 1 also writes the state. A loader that
 * refuses says why in snap_err.
 *
 * What is refused rather than saved (snap_dev_check(), at save time):
 *  - a disk command in flight (IDE PIO/DMA transfer, AHCI commands issued):
 *    they finish within microseconds, so pausing again a moment later works;
 *  - a virtio-fs share whose guest driver is active: its FUSE session holds
 *    host file handles that cannot be written to a file;
 *  - a virtio-net card with its driver started (-net user,model=virtio):
 *    not saved yet.
 * What is saved but cannot come back (the guest sees a short outage):
 *  - the NAT's open connections (-net user): dropped on load, with a note;
 *  - disk contents: not in the snapshot (docs/ROADMAP.md Stage V "Disks").
 *    The snapshot records each disk's size and refuses a different one; a
 *    disk written after the snapshot is NOT rolled back - load a snapshot
 *    only onto disks that have not been written since, or onto none.
 */
#ifndef VSLOP_CORE_VSLOP_SNAP_DEV_H
#define VSLOP_CORE_VSLOP_SNAP_DEV_H
#include "core/base.h"
#include "core/vslop_snap.h"

extern char snap_err[256];
int snap_fail(const char *fmt, ...);

#define SNAP_T_IOA  SNAP_TAG4('I', 'O', 'A', '0')
#define SNAP_T_PCI  SNAP_TAG4('P', 'C', 'I', '0')
#define SNAP_T_PM   SNAP_TAG4('P', 'M', '_', '0')
#define SNAP_T_FWC  SNAP_TAG4('F', 'W', 'C', '0')
#define SNAP_T_BIOS SNAP_TAG4('B', 'I', 'O', '0')
#define SNAP_T_VGA  SNAP_TAG4('V', 'G', 'A', '0')
#define SNAP_T_DISK SNAP_TAG4('D', 'S', 'K', '0')
#define SNAP_T_ATA  SNAP_TAG4('A', 'T', 'A', '0')
#define SNAP_T_AHCI SNAP_TAG4('A', 'H', 'C', '0')
#define SNAP_T_XHCI SNAP_TAG4('X', 'H', 'C', '0')
#define SNAP_T_E1K  SNAP_TAG4('E', '1', 'K', '0')
#define SNAP_T_VGPU SNAP_TAG4('V', 'G', 'P', '0')
#define SNAP_T_VFS  SNAP_TAG4('V', 'F', 'S', '0')
#define SNAP_T_TPM  SNAP_TAG4('T', 'P', 'M', '0')
int snap_load_ioapic(SnapRd *r, int apply);
int snap_load_pci(SnapRd *r, int apply);
int snap_load_pm(SnapRd *r, int apply);
int snap_load_fwcfg(SnapRd *r, int apply);
int snap_load_bios(SnapRd *r, int apply);
int snap_load_vga(SnapRd *r, int apply);
int snap_load_disks(SnapRd *r, int apply);
int snap_load_ata(SnapRd *r, int apply);
int snap_load_ahci(SnapRd *r, int apply);
int snap_load_xhci(SnapRd *r, int apply);
int snap_load_e1k(SnapRd *r, int apply);
int snap_load_vgpu(SnapRd *r, int apply);
int snap_load_vfs(SnapRd *r, int apply);
int snap_load_tpm(SnapRd *r, int apply);
int snap_dev_check(void);
void snap_dev_save_all(SnapBuf *b);
void snap_dev_finish(void);

#endif /* VSLOP_CORE_VSLOP_SNAP_DEV_H */
