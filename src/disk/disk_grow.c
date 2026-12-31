/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_grow.c - TEMPORARY, raw images only: see disk_grow.h. */
#include "disk/disk_grow.h"
#include "disk/disk_resize.h"
#include "disk/disk_snap.h"

int disk_grow_live(Disk *d, uint64_t bytes, char *err, size_t errn)
{
    if (!d->present || d->ro) return snprintf(err, errn, "the disk cannot be written"), 0;
    if (d->vdi || d->vhd || d->vhdx) return snprintf(err, errn, "only raw images grow while the VM runs yet"), 0;
    if (bytes > DRS_MAX_BYTES || bytes & ((1u << 20) - 1)) return snprintf(err, errn, "the size must be whole MB, at most 16 TB"), 0;
    if (bytes / 512 <= d->nsec) return snprintf(err, errn, "disks are made larger, never smaller"), 0;
    if (d->path && dsnap_near_frozen(d->path)) return snprintf(err, errn, "the disk has snapshots"), 0;
    uint64_t was = host_size(d->h);
    if (!host_truncate(d->h, d->off + bytes) || !host_flush(d->h)) {
        host_io_error();
        host_truncate(d->h, was);
        host_io_error();
        return snprintf(err, errn, "the image file cannot be made longer (host drive full?)"), 0;
    }
    d->nsec = bytes / 512;
    d->fsize = host_size(d->h);
    return 1;
}
