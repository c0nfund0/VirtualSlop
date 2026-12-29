/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_nvme.h - the hard disk on an NVMe controller (-hd-bus nvme). Written
 * from the NVM Express Base Specification 1.4c; no code from other
 * emulators.
 *
 * Why: Windows 10 and 11 have an NVMe driver in the box (stornvme.sys), so
 * an NVMe disk needs no -guest-tools driver as virtio-blk does, and costs
 * one doorbell write per batch of commands instead of AHCI's handful of
 * register accesses per command.
 *
 * What the guest sees: PCI 00:10.0, 1B36:0010 (the ID QEMU's NVMe device
 * has), class 010802h (NVM Express), a PCI Express endpoint capability,
 * MSI-X with NVME_NVEC vectors, INTx pin A. Linux's nvme, OVMF's
 * NvmExpressDxe and Windows' stornvme drive it by its class code.
 *   BAR0 (64-bit memory, 16 KB): the controller registers at 0 (CAP, VS,
 *   INTMS/INTMC, CC, CSTS, AQA, ASQ, ACQ), doorbells from 1000h (stride
 *   4), the MSI-X table at 2000h and its pending bits at 3000h.
 *   One namespace (NSID 1): -hda, 512-byte blocks, 4 KB preferred
 *   granularity (NSFEAT.OPTPERF). Pages of 4 KB only (CAP.MPSMIN/MAX 0),
 *   PRPs only (no SGLs), contiguous queues only (CAP.CQR), a transfer of
 *   at most NVME_XFER_MAX bytes (MDTS), NVME_IOQ_MAX I/O queue pairs of
 *   up to NVME_QSIZE_MAX entries, round-robin arbitration.
 *   Admin commands: Create/Delete I/O SQ and CQ, Identify (controller,
 *   namespace, active namespace list, namespace identification
 *   descriptors), Get Log Page (error information, SMART / health,
 *   firmware slot), Set/Get Features (arbitration, power management,
 *   temperature threshold, error recovery, volatile write cache, number of
 *   queues, interrupt coalescing and vector configuration, write
 *   atomicity, asynchronous event configuration), Abort (never aborts),
 *   Asynchronous Event Request (held, never completed: no events are
 *   raised), Doorbell Buffer Config (below).
 *   NVM commands: Read, Write (FUA honoured), Flush, Write Zeroes and
 *   Dataset Management's deallocate (writable disks only: disk_discard(),
 *   the path ATA TRIM and virtio-blk DISCARD take).
 *   Not: namespace management, firmware download, format, security
 *   send/receive, self-test, sanitize, reservations, compare, write
 *   uncorrectable, fused commands, SGLs, the controller memory buffer,
 *   subsystem reset (NSSR), keep-alive, more namespaces (-drive's disks
 *   go on the other controllers), save/select of features.
 * Requests go through the disk layer (bios_disk.h), so raw images, VDIs
 * and VirtualBox snapshot chains all work, and the built-in BIOS keeps
 * serving INT 13h from the same image (a BIOS boot loader still finds the
 * disk; UEFI boots through OVMF's NvmExpressDxe).
 *
 * Commands run during the doorbell write, under the device lock, as
 * virtio-blk's do: data moves straight between the image and the guest's
 * pages (through one bounce buffer of NVME_XFER_MAX bytes when a page
 * holds part of a sector).
 *
 * Shadow doorbells (Doorbell Buffer Config, admin 7Ch, OACS bit 8; the
 * NVMe 1.3 feature for emulated controllers, which Linux's nvme driver
 * uses when it is offered): the guest gives two pages of guest RAM. It
 * writes each I/O queue's new SQ tail and CQ head into the first (the
 * shadow doorbells) and rings the real doorbell register only when the
 * value passes the one the controller put in the second (the EventIdx).
 * The controller then reads I/O queue tails and heads from the shadow
 * page (the register write's value is overruled by it), and:
 *  - for a submission queue writes the tail it has reached as its
 *    EventIdx, so the guest rings once per batch it adds;
 *  - for a completion queue with MSI-X writes the queue's tail as its
 *    EventIdx: the guest's head never passes it, so it never rings the CQ
 *    head doorbell while there is room. Only when the queue is full does
 *    the EventIdx become the head, and the next head the guest writes
 *    rings (the controller continues). With INTx the line follows the
 *    head, so the EventIdx is always the head (every move rings).
 * Without them every completion batch cost the guest an exit for the CQ
 * head (the owner's Ubuntu guest, 2026-12-28: 429k MMIO exits at
 * BAR + 100Ch, queue 1's CQ head, between two `stat`s). The admin queue
 * keeps its register values (Linux uses no shadow for it). A controller
 * reset turns them off; Windows' stornvme and OVMF do not use them.
 * Doorbell events (core/doorbell.h): while shadow doorbells are on, the
 * I/O queues' doorbell registers are KVM ioeventfds or WHP doorbell
 * events, so the rings that remain do not exit either: the doorbell
 * thread runs the commands under the device lock (as virtio-blk's), and
 * the value comes from the shadow page. Without shadow doorbells (OVMF,
 * Windows' stornvme, an older Linux) nothing is armed: the register's
 * value is needed. On under KVM; under WHP only with
 * VSLOP_DEBUG=doorbells, as for virtio (dev_virtio.c); VSLOP_DEBUG=dboff
 * turns them off. A ring the hypervisor does not match (KVM without
 * any-length ioeventfds matches 2-byte writes only) exits as before.
 * Statistics: the control port's `stat` has a line (nvme_stat()), and the
 * doorbell lines count each slot's events and exits.
 *
 * Disk full or gone (disk_guard.h): a read or write the host cannot do
 * with -werror stop is held - its completion is not posted, the
 * controller takes no more commands, the machine pauses - and is run
 * again whole by the retry, so the guest sees no error. A failed flush is
 * held the same way.
 *
 * Security (the guest writes every register, queue and command):
 *  - each 64-byte command is read once into a local copy; every queue
 *    base, size and doorbell value is checked (sizes 2..NVME_QSIZE_MAX,
 *    page-aligned bases inside RAM, doorbells below the queue size; a bad
 *    doorbell is ignored);
 *  - PRP lists are copied once, at most NVME_PRP_PAGES list pages, every
 *    entry page-aligned, the transfer at most NVME_XFER_MAX bytes; every
 *    guest range goes through gpa_ptr()/gpa_read()/gpa_write() at the time
 *    of the copy; LBA ranges are checked against the disk without a sum
 *    that can wrap;
 *  - per doorbell at most NVME_KICK_BYTES of data and NVME_KICK_CMDS
 *    commands; the rest waits for the next machine_poll();
 *  - nothing the guest writes allocates memory (the bounce buffer is made
 *    once) or makes vslop stop: a malformed command gets an error status,
 *    a queue that cannot be read sets CSTS.CFS until the guest resets the
 *    controller.
 * Snapshots: section NVM0 (versioned) between commands; refused while a
 * command is held or work is left for the next poll. Layout 2 adds the
 * shadow doorbell pages and is written only while they are on (layout 1
 * otherwise, which older vslops read); both are read.
 */
#ifndef VSLOP_DEV_DEV_NVME_H
#define VSLOP_DEV_DEV_NVME_H
#include "core/base.h"
#include "bios/bios_disk.h"
#include "dev/dev_pci.h"
#include "core/snap_fmt.h"

#define NVME_SLOT        0x10
#define NVME_BAR_SIZE    0x4000u
#define NVME_IOQ_MAX     4                      /* I/O submission and completion queues */
#define NVME_NQ          (1 + NVME_IOQ_MAX)     /* with the admin queues */
#define NVME_NVEC        NVME_NQ                /* MSI-X vectors */
#define NVME_QSIZE_MAX   1024u                  /* entries in an I/O queue (CAP.MQES + 1) */
#define NVME_AQSIZE_MAX  4096u                  /* entries in an admin queue (AQA) */
#define NVME_MDTS        8                      /* 2^8 pages */
#define NVME_XFER_MAX    (4096u << NVME_MDTS)   /* bytes in one command: 1 MB */
#define NVME_PRP_PAGES   4                      /* PRP list pages one command may chain */
#define NVME_KICK_BYTES  (32u << 20)            /* data moved per doorbell or poll before the rest waits */
#define NVME_KICK_CMDS   1024u                  /* commands per doorbell or poll */
#define NVME_AER_MAX     4                      /* outstanding Asynchronous Event Requests (AERL + 1) */
#define NVME_WZ_MAX      65536u                 /* blocks in one Write Zeroes (its NLB field's limit) */
#define NVME_SNAP_VERSION 2                     /* section NVM0's layout (1: without shadow doorbells) */

typedef struct { uint64_t base; uint32_t size, head, tail; uint16_t cqid; uint8_t on; } NvmeSq;
typedef struct { uint64_t base; uint32_t size, head, tail; uint16_t iv; uint8_t on, ien, phase, irq_due; } NvmeCq;

/* The control port's `stat` line (nvme_stat()); since start, not saved. */
typedef struct {
    uint64_t cmds, batches, cqes, irqs;   /* commands run; nv_run() passes that ran any; completions; MSI-X messages */
    uint64_t batch_max;                   /* most commands in one pass */
    uint64_t ex_sq, ex_cq, ex_admin;      /* doorbell register writes that exited: I/O SQ tail, I/O CQ head, admin */
    uint64_t db_ev;                       /* I/O doorbell writes that came as doorbell events (no exit) */
    uint64_t lat_n, lat_b[24];            /* pass time, doorbell to interrupt: power-of-two buckets from 1 us */
} NvmeStat;

/* All of it under the device lock (MMIO handlers, the poll, the retry). */
struct nvme_state {
    PciFn *pci;
    PciMsix msix;
    int mmio;
    Disk *disk;                        /* &hd while the controller exists */
    uint32_t cc, csts, aqa, intms;
    uint64_t asq, acq;
    NvmeSq sq[NVME_NQ];
    NvmeCq cq[NVME_NQ];
    uint16_t nsq, ncq;                 /* I/O queues granted (Number of Queues), 1..NVME_IOQ_MAX */
    uint8_t nq_set;                    /* Number of Queues was set since the reset */
    /* features (Set/Get Features) */
    uint32_t f_arb, f_pm, f_tmp_over, f_tmp_under, f_err, f_vwc, f_coal, f_wa, f_aec;
    uint32_t f_ivc[NVME_NVEC];
    uint16_t aer_cid[NVME_AER_MAX];    /* outstanding Asynchronous Event Requests */
    uint8_t naer;
    uint8_t held;                      /* held_cmd waits for the retry (disk_guard.h) */
    uint16_t held_sq;
    uint8_t held_cmd[64];
    int more;                          /* commands left for the next poll */
    uint8_t *bounce;                   /* NVME_XFER_MAX bytes, made at the first need */
    uint64_t dbs, eis;                 /* Doorbell Buffer Config: shadow doorbell and EventIdx pages (0: off) */
    NvmeStat st;                       /* not saved */
    uint64_t rd_bytes, wr_bytes, rd_cmds, wr_cmds, bounced;   /* SMART log; not saved */
};
extern struct nvme_state nv;

void nvme_register(void);
int nvme_present(void);               /* this machine has the controller (-hd-bus nvme with a disk) */
void nvme_poll(void);
int nvme_busy(const char **why);       /* a snapshot must wait */
void nvme_stat(char *b, size_t n);     /* lock held: `stat`'s line, with a newline; "" without the controller */
void snap_save_nvme(SnapBuf *out);
int snap_load_nvme(SnapRd *r, int apply);
const char *snap_nvme_needed(void);

#endif /* VSLOP_DEV_DEV_NVME_H */
