/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ctl_disk.h - the hard disks of the running machine by name, and one of
 * them made larger while the guest runs: the control port's `disk list` and
 * `disk grow DISK SIZE` (docs/CONTROL_API.md), the VM window's Devices >
 * Grow disk and, through its control pipe, vslop-manager. Larger only,
 * never smaller. The image's side is disk/disk_grow.h; a disk attached or
 * detached is control.c.
 *
 * A disk's name (DISK): "hd" is the first hard disk (-hda, or the first
 * -drive), whatever its controller. Every disk also has the name of its
 * place: nvme0; virtio0 (hd's), virtio1-3 (-drive's, in order); ahci0-5
 * (the port); ide0-3 (channel * 2 + drive). CDs and floppies have none.
 *
 * Who can grow: NVMe (the Namespace Attribute Changed event) and
 * virtio-blk (a configuration change). Not SATA and IDE: ATA has no way to
 * say that a disk in use changed its size, and a changed IDENTIFY harms:
 * Linux's libata compares the sector count whenever it revalidates a
 * device (after a link reset or a suspend) and drops the disk when it
 * differs (ata_dev_revalidate(), "n_sectors mismatch").
 *
 * Requests and races. NVMe and virtio-blk run every request whole under
 * the device lock (LOCK()), so with the lock taken none is in flight but
 * one held for the host's drive, and then the machine is held (disk_hold):
 * refused. Requests the guest queued meanwhile wait for the lock and are
 * checked against the new size. The lock is kept over the image's change
 * and the device's: a reset, a detach, another grow and the CPUs' register
 * accesses come before or after, never between. A snapshot sets its busy
 * flag and then waits for the lock once, so either it is seen here
 * (refused) or the snapshot starts after the grow. A paused machine may grow a disk:
 * the event waits in the guest's memory. A power-off or a crash of vslop
 * in the middle leaves an image disk_grow_live() keeps whole.
 *
 * Attackers: a control client (it names the disk by the words above only,
 * never a file; SIZE is bounded by disk_resize_parse()) and the guest (it
 * gives nothing to this module; it can ignore the event, then it sees the
 * size at its next start).
 */
#ifndef VSLOP_CTL_CTL_DISK_H
#define VSLOP_CTL_CTL_DISK_H
#include "core/base.h"
#include "disk/drives.h"

#define CTL_DISKS_MAX (1 + DRIVE_MAX)
typedef struct {
    char id[12];         /* "hd", else its place's name ("virtio1") */
    char bus[8];         /* "nvme", "virtio", "ahci", "ide" */
    uint64_t bytes;      /* its size now */
    const char *why;     /* NULL: `disk grow` works on it; else why its controller cannot */
    const char *brief;   /* why in a few words (a menu), or NULL */
    char name[256];      /* the image's file name, no folder, control characters as '?' */
} CtlDiskInfo;

/* Any thread, the lock NOT held. ctl_disks(): the hard disks, at most max,
 * their count. ctl_disk_grow(): disk ID made SIZE (as -resize takes it:
 * MB, or with M, G, T); 1 = done, 0 = refused, the disk as it was; msg
 * says what or why. Waits for the image's flush. */
int ctl_disks(CtlDiskInfo *out, int max);
int ctl_disk_grow(const char *id, const char *size, char *msg, size_t msgn);

#endif /* VSLOP_CTL_CTL_DISK_H */
