/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vdi_diff.h - writing VirtualBox differencing images (VDI type 4) for
 * vslop's disk snapshots (disk_snap.h): make one, point one at another
 * parent, and merge one into its parent. disk_vdi.c reads and writes the
 * blocks while a VM runs; this is what the snapshot operations need with
 * the VM powered off.
 *
 * A new image has a VDI 1.1 header (size 190h, as VirtualBox writes it),
 * 1 MB blocks, no block allocated, and the block map right after the
 * header; its parent is named by UUID and the parent's modification UUID,
 * as VirtualBox names it. On a VDI parent VirtualBox can read the chain
 * (once the images are registered with it); on a raw parent only vslop can,
 * since a raw file has no UUID (vslop gives it one in snapshots.cfg).
 *
 * Merging (vdi_merge()) copies every block the child holds - data, and
 * blocks it marks as zeros (TRIM) - into the parent, in an order that keeps
 * both images whole at each step even if the host loses power: the data
 * goes first, into slots no block of the parent uses or into the parent's
 * own slot for that block (which the child shadows, so no reader sees it
 * change), then a flush; then the parent's allocated count, flush; then its
 * block map, flush; freed slots are punched out last. The child is not
 * changed; until the caller drops it, reading through the child gives what
 * it gave before, and merging again gives the same result.
 *
 * Every header and map value is checked (vdi_header()) before use.
 */
#ifndef VSLOP_DISK_VDI_DIFF_H
#define VSLOP_DISK_VDI_DIFF_H
#include "core/base.h"

#define VDI_DIFF_BLOCK (1u << 20)

/* A new random UUID (version 4, stored as a VDI header stores it). 1 = ok. */
int vdi_uuid_new(uint8_t u[16]);
/* A new differencing image at path (which must not exist) with this UUID,
 * for a disk of size bytes (rounded down to 512), on top of the image with
 * UUID parent_uuid whose modification UUID is parent_modify. Written whole
 * and flushed (host_save_file()). 1 = ok, else err says why. */
int vdi_create_diff(const char *path, uint64_t size, const uint8_t parent_uuid[16], const uint8_t parent_modify[16],
                    const uint8_t uuid[16], char *err, size_t errn);
/* The same as a dynamic image (VDI type 1, no parent, every block free =
 * zeros), for vslop clone's copies (disk_copy.h). */
#define VDI_MAX_BLOCKS (16u << 20)   /* 16 TB in 1 MB blocks */
int vdi_create_dynamic(const char *path, uint64_t size, const uint8_t uuid[16], char *err, size_t errn);
/* vslop -create NAME.vdi MB (both builds): 1 when name ends in .vdi (any
 * case), and vdi_create_blank() makes it - a dynamic VDI of mb MB (1 MB to
 * 16 TB) with a new UUID. Its file is a few hundred KB whatever the size:
 * the way to a growing disk on a drive without sparse files (exFAT, FAT32),
 * where a raw image of that size is written out in full. 1 = made. */
int vdi_is_name(const char *name);
int vdi_create_blank(const char *path, long long mb, char *err, size_t errn);
/* The UUID and modification UUID of an open VDI (what a child records). */
int vdi_ids(HostFile f, uint8_t uuid[16], uint8_t modify[16], uint64_t *size, char *err, size_t errn);
/* Point the open differencing image f at another parent, flushed. */
int vdi_relink(HostFile f, const uint8_t parent_uuid[16], const uint8_t parent_modify[16], char *err, size_t errn);
/* Bytes the parent's file may grow by when child is merged into it. */
int vdi_merge_need(HostFile child, HostFile parent, int parent_raw, uint64_t *bytes, char *err, size_t errn);
/* Merge the differencing image child into parent (a VDI, or raw when
 * parent_raw). 1 = done, flushed. */
int vdi_merge(HostFile child, HostFile parent, int parent_raw, char *err, size_t errn);

#endif /* VSLOP_DISK_VDI_DIFF_H */
