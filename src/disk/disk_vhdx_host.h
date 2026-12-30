/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk_vhdx_host.h - a VHDX image as a vslop disk (bios_disk.h's Disk):
 * the format (disk/disk_vhdx.h) on d->h, the way disk/disk_vhd.h puts a
 * VHD there. disk_open() tries vdi_open(), then vhdx_attach(), then
 * vhd_attach(), then takes the file as raw; drive_hot_open() the last
 * three. The format is taken from the bytes ("vhdxfile"), never the name.
 *
 * A differencing VHDX is the top of a chain (disk_chain.h).
 * Refused with a message: a VHDX vslop cannot read (damaged, a newer
 * format), a differencing VHDX whose parent is not found or not allowed, one with
 * 4096-byte logical sectors (vslop's disk controllers - IDE, AHCI,
 * virtio-blk, NVMe - show 512-byte sectors, and the guest's partitions are
 * laid out in 4 KB ones: such a disk runs with the HCS engine), one used as
 * a CD. A file with a log to replay that can only be read is read with
 * the replay held in memory (disk_vhdx.h). -resize of a VHDX is refused
 * where a VHD's is (vhd_file_is() knows both).
 *
 * vslop does not close its disks at exit (the process ends): disk_vhdx.c
 * leaves no valid log entry between writes, so that is safe; a hot-plug
 * detach closes it cleanly (vhdx_detach()).
 */
#ifndef VSLOP_DISK_DISK_VHDX_HOST_H
#define VSLOP_DISK_DISK_VHDX_HOST_H
#include "core/base.h"
#include "bios/bios_disk.h"

/* (defined in disk_chain.c) d->h open, d->ro and d->ssz set, path its
 * name (a differencing VHDX's parents are found from it: disk_chain.h):
 * -1 refused (err), 0 not a VHDX, 1 d is the VHDX (d->vhdx, d->nsec). */
int vhdx_attach(Disk *d, const char *path, char *err, size_t errn);
int vhdx_rw(Disk *d, uint64_t off, uint8_t *buf, uint32_t n, int wr);
/* d->h was replaced (disk_reopen()) */
void vhdx_rebind(Disk *d);
/* d->vhdx closed (log emptied) and freed; d->h left to the caller */
void vhdx_detach(Disk *d);

/* vslop -create NAME.vhdx MB, vslop clone's ".vhdx" copies: 1 when name
 * ends in .vhdx (any case). */
int vhdx_is_name(const char *name);
/* A new, empty dynamic VHDX of size bytes at path (refused when it exists),
 * written whole by host_save_file(). 1 = made, else err. */
int vhdx_create_file(const char *path, uint64_t size, char *err, size_t errn);

#endif /* VSLOP_DISK_DISK_VHDX_HOST_H */
