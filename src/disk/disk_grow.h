/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk_grow.h - a disk of a running machine made larger, on the image it
 * has open (docs/USAGE.md "Disk space"). The host side only: telling the
 * guest is the controller's work, after this returned 1.
 *
 * What grows, and why a stop of vslop or the host at any point leaves the
 * image whole, at its old or its new size (each step flushed):
 *   - raw: the file is made longer, sparse. Refused on a drive without
 *     sparse files: a guest write near the new end would then make the
 *     host write zeros up to there first, with the machine standing still;
 *   - dynamic VDI: vslop -resize's steps (disk_resize.h);
 *   - dynamic VHD: disk_vhd.h "Growing";
 *   - dynamic VHDX: disk_vhdx.h "Growing", one log entry.
 * Blocks that must move are copied here, under the device lock: at most
 * the bigger block table's size and one block (a few MB with the block
 * sizes in use).
 *
 * Refused, d and the image as they were: a size not larger; read-only
 * disks, CDs, floppies; more than the format holds (16 TB, a VHD 2040 GB);
 * fixed-size VDI, VHD and VHDX (their space is the file's own, all of it:
 * the reason raw needs sparse files; and a fixed VHD's one footer moves:
 * with the VM off, vslop -resize); an image with snapshots or linked
 * clones on it, a snapshot's own image, a disk whose writes are kept in
 * memory; a machine held because a host drive refused a write
 * (disk_guard.h): the guest's write waits on the disk as it is.
 *
 * On a failed write the disk goes on at its old size: what is in memory
 * follows every step that did reach the file. A VDI with few free blocks
 * can need two steps to a much larger size; when the second fails, the
 * image has the first one's size (whole; the running machine's disk keeps
 * its old size until it is asked for again or started again).
 */
#ifndef VSLOP_DISK_DISK_GROW_H
#define VSLOP_DISK_DISK_GROW_H
#include <stddef.h>
#include <stdint.h>
#include "bios/bios_disk.h"

/* Device lock held. A device thread's read, write or flush on d is waited
 * for (at most one request's host calls); its next request finds the new
 * size. bytes: the new size, whole
 * MB. 1 = the image is durably larger and d->nsec says so (set last); 0 =
 * refused or failed: err says why, d and the image are usable as before.
 * The BIOS geometry (d->cyl) stays: it is the running guest's. */
int disk_grow_live(Disk *d, uint64_t bytes, char *err, size_t errn);

#endif /* VSLOP_DISK_DISK_GROW_H */
