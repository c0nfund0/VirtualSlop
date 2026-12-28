/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * blk.h - the benchmark OS's disk drivers (blk.c), used by the disk tests
 * (disk.c). As the network drivers (nic.h): polling only, the controller's
 * interrupts stay off, completions are seen in memory; one request at a
 * time (queue depth 1).
 *
 *   AHCI (PCI class 01 06 01): SATA disks (ATA signature) on any port; ATAPI
 *     drives (the boot CD) are skipped. READ/WRITE DMA EXT, FLUSH CACHE EXT.
 *   NVMe (class 01 08 02): namespaces 1-4 of the controller; one I/O queue
 *     pair. Read, Write, Flush.
 *   virtio-blk: modern (1AF4:1042, or 1001 with the virtio 1 capabilities)
 *     and legacy (1AF4:1001 with only the I/O BAR). IN, OUT, FLUSH.
 *
 * blk_find() goes through every disk on these controllers, reads its first
 * sector and asks the caller whether to use it: the disk tests take only a
 * disk carrying vslbench-host's marker (diskmark.h). Nothing is ever
 * written by blk_find().
 */
#ifndef VSLBENCH64_BLK_H
#define VSLBENCH64_BLK_H
#include <stdint.h>

#define BLK_BUF_BYTES (1u << 20)        /* the data buffer: the largest request */

struct blk_info {
    char ctrl[12];                  /* "ahci", "nvme", "virtio-blk" */
    char driver[16];                /* "ahci", "nvme", "virtio-modern", "virtio-legacy" */
    char model[44];                 /* the disk's model (IDENTIFY), or the device's */
    char where[32];                 /* "00:1f.2 port 1", "00:10.0 ns 1", "00:07.0" */
    uint16_t ven, dev;
    uint32_t sector;                /* bytes per LBA: 512 or 4096 */
    uint64_t sectors;               /* the disk's size in LBAs */
    uint32_t max_xfer;              /* bytes per request at most (<= BLK_BUF_BYTES) */
    int flush;                      /* 1: the disk takes a flush command */
    int regs_per_req;               /* register accesses (exits) per request: doorbells, status reads */
};

/* the caller's choice for one disk: 1 to use it, 0 to skip it with the
 * reason in why. first: its first bi->sector bytes. */
typedef int (*blk_pick_fn)(const struct blk_info *bi, const uint8_t *first, char *why, unsigned whyn);
/* Look at every supported disk until pick() takes one: 0 with *bi that
 * disk (the one blk_io() then uses), or -1. log gets one "where: why"
 * entry per disk looked at and skipped. */
int blk_find(struct blk_info *bi, blk_pick_fn pick, char *log, unsigned logn);
/* count LBAs at lba, to or from blk_buf() (count * sector <= max_xfer): 0, or -1 */
int blk_io(int write, uint64_t lba, uint32_t count);
int blk_flush(void);                    /* 0, or -1 */
uint8_t *blk_buf(void);                 /* the data buffer, BLK_BUF_BYTES, 4 KB aligned */
/* n doorbell writes with no new request: the cost of one exit to the
 * controller's emulation */
void blk_doorbell(uint64_t n);

#endif /* VSLBENCH64_BLK_H */
