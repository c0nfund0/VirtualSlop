/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk_resize.h - `vslop -resize DISK SIZE` (docs/USAGE.md "Disk images"):
 * a powered-off VM's disk image made larger. Never smaller: the guest's
 * partitions and file systems end where they end, and cutting them is the
 * guest's work (shrink the partition in the guest, then copy the disk).
 *
 * SIZE: a number of MB, or with M, G or T (4096, 40G, 1T); at most
 * DRS_MAX_BYTES. What grows:
 *   - a raw image: the file is made longer (sparse: no space is taken);
 *   - a dynamic VDI (VirtualBox's default): the header's size and block
 *     count; new blocks read as zeros. When the bigger block map does not
 *     fit in front of the data, the first data blocks move to the end of
 *     the file and the new map goes where they were - in an order that
 *     keeps the image whole if the host stops at any point: copies, flush;
 *     the block count, flush; the map entries one by one, flush; the new
 *     map, flush; the header's new layout in one write, flush.
 *   - a VHD, fixed or dynamic: disk_vhd.h "Growing";
 *   - a VHDX, fixed or dynamic: disk_vhdx.h "Growing".
 * Refused: a fixed-size VDI (type 2), a differencing image (a snapshot's
 * or a linked clone's), a disk with snapshots or linked clones on it
 * (vslop's snapshots.cfg lists it; or a VDI in a Snapshots folder next to
 * it, a VHD or VHDX there or in its own folder, builds on it: they would
 * no longer match), a snapshots.cfg or linked-clones.cfg that cannot be
 * read (whether they need the disk is not known), a disk in use (the VM
 * runs: it is opened for writing, which a running VM's lock refuses;
 * disk_grow.h is for those), a size over the format's limit (VHD 2040 GB),
 * less free space than a VDI's moved blocks need.
 *
 * Attackers: the image is a file the user opens; its header is checked
 * by vdi_header() and every map entry before use.
 */
#ifndef VSLOP_DISK_DISK_RESIZE_H
#define VSLOP_DISK_DISK_RESIZE_H
#include <stddef.h>
#include <stdint.h>
#include "core/base.h"
#include "disk/disk_vdi.h"

#define DRS_MAX_BYTES (16ull << 40)   /* 16 TB: VDI_MAX_BLOCKS 1 MB blocks */

/* "40G" -> bytes (a multiple of 1 MB). 1 = ok. */
int disk_resize_parse(const char *s, uint64_t *bytes);
/* 1 = done (or the size was that already), 0 = refused: err says why,
 * the image unchanged (or, after a crash in the middle, whole). */
int disk_resize(const char *path, uint64_t bytes, char *err, size_t errn);
/* For disk_grow.c too. disk_resize_free(): no snapshot or linked clone
 * needs the image at path to stay as it is. id: what a child of it records
 * (kind 0: a VDI's UUID; VXC_VHD, VXC_VHDX: vxc_ids()'s link), NULL = only
 * the lists are asked. disk_resize_vdi(): the dynamic VDI open as f grows;
 * h (vdi_header()'s) and *map (malloc'ed, h->nblocks entries, checked)
 * describe the file when it returns, done (1) or failed (0). */
int disk_resize_free(const char *path, int kind, const uint8_t id[16], char *err, size_t errn);
int disk_resize_vdi(HostFile f, VdiHdr *h, uint32_t **map, const char *path, uint64_t bytes, char *err, size_t errn);
/* vslop -resize DISK SIZE: messages, exit status */
int disk_resize_main(const char *path, const char *size);

#endif /* VSLOP_DISK_DISK_RESIZE_H */
