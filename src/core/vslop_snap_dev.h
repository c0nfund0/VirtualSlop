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

/* ------------------------------------------------------------- I/O APIC */
#ifndef VSLOP_CORE_VSLOP_SNAP_DEV_H
#define VSLOP_CORE_VSLOP_SNAP_DEV_H
#include "core/base.h"
#include "core/snap_fmt.h"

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
