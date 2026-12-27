/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * img_read.h - reading the disk images an OVA appliance carries (disk/ova.h)
 * through their own formats, to copy them into vslop's (a VDI):
 *   - VMDK hosted sparse extents: monolithicSparse (grains as they are)
 *     and streamOptimized (each grain deflate-compressed behind a marker,
 *     the grain directory in the footer at the end: VMware's "Virtual Disk
 *     Format 5.0"); a text descriptor with FLAT, SPARSE and ZERO extents
 *     (monolithicFlat, twoGbMaxExtent*), the extent files found through
 *     the caller;
 *   - VHD fixed and dynamic;
 *   - VDI normal (dynamic) and fixed;
 *   - raw (anything else, when the caller allows it).
 * The format is taken from the bytes, never from a file name.
 *
 * Not implemented, refused with a message: differencing images (a VMDK
 * with a parent, VHD type 4, VDI diff/undo), VMFS extents, VHDX, QCOW2,
 * compression other than deflate.
 *
 * Untrusted input: every header field is bounded (capacity at most the
 * caller's max_bytes, grain 1..2048 sectors, 128..4096 entries per grain
 * table, at most IMG_TABLE_MAX table entries in memory, block sizes
 * powers of two), every offset checked against the source's size before
 * it is read, a compressed grain's marker must name the grain it stands
 * for, and inflating it may give at most one grain (no decompression
 * bomb: a whole image gives at most its capacity). Reads go through the
 * caller's ImgSrc only (disk/ova.c: a range of a file in the package).
 */
#ifndef VSLOP_DISK_IMG_READ_H
#define VSLOP_DISK_IMG_READ_H
#include <stddef.h>
#include <stdint.h>

#define IMG_TABLE_MAX  (1u << 24)   /* entries of a grain directory, BAT or block map */
#define IMG_EXTENTS    64
#define IMG_DESC_MAX   (64u << 10)  /* bytes of a VMDK text descriptor */

enum { IMG_RAW, IMG_VMDK_SPARSE, IMG_VMDK_STREAM, IMG_VMDK_DESC, IMG_VHD_FIXED, IMG_VHD_DYNAMIC, IMG_VDI };

typedef struct {
    int (*pread)(void *ctx, uint64_t off, void *buf, uint32_t n);   /* 1 = all n read */
    void *ctx;
    uint64_t size;
} ImgSrc;
/* a file a VMDK descriptor names as an extent: 1 = *out is it */
typedef int (*ImgExtentFn)(void *ctx, const char *name, ImgSrc *out, char *err, size_t errn);

typedef struct Img Img;

/* src as an image of at most max_bytes. allow_raw: an image in no known
 * format is raw (its size the disk's); else refused. NULL = err says why. */
Img *img_open(const ImgSrc *src, uint64_t max_bytes, int allow_raw, ImgExtentFn ext, void *ext_ctx, char *err, size_t errn);
int img_kind(const Img *im);
const char *img_kind_name(int kind);
uint64_t img_size(const Img *im);          /* the disk's size, bytes (a multiple of 512) */
/* bytes of the disk that hold data, as whole blocks of block bytes (an
 * upper bound for the copy's size); reads the tables. */
uint64_t img_allocated(Img *im, uint64_t block);
/* 1 = [off, off + n) of the disk is known to hold only zeros without
 * reading data (unallocated grains or blocks, ZERO extents): a copy skips
 * it. 0 = it may hold data (or a table could not be read: img_read() says
 * why). Reads at most the grain tables. */
int img_hole(Img *im, uint64_t off, uint32_t n);
/* [off, off + n) of the disk (within img_size) into buf. 1 = ok. */
int img_read(Img *im, uint64_t off, uint8_t *buf, uint32_t n, char *err, size_t errn);
void img_close(Img *im);

#endif /* VSLOP_DISK_IMG_READ_H */
