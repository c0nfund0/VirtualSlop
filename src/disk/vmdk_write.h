/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmdk_write.h - a disk written as a streamOptimized VMDK (VMware's
 * "Virtual Disk Format 5.0", the format OVF appliances carry), for
 * `vslop export` (disk/ova_export.h). The file is written front to back
 * through the caller's out(), never seeked, so it can go straight into a
 * tar:
 *   sector 0        the header (version 3, compressed grains and markers,
 *                   the grain directory "at the end": gdOffset -1);
 *   sectors 1..20   the embedded descriptor (createType "streamOptimized",
 *                   one SPARSE extent named as the file);
 *   from sector 128 each grain (VMDK_GRAIN bytes = 128 sectors) that is not
 *                   all zeros: its first sector number, its length, one zlib
 *                   stream (disk/deflate.h), padded to a sector. Grains of
 *                   zeros are not written;
 *                   after each VMDK_GTES grains, their grain table behind a
 *                   GT marker, when one of them was written (an empty table
 *                   is left out: its directory entry stays 0);
 *   at the end      the grain directory behind a GD marker, the footer
 *                   marker and footer (the header with the directory's
 *                   place), the end-of-stream marker.
 * Table entries are sector numbers in 32 bits: a file past 2 TB (of
 * compressed data) is refused when it gets there.
 *
 * The caller gives the disk's grains in order, each exactly VMDK_GRAIN
 * bytes (the last one filled up with zeros past the disk's end).
 */
#ifndef VSLOP_DISK_VMDK_WRITE_H
#define VSLOP_DISK_VMDK_WRITE_H
#include <stddef.h>
#include <stdint.h>

#define VMDK_GRAIN      (64u << 10)
#define VMDK_GTES       512
#define VMDK_DESC_SECS  20
#define VMDK_MAX_BYTES  (16ull << 40)   /* the largest disk written (OVF_CAP_MAX) */

/* the file's next n bytes; 1 = written */
typedef int (*VmdkOut)(void *ctx, const void *p, size_t n);
typedef struct VmdkW VmdkW;

/* Starts the file: header and descriptor. bytes: the disk's size (a
 * multiple of 512, at most VMDK_MAX_BYTES); name: the file's own name (the
 * descriptor's extent line; letters, digits, '.', '-', '_' only); ide: the
 * disk sat on IDE (ddb.adapterType "ide", else "lsilogic"); cid: the
 * content ID (random; not 0xFFFFFFFF). NULL = err says why. */
VmdkW *vmdkw_open(uint64_t bytes, const char *name, int ide, uint32_t cid, VmdkOut out, void *ctx, char *err, size_t errn);
/* the next grain (VMDK_GRAIN bytes; NULL: known to be zeros). 1 = ok */
int vmdkw_grain(VmdkW *w, const uint8_t *data, char *err, size_t errn);
/* every grain given: the tables, footer and end. 1 = ok. Frees w either way. */
int vmdkw_close(VmdkW *w, char *err, size_t errn);
void vmdkw_free(VmdkW *w);   /* gives up (after an error) */
/* grains given / written (not zeros) so far */
uint64_t vmdkw_grains(const VmdkW *w, uint64_t *written);

#endif /* VSLOP_DISK_VMDK_WRITE_H */
