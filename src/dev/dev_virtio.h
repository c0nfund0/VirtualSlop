/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_virtio.h - virtio 1.x over PCI ("modern" only), the transport for
 * virtio devices (dev_virtiofs.h; later virtio-serial). Written from the
 * OASIS virtio 1.2 specification, sections 2 (basic facilities), 4.1 (PCI)
 * and 2.7 (split virtqueues); no code from other emulators.
 *
 * Included by vslop_core.h after dev_pci.h. A device module fills in a
 * VirtioDev (its virtio device id, queues, device configuration bytes and
 * callbacks) and calls virtio_pci_add() from its pci_add_device() hook -
 * or, to make an existing PCI function a virtio device as well (the std-VGA
 * as virtio-vga, dev_virtio_gpu.h), sets `bar` to a free BAR and calls
 * virtio_pci_attach() on that function.
 *
 * What the guest sees, per device:
 *   PCI 1AF4:(1040h + virtio id), revision 01, subsystem 1AF4:1100 (the IDs
 *   QEMU gives modern-only devices; Windows' virtio-win INFs match them),
 *   interrupt pin A.
 *   BAR0 (or VirtioDev.bar), 64-bit memory, 16 KB:
 *     0000h  common configuration (virtio_pci_common_cfg, 38h bytes)
 *     0800h  ISR status (read clears)
 *     1000h  device-specific configuration
 *     1800h  queue notify: queue n at 1800h + 4n (notify_off_multiplier 4)
 *     2000h  MSI-X table, 3000h MSI-X pending bits
 *   capabilities: virtio vendor capabilities (common, ISR, device, notify)
 *   and MSI-X (one vector per queue plus one for configuration changes).
 *   A device may put its registers in a 32-bit BAR (bar32) and have one
 *   shared memory region in a 64-bit prefetchable BAR of its own (shm_*,
 *   capability type 8 at A0h: virtio-gpu's host-visible memory).
 *   No legacy I/O BAR and no VIRTIO_PCI_CAP_PCI_CFG window (neither Linux,
 *   OVMF nor virtio-win's VirtIOPCIModern.c uses it).
 *
 * Features offered: VIRTIO_F_VERSION_1 plus the device's own; a device may
 * add VIRTIO_F_RING_EVENT_IDX to its own (dev_virtio_net.h does), and the
 * transport then honours used_event/avail_event. Not offered: indirect
 * descriptors, packed rings, ACCESS_PLATFORM. Split virtqueues only.
 * Interrupts: MSI-X when the guest enables it, else INTx with the ISR
 * register.
 *
 * Batching (for devices that move many buffers, dev_virtio_net.h):
 * virtq_set_notify() turns the driver's kicks for a queue off while the
 * device works through it and on again afterwards (it then says whether
 * more arrived meanwhile); virtq_push_id() hands buffers back without an
 * interrupt and virtq_kick_guest() decides once, at the end of the batch,
 * whether the driver wants one. virtq_push() is both in one.
 *
 * Security (the guest writes every queue address and size, and the rings):
 *  - queue sizes must be powers of two no larger than the device maximum;
 *  - every ring access and buffer goes through gpa_ptr()/gpa_read() with
 *    the exact length, and only while bus mastering is on; the 2-byte ring
 *    fields the driver changes concurrently (indexes, flags, event words)
 *    through gpa_ld16()/gpa_st16(), one access each, never a copy that
 *    could tear (tests/test_guest_mem.sh checks);
 *  - a descriptor is read once into a local copy; `next` and the head
 *    index are checked against the queue size; a chain longer than the
 *    queue size is a loop; a writable descriptor followed by a readable one
 *    is refused; the available index may run ahead by at most the queue
 *    size;
 *  - anything malformed marks the device DEVICE_NEEDS_RESET (status bit 40h,
 *    with a configuration interrupt) and the device does no more work until
 *    the driver resets it. Nothing the guest writes makes vslop loop longer
 *    than one queue's worth of descriptors per chain, or allocate memory.
 * Buffers are not copied here: a chain is a list of guest ranges
 * (VioChain), and the device copies out of or into them with vio_read() /
 * vio_write(), which check each range again at the time of the copy.
 */
#ifndef VSLOP_DEV_DEV_VIRTIO_H
#define VSLOP_DEV_DEV_VIRTIO_H
#include "core/base.h"
#include "dev/dev_pci.h"
#include "core/snap_fmt.h"
#define VIRTIO_MAX_QUEUES 6
#define VIRTIO_DEVCFG_MAX 0x100u
#define VIRTIO_S_DRIVER_OK 0x04
#define VIRTIO_S_NEEDS_RST 0x40
#define VIRTIO_S_FAILED    0x80
#define VIRTIO_F_VERSION_1 (1ull << 32)
#define VIRTIO_F_RING_EVENT_IDX (1ull << 29)

/* descriptor flags */
#define VIRTQ_DESC_F_NEXT     1
#define VIRTQ_DESC_F_WRITE    2

typedef struct {
    uint16_t size, max_size;       /* size: what the driver chose; max_size: the device's limit */
    uint16_t msix;                 /* MSI-X vector, VIRTIO_NO_VECTOR = none */
    uint8_t enabled;
    uint64_t desc, avail, used;    /* guest-physical ring addresses */
    uint16_t last_avail;           /* next available ring entry to take */
    uint16_t used_idx;             /* vslop's own copy of the used index: never read back */
    uint16_t signalled;            /* used_idx when an interrupt was last considered (EVENT_IDX) */
} VirtQ;

/* One descriptor chain: device-readable ranges, then device-writable ones. */
typedef struct { uint64_t addr; uint32_t len; } VioSeg;
typedef struct {
    uint16_t head;
    uint32_t nrd, nwr;
    uint64_t rd_len, wr_len;       /* total bytes (at most 1024 * 4 GB: no overflow) */
    VioSeg seg[1024];              /* rd segments at [0, nrd), wr at [nrd, nrd + nwr) */
} VioChain;

typedef struct VirtioDev {
    /* set by the device module before virtio_pci_add() */
    uint8_t slot;                  /* PCI device number */
    uint16_t virtio_id;            /* 26 = file system ... */
    uint32_t class_rev;            /* PCI class code << 8 | revision (revision is forced to 1) */
    uint64_t dev_features;         /* device-specific feature bits (VERSION_1 is added) */
    int nq;
    uint16_t qmax[VIRTIO_MAX_QUEUES];
    uint8_t devcfg[VIRTIO_DEVCFG_MAX];
    uint32_t devcfg_len;
    int bar;                       /* BAR index of the virtio registers (0 unless attached to another function) */
    uint8_t doorbell;              /* 1: its notifies are doorbells (core/doorbell.h) by default (dev_virtio.c) */
    uint8_t bar32;                 /* 1: the registers in a 32-bit BAR (`bar` alone; frees bar + 1) */
    /* Optional: one shared memory region (virtio 1.2 4.1.4.7, the
     * VIRTIO_PCI_CAP_SHARED_MEMORY_CFG capability): shm_size bytes (a power
     * of two; 0 = none), id shm_id, the whole of 64-bit prefetchable BAR
     * shm_bar (and shm_bar + 1). The transport only says where the guest
     * put it: shm_moved(v, at) after every change (at 0 = unplaced, decoding
     * off, or a place that overlaps RAM, the firmware or the APICs). What is
     * in it is the device's (dev_virtio_gpu.c maps host memory there). */
    int shm_bar;
    uint8_t shm_id;
    uint64_t shm_size;
    uint64_t shm_at;               /* the transport's: the region's guest-physical address now, 0 = none */
    void (*shm_moved)(struct VirtioDev *v, uint64_t at);
    void (*queue_notify)(struct VirtioDev *v, int q);   /* the driver kicked queue q */
    void (*devcfg_write)(struct VirtioDev *v, uint32_t off, int sz, uint64_t val);   /* NULL: read-only */
    void (*dev_reset)(struct VirtioDev *v);             /* device reset (status 0 or machine reset) */
    void *ctx;
    uint64_t *irq_count;           /* optional: queue interrupts raised are counted here (VSLOP_DEBUG=net) */
    /* transport state */
    PciFn *pci;
    PciMsix msix;
    int mmio_h;
    uint64_t drv_features;
    uint32_t dfsel, gfsel;
    uint8_t status, isr, cfg_gen;
    uint16_t msix_config, qsel;
    VirtQ q[VIRTIO_MAX_QUEUES];
    int bad_warned;
    /* the last ring operations, printed when the device breaks (vio_bad()):
     * op 'P' popped, 'U' used (handed back), 'R' pops rolled back to idx */
    struct { char op; uint8_t qi; uint16_t idx, head; uint32_t len; } hist[64];
    uint32_t hist_n;
    int db[VIRTIO_MAX_QUEUES];     /* each queue's notify doorbell (core/doorbell.h): slot + 1, 0 = none */
} VirtioDev;
void vio_hist(VirtioDev *v, char op, int qi, uint16_t idx, uint16_t head, uint32_t len);
int vio_dma_ok(const VirtioDev *v);
/* The driver broke the rules: DEVICE_NEEDS_RESET, no more work until it resets the device. */
void vio_bad(VirtioDev *v, const char *why);
void vio_irq_config(VirtioDev *v);
void vio_reset(VirtioDev *v);
int virtq_pop(VirtioDev *v, int qi, VioChain *c);
uint64_t vio_read(const VirtioDev *v, const VioChain *c, uint64_t off, void *dst, uint64_t n);
uint64_t vio_write(const VirtioDev *v, const VioChain *c, uint64_t off, const void *src, uint64_t n);
void virtq_push_id(VirtioDev *v, int qi, uint16_t head, uint32_t written);
void virtq_kick_guest(VirtioDev *v, int qi);
void virtq_push(VirtioDev *v, int qi, const VioChain *c, uint32_t written);
uint16_t virtq_avail_n(const VirtioDev *v, int qi);
int virtq_set_notify(VirtioDev *v, int qi, int on);
void vio_cfg_written(PciFn *f);
void virtio_pci_attach(VirtioDev *v, PciFn *f);
void virtio_pci_add(VirtioDev *v);
void virtio_register(VirtioDev *v);
void snap_put_vio(SnapBuf *b, const VirtioDev *v);
int snap_get_vio(SnapRd *r, VirtioDev *t, const VirtioDev *v);
void snap_vio_apply(VirtioDev *v, const VirtioDev *t);

#endif /* VSLOP_DEV_DEV_VIRTIO_H */
