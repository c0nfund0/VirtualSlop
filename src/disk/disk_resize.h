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
 * Refused: a fixed-size VDI (type 2), a differencing VDI (a snapshot's
 * image), a disk with snapshots (vslop's snapshots.cfg lists it, or a VDI
 * in a Snapshots folder next to it builds on it: its snapshots would no
 * longer match), a disk in use (the VM runs: it is opened for writing,
 * which a running VM's lock refuses), less free space than a VDI's moved
 * blocks need.
 *
 * Attackers: the image is a file the user opens; its header is checked
 * by vdi_header() and every map entry before use.
 */
#ifndef VSLOP_DISK_DISK_RESIZE_H
#define VSLOP_DISK_DISK_RESIZE_H
#include <stddef.h>
#include <stdint.h>

#define DRS_MAX_BYTES (16ull << 40)   /* 16 TB: VDI_MAX_BLOCKS 1 MB blocks */

/* "40G" -> bytes (a multiple of 1 MB). 1 = ok. */
int disk_resize_parse(const char *s, uint64_t *bytes);
/* 1 = done (or the size was that already), 0 = refused: err says why,
 * the image unchanged (or, after a crash in the middle, whole). */
int disk_resize(const char *path, uint64_t bytes, char *err, size_t errn);
/* vslop -resize DISK SIZE: messages, exit status */
int disk_resize_main(const char *path, const char *size);

#endif /* VSLOP_DISK_DISK_RESIZE_H */
