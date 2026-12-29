/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vhd_write.h - write a disk's contents as a new dynamic VHD, the format
 * Hyper-V's synthetic SCSI disk opens in place ("-engine hcs",
 * core/hcs_doc.h: the VM's VDI or raw image is converted once).
 *
 * Format: Microsoft's "Virtual Hard Disk Image Format Specification" 1.0,
 * dynamic disk: a footer copy at 0, the dynamic header at 512, the block
 * allocation table (BAT) at 1536, then 2 MB blocks each after a 512-byte
 * sector bitmap (every sector marked present), then the footer. Blocks
 * whose contents are all zeros are not stored (their BAT entry stays
 * FFFFFFFFh: the reader sees zeros). The footer's creator is "win ", so
 * readers take the size from its current-size field, as Hyper-V does,
 * not from the CHS geometry (which cannot express most sizes exactly).
 *
 * Not here: VHDX, differencing VHDs, reading VHDs (disk/img_read.c reads
 * them for import), opening files: the caller passes a reader (the
 * source disk, through the disk layer: raw, VDI) and a writer (a new
 * file it created, CREATE_NEW / O_EXCL, under a temporary name it renames
 * when this returns 1).
 *
 * Bounds: size is 2 MB .. VHD_MAX_BYTES (2040 GB, the format's limit) and
 * a multiple of 512. The work is one 2 MB block buffer; the BAT is at most
 * 4 bytes per 2 MB (4 MB at the limit).
 *
 * Moved from tools/gpup-hcs/vdi2vhd.c (research/gpup-hcs 51d33ef), which
 * was checked against qemu-img; there it read VDI chains itself, here the
 * disk layer reads the source, so every image vslop opens converts.
 */
#ifndef VSLOP_DISK_VHD_WRITE_H
#define VSLOP_DISK_VHD_WRITE_H
#include <stddef.h>
#include <stdint.h>

#define VHD_BLOCK      (2u << 20)
#define VHD_MAX_BYTES  (2040ull << 30)

/* 1 = n bytes at off read / written */
typedef int (*VhdReadFn)(void *ctx, uint64_t off, void *buf, uint32_t n);
typedef int (*VhdWriteFn)(void *ctx, uint64_t off, const void *buf, uint32_t n);
/* after each block: bytes of the disk done so far, of total (may be NULL) */
typedef void (*VhdProgressFn)(void *ctx, uint64_t done, uint64_t total);

typedef struct {
    uint64_t size;                  /* the disk's size in bytes */
    uint8_t id[16];                 /* the VHD's unique id (random, from host_random()) */
    uint32_t timestamp;             /* seconds since 2000-01-01 00:00 UTC */
    VhdReadFn rd; void *rd_ctx;
    VhdWriteFn wr; void *wr_ctx;
    VhdProgressFn progress; void *progress_ctx;
} VhdWriteJob;

/* 1 = the whole VHD written; 0 with err (the caller deletes the file).
 * *stored (may be NULL): blocks stored. */
int vhd_write_dynamic(const VhdWriteJob *j, uint64_t *stored, char *err, size_t errn);

/* The footer for a disk of size bytes (exposed for the tests). */
void vhd_footer(uint8_t f[512], uint64_t size, const uint8_t id[16], uint32_t timestamp);

#endif /* VSLOP_DISK_VHD_WRITE_H */
