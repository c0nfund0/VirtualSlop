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
 *   firmware slot, changed namespace list), Set/Get Features (arbitration, power management,
 *   temperature threshold, error recovery, volatile write cache, number of
 *   queues, interrupt coalescing and vector configuration, write
 *   atomicity, asynchronous event configuration), Abort (never aborts),
 *   Asynchronous Event Request (one event: Namespace Attribute Changed,
 *   when the owner made the disk larger, nvme_disk_grown(), and the guest
 *   enabled the notice in feature 0Bh).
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
 * Commands run on the controller's worker thread (0.7,
 * docs/DISK_LOCKING.md), as virtio-blk's do: a doorbell write only wakes
 * it. It takes the device lock, takes the next command, checks it and
 * resolves its PRPs, lets go of the lock for the host I/O (disk_io_*():
 * reads, writes, flushes - FUA and Flush -, Write Zeroes, deallocate),
 * takes it back and posts the completion and the interrupt (at least every
 * NVME_WK_IRQ_EVERY completions). One command at a time, admin queue
 * first, then the I/O queues in turn, so a Flush runs after every write
 * completed before it. Data moves straight between the image and the
 * guest's pages; through one bounce buffer of NVME_XFER_MAX bytes when a
 * page holds part of a sector, and then under the lock. A controller
 * reset (or the deletion of the command's queue) while the worker has let
 * go drops the command (gen) and waits for its transfer into guest memory
 * (dma); snapshots wait for the worker to be idle (nvme_quiesce()).
 * Without a thread (the tests' stub platforms, VSLOP_DEBUG=diskinline)
 * commands run during the doorbell write under the lock, as before.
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
 * command is held or work is left for the next poll.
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
#define NVME_WK_IRQ_EVERY 8                     /* the worker interrupts at least every 8 completions */
#define NVME_SNAP_VERSION 2                     /* section NVM0's newest layout (1 is still written: dev_nvme.c) */

typedef struct { uint64_t base; uint32_t size, head, tail; uint16_t cqid; uint8_t on; } NvmeSq;
typedef struct { uint64_t base; uint32_t size, head, tail; uint16_t iv; uint8_t on, ien, phase, irq_due; } NvmeCq;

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
    uint8_t ns_changed;                /* the disk grew: log page 04h names the namespace until it is read */
    uint8_t ns_sent;                   /* its event was sent: no other until the log is read */
    uint8_t held;                      /* held_cmd waits for the retry (disk_guard.h) */
    uint16_t held_sq;
    uint8_t held_cmd[64];
    int more;                          /* commands left for the next poll */
    uint8_t *bounce;                   /* NVME_XFER_MAX bytes, made at the first need */
    uint64_t rd_bytes, wr_bytes, rd_cmds, wr_cmds, bounced;   /* SMART log; not saved */
    /* the worker (above); under the device lock except the atomics; not saved */
    void *wk_evt;                      /* its wake-up; NULL = no worker: commands run inline */
    atom_t wk_kick;                    /* a doorbell (or the poll) has news for it */
    atom_t gen;                        /* +1 at each controller reset, snapshot load, deletion of wk_sq */
    atom_t dma;                        /* the worker is in a read or write without the lock: guest memory in use */
    int npin;                          /* its ranges pinned meanwhile (nv_pin()) */
    uint8_t shn;                       /* CC.SHN's flush: 1 due, 2 under way */
    int wk_run;                        /* the worker is in a pass (it may have let go of the lock) */
    uint16_t wk_sq;                    /* the queue of the command being run */
    uint64_t wk_passes, wk_unlocked;
};
extern struct nvme_state nv;

void nvme_register(void);
int nvme_present(void);               /* this machine has the controller (-hd-bus nvme with a disk) */
void nvme_poll(void);
/* The disk (-hda's, nv.disk->nsec) was made larger (lock held). The worker
 * may be in a command, but not in its host I/O (disk_grow_live() waited),
 * and none is held (disk_hold). 1 = the guest enabled the notice: its driver is told
 * now, or as soon as it has an event request outstanding. 0 = it did not,
 * or runs no driver yet: it sees the size when it next identifies the
 * namespace (a rescan, a restart). */
int nvme_disk_grown(void);
int nvme_busy(const char **why);       /* a snapshot must wait */
void nvme_exit_wait(void);             /* machine_save_state(): the worker's host call runs to its end */
int nvme_quiesce(void);                /* no lock, vCPUs parked: wait until the worker is idle; 0 = not in time */
void snap_save_nvme(SnapBuf *out);
int snap_load_nvme(SnapRd *r, int apply);
const char *snap_nvme_needed(void);

#endif /* VSLOP_DEV_DEV_NVME_H */
