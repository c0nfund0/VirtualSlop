/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_virtio_blk.h - the hard disk on virtio-blk (-hd-bus virtio). Written
 * from the OASIS virtio 1.2 specification, section 5.2 (block device); no
 * code from other emulators. Included by vslop_core.h after dev_virtio.h.
 *
 * Why: AHCI costs a handful of register accesses (VM exits, 5-8 us each on
 * WHP) per command; a virtio driver puts its requests in memory and kicks
 * once per batch (or not at all while vslop is still working through the
 * queue).
 *
 * What the guest sees: PCI 00:07.0, 1AF4:1042, class 0100h (mass storage),
 * dev_virtio.h's modern transport (BAR0, MSI-X). Linux's virtio_blk,
 * OVMF's VirtioBlkDxe and virtio-win's viostor drive it.
 *   features: SIZE_MAX (VBLK_SEG_SIZE), SEG_MAX (VBLK_SEG_MAX), BLK_SIZE
 *   (512), TOPOLOGY (4 KB physical blocks), FLUSH (host_flush() of the
 *   image), DISCARD and WRITE_ZEROES (writable disks only; host_punch() /
 *   vdi_discard() as the ATA TRIM path), RO (read-only images), EVENT_IDX.
 *   Not: MQ (one request queue of VBLK_QSIZE), GEOMETRY, CONFIG_WCE,
 *   SECURE_ERASE, LIFETIME, zoned devices, indirect descriptors.
 *   Requests: IN, OUT, FLUSH, GET_ID (serial "VSLOP-VD-0001"), DISCARD,
 *   WRITE_ZEROES; anything else gets VIRTIO_BLK_S_UNSUPP.
 * Requests go through the disk layer (bios_disk.h: disk_rw(),
 * disk_write_hold(), disk_discard(), disk_flush()), so raw images, VDIs and
 * VirtualBox snapshot chains all work. The built-in BIOS keeps serving
 * INT 13h from the same image, so a BIOS boot loader still finds the disk;
 * the OS then needs a virtio-blk driver.
 *
 * Disk full (disk_guard.h): a write the host refuses with -werror stop is
 * held - the request is not completed, the queue stops behind it, the
 * machine pauses - and is run again whole by the retry. A failed FLUSH is
 * held the same way (a guest file system that sees a flush fail gives up).
 *
 * Security (the guest writes the rings, every header and every range):
 *  - dev_virtio.h's checks on queues and chains apply;
 *  - the 16-byte header and every discard/write-zeroes range are read once
 *    into local copies; sector + count is checked against the disk without
 *    a sum that can wrap; data lengths must be whole sectors and at most
 *    VBLK_REQ_MAX bytes (else VIRTIO_BLK_S_IOERR);
 *  - a request without a 16-byte header or a status byte marks the device
 *    DEVICE_NEEDS_RESET;
 *  - per kick at most VBLK_KICK_BYTES of data (at least one request) under
 *    the device lock; the rest waits for the next machine_poll() (SEC-006),
 *    or on the worker for its next pass (the lock let go in between);
 *  - memory: one VBLK_BOUNCE buffer, used only when a guest buffer is not
 *    whole sectors; otherwise data moves straight between the image and
 *    guest memory.
 * Who runs requests (0.7, docs/DISK_LOCKING.md): each device has a worker
 * thread. A notify (the guest's register write on a vCPU, or the doorbell
 * thread) only wakes it, so the vCPU goes straight back to the guest. The
 * worker takes the device lock, pops a request and checks it, resolves its
 * guest ranges and asks disk_io_may(); then lets go of the lock for the
 * host I/O itself (disk_io_*(): reads, writes, flushes, VDI block
 * allocation, discard, write zeroes), takes it back and answers through
 * the used ring and the queue's interrupt as before. One request at a
 * time, in queue order, so a FLUSH runs only after every write answered
 * before it is in the image. A request whose buffers are not whole sectors
 * (the bounce buffer) still runs under the lock. A device reset while the
 * worker has let go drops the request (gen) and waits for its transfer
 * into guest memory (dma); snapshots wait for the worker to be idle
 * (vblk_quiesce(), the vCPUs parked). Without a thread (host_thread()
 * failed, the tests' stub platforms, VSLOP_DEBUG=diskinline) every request
 * runs inside the notify under the lock, as before.
 * Snapshots: the transport (section VBK0) between requests; refused while
 * a request is held or work is left for the next poll.
 */
#ifndef VSLOP_DEV_DEV_VIRTIO_BLK_H
#define VSLOP_DEV_DEV_VIRTIO_BLK_H
#include "core/base.h"
#include "bios/bios_disk.h"
#include "dev/dev_virtio.h"
#include "core/snap_fmt.h"

#define VBLK_SLOT        7
#define VBLK_QSIZE       256
#define VBLK_SEG_MAX     (VBLK_QSIZE - 2u)      /* data descriptors per request (header and status take two) */
#define VBLK_SEG_SIZE    (256u << 10)           /* size_max */
#define VBLK_REQ_MAX     (64u << 20)            /* data bytes in one request (>= SEG_MAX * SEG_SIZE) */
#define VBLK_KICK_BYTES  (32u << 20)            /* data moved per kick or poll before the rest waits */
#define VBLK_BOUNCE      (1u << 20)
#define VBLK_DISCARD_SEG 64u                    /* max_discard_seg, max_write_zeroes_seg */
#define VBLK_DISCARD_MAX (1u << 22)             /* sectors per discard range (2 GB) */
#define VBLK_WZ_MAX      (1u << 16)             /* sectors per write-zeroes range (32 MB) */
#define VBLK_WK_IRQ_EVERY 8                     /* the worker interrupts the guest at least every 8 answers */

#define VBLK_F_SIZE_MAX     (1ull << 1)
#define VBLK_F_SEG_MAX      (1ull << 2)
#define VBLK_F_RO           (1ull << 5)
#define VBLK_F_BLK_SIZE     (1ull << 6)
#define VBLK_F_FLUSH        (1ull << 9)
#define VBLK_F_TOPOLOGY     (1ull << 10)
#define VBLK_F_DISCARD      (1ull << 13)
#define VBLK_F_WRITE_ZEROES (1ull << 14)

#define VBLK_T_IN           0
#define VBLK_T_OUT          1
#define VBLK_T_FLUSH        4
#define VBLK_T_GET_ID       8
#define VBLK_T_DISCARD      11
#define VBLK_T_WRITE_ZEROES 13
#define VBLK_S_OK           0
#define VBLK_S_IOERR        1
#define VBLK_S_UNSUPP       2

struct vb_state {
    VirtioDev v;
    Disk *disk;                        /* &hd while the device exists */
    VioChain ch;                       /* the request being run (kept while held) */
    VioSeg rng[1024];                  /* its data ranges in guest memory */
    uint8_t *rp[1024];                 /* the same as host pointers (resolved under the lock) */
    uint8_t *bounce;                   /* VBLK_BOUNCE bytes, made at the first need */
    int held;                          /* ch is a write the host refused: run again by the retry */
    int more;                          /* requests left for the next poll (the kick's budget ran out) */
    uint64_t reqs, notifies, bounced;
    /* the worker (above); all under the device lock except the atomics */
    void *wk_evt;                      /* its wake-up; NULL = no worker: requests run inline */
    atom_t wk_kick;                    /* the queue has news for it */
    atom_t gen;                        /* +1 at each reset and snapshot load */
    atom_t dma;                        /* the worker is in a read or write without the lock: guest memory in use */
    int npin;                          /* rng[]'s ranges pinned meanwhile (vblk_pin()) */
    int wk_run;                        /* the worker is in a pass (it may have let go of the lock) */
    uint64_t wk_passes, wk_unlocked;   /* passes, requests whose I/O ran without the lock */
};
extern struct vb_state vb;

/* -hd-bus ide|ahci|virtio|nvme; 1 = taken (and *i moved past the value), 0 = not
 * this option; dies on a bad value. */
/* -hd-bus ide|ahci|virtio|nvme, and -virtio-blk-empty: the device with an empty,
 * read-only disk while the hard disk stays on AHCI/IDE - so Windows, still
 * starting from its SATA disk, installs viostor on a virtio-blk device it
 * has seen; a boot driver registered for a device Windows never had is not
 * enough (WHP, Windows 11 23H2: INACCESSIBLE_BOOT_DEVICE). Ignored when the
 * hard disk is on virtio-blk itself. */
extern int g_vblk_empty;
int vblk_option(int argc, char **argv, int *i);
#define VBLK_USAGE \
    "  -hd-bus B the controller -hda is on: ide, ahci (SATA), virtio (virtio-blk:\n" \
    "            fewest VM exits; Linux has the driver, Windows needs viostor from\n" \
    "            -guest-tools first) or nvme (NVMe: Windows 10/11 and Linux have the\n" \
    "            driver). Default: ahci with -bios, else ide (-ahci/-ide)\n" \
    "  -virtio-blk-empty  an empty read-only virtio-blk disk beside an AHCI/IDE hard\n" \
    "            disk, so Windows sets up viostor before -hd-bus virtio (README)\n"
/* d (a disk on virtio-blk) was made larger (lock held; a worker may be
 * in a request, but not in its host I/O: disk_grow_live() waited; none is
 * held, disk_hold): the capacity, the configuration generation and the
 * configuration-change interrupt. 1 = a running driver was told; 0 = none
 * runs yet (it reads the capacity when it starts). */
int vblk_disk_grown(const Disk *d);
int vblk_busy(const char **why);       /* a snapshot must wait */
void vblk_exit_wait(void);             /* machine_save_state(): the workers' host calls run to their end */
int vblk_quiesce(void);                /* no lock, vCPUs parked: wait until the workers are idle; 0 = not in time */
void vblk_poll(void);
void virtio_blk_register(void);
void snap_save_vblk(SnapBuf *out);
int snap_load_vblk(SnapRd *r, int apply);
void snap_save_vblkx(SnapBuf *out);    /* -drive's extra devices (section VBX0) */
int snap_load_vblkx(SnapRd *r, int apply);
const char *snap_vblkx_needed(void);

#endif /* VSLOP_DEV_DEV_VIRTIO_BLK_H */
