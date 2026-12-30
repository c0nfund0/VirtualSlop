/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk_vhd.h - VHD disk images (.vhd), read and written in place by the
 * native engine, so one disk file serves both engines: the HCS engine
 * (Hyper-V, docs/HCS_ENGINE.md) opens the same file as it is.
 *
 * disk_open() (bios/bios_disk.c) tries vdi_open() first, then this, then
 * takes the file as a raw image. The format is taken from the bytes (the
 * footer's "conectix" cookie in the last 512 bytes), never from the name.
 *
 * Format: Microsoft's "Virtual Hard Disk Image Format Specification" 1.0,
 * big-endian. The footer (512 bytes) is the file's last sector:
 *   0  "conectix"   8 features   12 version 00010000h
 *   16 u64 the dynamic header's offset (fixed: FFFFFFFF FFFFFFFFh)
 *   24 timestamp  28 creator, version, host OS
 *   40 u64 original size  48 u64 current size (what the guest sees)
 *   56 CHS geometry  60 u32 disk type: 2 fixed, 3 dynamic, 4 differencing
 *   64 u32 checksum: one's complement of the byte sum, this field as zero
 *   68 unique id (16)  84 saved state (1 byte)
 * Fixed: the disk's bytes, then the footer. Dynamic: a copy of the footer
 * at 0, the dynamic header (1024 bytes, "cxsparse": 16 the BAT's offset,
 * 28 its entries, 32 the block size, 36 its checksum), the block
 * allocation table (one u32 per block: the sector where the block's
 * sector bitmap starts, its data right after; FFFFFFFFh = not stored,
 * reads as zeros), the blocks, the footer. A sector whose bitmap bit is
 * clear (bit 7 of byte 0 is the block's first sector) reads as zeros.
 *
 * What the guest sees: exactly current-size bytes. A fixed VHD is the raw
 * file cut at current size (disk_rw() bounds every request by d->nsec), so
 * no guest write reaches the footer.
 *
 * Crash safety (dynamic): a block is stored at the footer's place, at the
 * end of the file:
 *   1. the footer is written again after where the new block ends (the
 *      file's last 512 bytes are a whole footer before and after this
 *      write; a failed write is cut back off);
 *   2. the block - its bitmap with every bit set, then its data - over
 *      the old footer;
 *   3. its BAT entry.
 * A crash or failure after any step leaves a VHD whose footer is whole and
 * whose BAT points only at written blocks: at worst a block nobody uses.
 * A write into a stored block whose bitmap has clear bits (a block another
 * program made) writes the data first, then sets the bits. As disk_vdi.c,
 * vslop does not flush between the steps: the order holds for a crash of
 * vslop, not for a power failure of the host (the guest's FLUSH flushes).
 *
 * Refused with a message: a differencing VHD (type 4), VHDX, a VHD marked
 * as part of a saved state, a VHD in use (host_open()'s lock: on Windows
 * a VM running on it under the HCS engine holds it, so the two engines
 * never open one VHD at once).
 * Not done (docs/HCS_ENGINE.md): TRIM of a dynamic VHD (a hint, ignored),
 * snapshots, linked clones and -resize of a VHD (refused).
 *
 * Untrusted input (the file is one the user opens): checksums of the
 * footer and the dynamic header verified; the size 1 sector..VHD_MAX_BYTES
 * in whole sectors; the block size a power of two, VHD_BS_MIN..VHD_BS_MAX;
 * at most VHD_BAT_MAX entries; every offset checked against the file's
 * size; every stored block inside the file, clear of the headers, the BAT
 * and every other block, before the guest's first request.
 */
#ifndef VSLOP_DISK_DISK_VHD_H
#define VSLOP_DISK_DISK_VHD_H
#include <stddef.h>
#include <stdint.h>
#include "bios/bios_disk.h"   /* Disk, core/base.h */
#include "disk/vhd_write.h"   /* VHD_MAX_BYTES */

#define VHD_BS_MIN   (64u << 10)
#define VHD_BS_MAX   (32u << 20)      /* a new block is written whole from memory (2 MB in every common VHD) */
#define VHD_BAT_MAX  (1u << 22)       /* entries: 16 MB of table at most */
#define VHD_FREE     0xFFFFFFFFu

/* The file under a VHD: n bytes at off. 1 = all of them. trunc may be NULL. */
typedef struct {
    void *ctx;
    int (*rd)(void *ctx, uint64_t off, void *buf, uint32_t n);
    int (*wr)(void *ctx, uint64_t off, const void *buf, uint32_t n);
    int (*trunc)(void *ctx, uint64_t size);
    uint64_t size;                    /* the file's size at open */
} VhdIo;

typedef struct Vhd {
    VhdIo io;
    int dyn, ro;
    uint64_t size;                    /* current size: the guest's disk */
    uint64_t foot_off;                /* where the footer is: the file's last sector */
    uint8_t foot[512];
    uint64_t bat_off;
    uint32_t nblk, bsize, bmp;        /* blocks covering size; block bytes; bitmap bytes before each */
    uint32_t *bat;                    /* nblk entries, host order */
    uint8_t *full;                    /* per block: 1 = its bitmap is known to have every bit set */
    void *file;                       /* the Disk glue's (disk_vhd.c) */
} Vhd;

/* What the bytes are: 0 not a VHD (raw, VDI ...), 1 a VHD (usable or not),
 * 2 a VHDX. Reads the first and last sectors. */
int vhd_kind(const VhdIo *io);
/* The VHD on io (ro: never written). NULL: err says why, or err[0] == 0
 * when the bytes are not a VHD at all. */
Vhd *vhd_open_io(const VhdIo *io, int ro, char *err, size_t errn);
/* Bytes [off, off + n) of the disk, inside v->size. 1 = ok. Writes in
 * whole sectors only. */
int vhd_read(Vhd *v, uint64_t off, uint8_t *buf, uint32_t n);
int vhd_write(Vhd *v, uint64_t off, const uint8_t *buf, uint32_t n);
void vhd_free(Vhd *v);

/* ---- the disk layer (bios_disk.c), on d->h ---- */
/* d->h open (d->ro set): -1 refused (err), 0 not a VHD, 1 d is the VHD (d->vhd, d->nsec). */
int vhd_attach(Disk *d, char *err, size_t errn);
int vhd_rw(Disk *d, uint64_t off, uint8_t *buf, uint32_t n, int wr);
/* d->h was replaced (disk_reopen()) */
void vhd_rebind(Disk *d);
/* d->vhd freed (d->h left to the caller) */
void vhd_detach(Disk *d);
/* 1 = the file f is a VHD or VHDX by its bytes (refusals elsewhere: snapshots, -resize). */
int vhd_file_is(HostFile f);

#endif /* VSLOP_DISK_DISK_VHD_H */
