/* SPDX-License-Identifier: GPL-3.0-or-later */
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
 *    host file handles that cannot be written to a file.
 * What is saved but cannot come back (the guest sees a short outage):
 *  - the NAT's open connections (-net user): dropped on load, with a note;
 *  - disk contents: not in the snapshot (docs/ROADMAP.md Stage V "Disks").
 *    The snapshot records each disk's size and refuses a different one; a
 *    disk written after the snapshot is NOT rolled back - load a snapshot
 *    only onto disks that have not been written since, or onto none.
 */

/* ------------------------------------------ the built-in BIOS's own state
 * Text-mode CRTC, the video mode and DAC INT 10h set, the INT 33h mouse
 * handler and the CD boot (El Torito) emulation - what a DOS guest leans
 * on. The mouse packets waiting are dropped (host input, not guest state). */
#ifndef VSLOP_CORE_VSLOP_SNAP_DEV_H
#define VSLOP_CORE_VSLOP_SNAP_DEV_H
#include "core/base.h"
#include "core/snap_fmt.h"

int snap_load_bios(SnapRd *r, int apply);
int snap_dev_check(void);
int snap_dev_lasting(void);     /* snap_dev_check()'s refusals that last (snapshot check) */
/* Load time, before the apply pass takes the machine lock (see
 * vslop_snap_dev.c): host-threaded devices must be quiesced first. */
int snap_dev_quiesce(char *why, size_t whyn);
extern volatile int g_snap_quiesce_calls;   /* tests: how often the load path quiesced */

/* The device sections (after Stage 2's, which vslop_snap.c writes itself):
 * one row per device, in file order. A new device adds a row and a tag
 * in snap_fmt.h. needed: NULL = every snapshot has the section; else the
 * section is optional (newer than the format) and needed() says why a
 * snapshot without it cannot load on this machine (NULL: it can). */
typedef struct SnapSect {
    uint32_t tag;
    void (*save)(SnapBuf *b);
    int (*load)(SnapRd *r, int apply);
    const char *(*needed)(void);
} SnapSect;
extern const SnapSect snap_sects[];
extern const int snap_nsects;
int snap_sect_find(uint32_t tag);    /* its index, -1 if not a device section */
void snap_dev_save_all(SnapBuf *b);  /* every row's save, in order */
/* After a load's sections: seen has bit k for snap_sects[k]. 0 (snap_err
 * set) = a required section is missing (optional 0), or an optional one
 * this machine needs (optional 1). */
int snap_dev_complete(uint32_t seen, int optional);
/* "Incomplete": with a section this vslop did not know in the file (the
 * last load's, snap_apply_core()), said as a newer vslop's in the place
 * of one this vslop needs (as TPM1 is TPM0's, VGP1 VGP0's) */
int snap_fail_missing(void);
void snap_dev_finish(void);
extern int snap_net_dropped;

#endif /* VSLOP_CORE_VSLOP_SNAP_DEV_H */
