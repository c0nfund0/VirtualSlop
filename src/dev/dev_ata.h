/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_ata.h - IDE controller: two ATA channels with an ATA hard disk and an
 * ATAPI CD-ROM, programmed I/O only.
 *
 * Included by vslop_core.h. The PCI side of the controller (PIIX3 IDE,
 * legacy mode) is in dev_pci.h; here are the legacy register blocks:
 *
 *   primary    1F0h-1F7h, control 3F6h, IRQ 14   master: the -hda disk
 *   secondary  170h-177h, control 376h, IRQ 15   master: the -cdrom image
 *
 * Commands complete at once: a read has its data ready when the guest looks,
 * a write reaches the image file when its last word arrives. Both PIO and
 * bus-master DMA (PIIX: the guest gives a list of memory buffers, the "PRD
 * table", and the whole transfer is copied in one go with one interrupt).
 * The built-in BIOS still serves INT 13h from the same image files directly,
 * so a guest can use either path, or both.
 *
 * ATA: IDENTIFY, READ/WRITE SECTORS (LBA28, LBA48, CHS, single and
 * MULTIPLE), READ/WRITE DMA (LBA28, LBA48), DATA SET MANAGEMENT with TRIM
 * (06h, by DMA; IDENTIFY word 169 says so, word 105 allows ATA_DSM_MAX
 * blocks of ranges, word 69 "deterministic read after TRIM" - not "zeros":
 * a VDI keeps partly trimmed blocks), the usual housekeeping commands. A
 * write the host refuses with -werror stop is held, busy, until it can be
 * done (src/disk/disk_guard.h). ATAPI: the PACKET command with
 * the SCSI/MMC commands Linux and DOS CD drivers send while probing and
 * reading a data CD: INQUIRY, READ CAPACITY, READ(10/12), READ TOC, MODE
 * SENSE (capabilities page), REQUEST SENSE, GET CONFIGURATION, GET EVENT
 * STATUS NOTIFICATION, and a few that need only an OK.
 *
 * Changing discs (0.5, cd_media_swap() in bios_disk.h): a drive with no
 * disc answers the commands that need one with NOT READY, MEDIUM NOT
 * PRESENT (sense 2/3Ah); after a change the next command but INQUIRY,
 * REQUEST SENSE, GET CONFIGURATION and GET EVENT STATUS NOTIFICATION
 * fails once with UNIT ATTENTION, MEDIUM MAY HAVE CHANGED (6/28h), and
 * GET EVENT STATUS NOTIFICATION reports NewMedia or MediaRemoval once. A
 * data transfer from the old disc that is still going stops with that
 * unit attention instead of reading the new one.
 */
#ifndef VSLOP_DEV_DEV_ATA_H
#define VSLOP_DEV_DEV_ATA_H
#include "core/base.h"
#include "bios/bios_disk.h"
#include "core/snap_fmt.h"
#define ATA_BUFSZ (64 * 1024)

/* status register bits */
#define ATA_ERR  0x01
#define ATA_DRQ  0x08
#define ATA_DSC  0x10
#define ATA_DRDY 0x40
#define ATA_BSY  0x80
#define ATA_IDLE (ATA_DRDY | ATA_DSC)

typedef struct {
    Disk *disk;                                /* NULL: no device in this position */
    int atapi;
    uint8_t feat, nsect, lbal, lbam, lbah;     /* task file as last written */
    uint8_t hfeat, hnsect, hlbal, hlbam, hlbah;/* the write before that (LBA48 high bytes) */
    uint8_t dev, status, err;
    int mult;                                  /* READ/WRITE MULTIPLE block size */
    uint8_t sense, asc, ascq;                  /* ATAPI sense data for REQUEST SENSE */
    unsigned media_seen, ev_seen;              /* ATAPI: disk->media_gen last reported by a unit attention / an event */
} AtaDev;

enum { X_NONE, X_IN, X_OUT, X_PACKET, X_PKT_IN };

typedef struct {
    AtaDev d[2];
    int sel, irq;
    uint8_t ctl;                               /* device control: nIEN 02h, SRST 04h, HOB 80h */
    int xfer;                                  /* what the data port is doing */
    uint8_t buf[ATA_BUFSZ];
    uint32_t len, pos;                         /* bytes in buf, bytes moved so far */
    int rw;                                    /* X_IN/X_OUT belong to a READ/WRITE command */
    uint64_t lba; uint32_t left, block;        /* sectors still to move, sectors per DRQ block */
    /* ATAPI data-in: pk_total bytes, from the CD image (pk_disk) or pk_data */
    uint64_t pk_pos, pk_total, pk_lba;
    int pk_disk;
    unsigned pk_gen;                           /* the disc pk_disk reads from (Disk.media_gen): changed = stop */
    uint32_t pk_limit;
    uint8_t pk_data[256];
    int pk_dma;                                /* this PACKET command moves its data by DMA */
    /* bus-master DMA */
    uint8_t bm_cmd, bm_status;                 /* command (start 01h, to-memory 08h), status */
    uint32_t bm_prd;                           /* PRD table address */
    int dma;                                   /* a DMA transfer the device is waiting to do */
    int held;                                  /* a write the host refused, kept busy until the retry (disk_guard.h) */
    int held_in;                               /* ... a PIO read whose drive went away (0.5): read again */
} AtaChan;
enum { DMA_NONE, DMA_READ, DMA_WRITE, DMA_PKT_IN, DMA_TRIM };
#define ATA_DSM_MAX 8                          /* DATA SET MANAGEMENT: 512-byte blocks of ranges per command (IDENTIFY word 105) */
extern AtaChan ata_ch[2];
void ata_signature(AtaDev *d);
void ata_done(AtaChan *c, int irq);
void ata_abort(AtaChan *c, uint8_t err);
void atapi_error(AtaChan *c, uint8_t key, uint8_t asc, uint8_t ascq);
void atapi_packet(AtaChan *c);
/* Put CD drive k at d (reset time): the disc in it now is not news. */
void atapi_attach(AtaDev *d, Disk *k);
void ata_command(AtaChan *c, uint8_t cmd);
/* DATA SET MANAGEMENT / TRIM: the guest's range list (n bytes, 8 per
 * entry: LBA in bits 0-47, sector count in 48-63, 0 = unused) applied to
 * disk d. 0 = a range is outside the disk (the command fails). */
int ata_trim(Disk *d, const uint8_t *list, uint32_t n);
/* FLUSH CACHE: disk_flush(), a host failure reported (disk_guard.h, not
 * held). 1 = done, 0 = the guest's error. */
int ata_flush(Disk *k);
void ata_reset(void);
void ata_register(void);
void snap_put_atachan(SnapBuf *b, const AtaChan *c);
int snap_get_atachan(SnapRd *r, AtaChan *c, const AtaChan *cur);
int snap_ata_idle(const AtaChan *c);
void snap_save_ata(SnapBuf *out);
int snap_load_ata(SnapRd *r, int apply);

#endif /* VSLOP_DEV_DEV_ATA_H */
