/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk_grow.h - TEMPORARY: the raw-image part only, so that the devices'
 * and the control port's side can be tested. The real module (every image
 * format) is made on another branch with the same interface and replaces
 * this file and disk_grow.c.
 *
 * The disk image under a running machine made larger. Called with the
 * device lock held and no request in flight on d; bytes is a multiple of
 * 1 MB. 1 = the image is durably larger and d->nsec says so; 0 = refused
 * or failed: err says why, the disk unchanged and usable.
 */
#ifndef VSLOP_DISK_DISK_GROW_H
#define VSLOP_DISK_DISK_GROW_H
#include "bios/bios_disk.h"

int disk_grow_live(Disk *d, uint64_t bytes, char *err, size_t errn);

#endif /* VSLOP_DISK_DISK_GROW_H */
