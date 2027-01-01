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
 * Combining (vdi_combine(), 0.7: `vslop -snapshot VM combine`) reads a
 * whole chain - the current image, its parents, the base - as the VM reads
 * it and writes what shows through into one new image (raw, or a dynamic
 * VDI), without changing any image of the chain.
 *
 * Progress (0.7): vdi_merge() and vdi_combine() count the bytes of the
 * source images' data blocks they have read (VdiProg); the caller adds up
 * the total first (vdi_data_bytes(), vdi_chain_need()), so the count ends
 * at exactly the total.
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
/* The same with a given modification UUID too: a combined image that takes
 * a VDI base's place keeps both, so the images built on that base still
 * fit it until they are deleted (disk_snap_ops.c, combine). */
int vdi_create_dynamic_ids(const char *path, uint64_t size, const uint8_t uuid[16], const uint8_t modify[16], char *err, size_t errn);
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
/* Progress: done grows by the bytes of each data block read, show (may be
 * NULL) is called after each; total is the caller's sum of what the
 * operations will read. done never passes total for totals from the calls
 * below, made on the same images. */
typedef struct VdiProg {
    uint64_t done, total;
    void (*show)(struct VdiProg *p);
} VdiProg;
/* The bytes of the open VDI f's data blocks (not its zero or free ones):
 * what vdi_merge() of f reads. */
int vdi_data_bytes(HostFile f, uint64_t *bytes, char *err, size_t errn);
/* Merge the differencing image child into parent (a VDI, or raw when
 * parent_raw). pg may be NULL. 1 = done, flushed. */
int vdi_merge(HostFile child, HostFile parent, int parent_raw, VdiProg *pg, char *err, size_t errn);

/* A chain of open images, l[0] the current one (a VDI) down to l[n-1] the
 * base (a VDI, or raw: only at the bottom); 1 <= n <= VDI_CHAIN_MAX. The
 * VDIs must have one block size; each image's header and map are checked
 * again by every call. */
#define VDI_CHAIN_MAX 64
typedef struct { HostFile h; int raw; } VdiLayer;
/* What vdi_combine() reads: *bytes, the data blocks that show through the
 * current image (a raw base counts whole where it shows), and *size, the
 * disk's size (the current image's). */
int vdi_chain_need(const VdiLayer *l, int n, uint64_t *bytes, uint64_t *size, char *err, size_t errn);
/* Write what the chain reads as into out, an open empty file: out_vdi 0 -
 * a raw image (made *size bytes, blocks of zeros left unwritten: holes
 * where the drive has them); out_vdi 1 - a new dynamic VDI of the disk's
 * size with no block allocated (vdi_create_dynamic_ids()), whose blocks of
 * zeros stay free. Flushed. pg may be NULL. 1 = done. */
int vdi_combine(const VdiLayer *l, int n, HostFile out, int out_vdi, VdiProg *pg, char *err, size_t errn);

#endif /* VSLOP_DISK_VDI_DIFF_H */
