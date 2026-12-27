/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_ahci.h - AHCI (Serial ATA) host controller: Intel ICH9 AHCI, PCI
 * 00:03.0 (8086:2922, class 0106h prog-if 01h), with the -hda disk on port 0
 * and the -cdrom drive on port 1 (-guest-tools' disc on port 2).
 *
 * Included by vslop_core.h; present when ahci_has_disks() (-ahci, or by
 * default with -bios), and then the IDE controller (dev_ata.h) has no disks.
 * The built-in BIOS still serves INT 13h from the image files directly.
 *
 * Registers are in memory BAR 5 (ABAR, 8 KB): generic host control at 0,
 * then 80h bytes per port from 100h. The guest puts commands in a command
 * list in its RAM (32 slots per port) and sets bits in PxCI; each command
 * points to a table with the command FIS, an ATAPI packet and the list of
 * data buffers (PRDT). Small commands run to completion during the PxCI
 * write: data moves straight between the image file and the guest's
 * buffers, the result FIS lands in the guest's received-FIS area, PxCI
 * clears and the interrupt goes out (MSI if enabled, else INTx A = PIRQ D,
 * I/O APIC 19). Past AHCI_INLINE bytes in one write, the rest of the
 * port's commands go to a worker thread, which moves AHCI_CHUNK bytes at
 * a time and lets go of the device lock in between (SEC-006 family,
 * review D14): one PxCI write could otherwise hold the lock for 32
 * commands of 64 MB each, stopping every other CPU.
 *
 * The ATA and ATAPI commands themselves are dev_ata.h's: each port drives an
 * AtaChan of its own through ata_command()/atapi_packet() with interrupts
 * masked (nIEN) and the bus master stopped, so a data command only records
 * what it wants (DMA_READ/WRITE, DMA_PKT_IN, or a PIO buffer) and this file
 * moves the data through the PRDT. Native command queueing (READ/WRITE FPDMA
 * QUEUED) is handled here, completing with a Set Device Bits FIS. TRIM
 * is DATA SET MANAGEMENT (06h) as a plain DMA command; SEND FPDMA QUEUED
 * (queued TRIM) is not offered (IDENTIFY has no NCQ send/receive log), so
 * guests do not use it. A write the host refuses with -werror stop stays
 * in PxCI (or PxSACT for NCQ), unfinished, until the retry runs it again.
 */
#ifndef VSLOP_DEV_DEV_AHCI_H
#define VSLOP_DEV_DEV_AHCI_H
#include "core/base.h"
#include "bios/bios_disk.h"
#include "dev/dev_pci.h"
#include "dev/dev_ata.h"
#include "core/snap_fmt.h"
#define AHCI_PORTS   6
#define AHCI_BAR     0x2000u

typedef struct {
    uint32_t clb, clbu, fb, fbu, is, ie, cmd, tfd, sig, ssts, sctl, serr, sact, ci;
    int init_d2h;      /* the device's first D2H FIS was posted after the last reset */
    int halted;        /* a command failed: nothing more runs until ST goes off */
    int held;          /* a write the host refused waits in PxCI (disk_guard.h): nothing more runs until the retry */
    AtaChan ch;        /* the device, run by dev_ata.h's command code (d[0]) */
} AhciPort;
struct ahci_state {
    PciFn *pci;
    int mmio;                   
    uint32_t ghc;
    AhciPort p[AHCI_PORTS];
    /* each port's own buffers (review D15): the copy of the running
     * command's table, and data that cannot go straight to guest memory */
    uint8_t *tcopy[AHCI_PORTS], *buf[AHCI_PORTS];
    size_t tcopysz[AHCI_PORTS], bufsz[AHCI_PORTS];
    /* the worker thread (review D14; dev_ahci.c "Who runs a command") */
    void *wk_evt;                /* wakes it; NULL: no worker, all inline */
    unsigned gen[AHCI_PORTS];    /* changes when a port is reset or stopped */
    uint8_t wk_port[AHCI_PORTS]; /* the worker has this port's commands */
    int on_worker;               /* the lock holder is the worker */
    uint64_t inline_left;        /* bytes this register write may still move itself */
    uint64_t wk_yields;          /* times the worker let go of the lock (tests) */
    uint8_t flushing[AHCI_PORTS]; /* the worker flushes this port's disk with the lock let go (ahci_flush()) */
    uint64_t wk_flushes;         /* host flushes done that way (tests) */
    uint8_t hp[AHCI_PORTS];      /* hot-plug capable (PxCMD.HPCP): not hd's, cd's or the tools CD's port */
};
extern struct ahci_state ahci;
#define AHCI_XFER_HELD (-2)   /* ahci_disk_xfer(): the write is held (DISK_HOLD) */
#define AHCI_XFER_GONE (-3)   /* the port was reset while the worker let go of the lock */
int64_t ahci_disk_xfer(const uint8_t *t, int prdtl, Disk *dk, uint64_t lba, uint32_t cnt, int wr);
void ahci_register(void);
void snap_save_ahci(SnapBuf *out);
int snap_load_ahci(SnapRd *r, int apply);
/* Snapshot load, before the machine lock is taken for the apply pass: the
 * worker thread is not parked with the vCPUs, so a command it holds would
 * be dropped by the load's gen++ and the guest's command would never
 * complete (it errors only after the SCSI timeout). Call WITHOUT the
 * machine lock (the worker needs it to finish). 1 = idle, 0 = still busy
 * after a bounded wait. */
int ahci_quiesce(void);
/* Disk hot-plug (0.6: control port `disk attach|detach`, ctl/control.c).
 * Lock held. d != NULL: d goes onto the empty port; NULL: the port's disk
 * (not a CD) comes off, refused while the port has commands in flight or
 * a held write. The guest sees PxIS.PCS/PRCS (PxSERR.DIAG.X/N) as on a
 * real SATA hot-plug; the caller keeps the Disk alive until it is off.
 * 1 = done, 0 = refused (why). */
int ahci_hotplug(int port, Disk *d, char *why, size_t n);
/* The disk or CD on port (NULL: none, or no controller). Lock held. */
Disk *ahci_port_disk(int port);

#endif /* VSLOP_DEV_DEV_AHCI_H */
