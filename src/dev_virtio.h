/* SPDX-License-Identifier: GPL-2.0-or-later */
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

#define VIRTIO_MAX_QUEUES 4
#define VIRTIO_BAR_SIZE   0x4000u
#define VIRTIO_COMMON     0x0000u
#define VIRTIO_ISR        0x0800u
#define VIRTIO_DEVCFG     0x1000u
#define VIRTIO_DEVCFG_MAX 0x100u
#define VIRTIO_NOTIFY     0x1800u
#define VIRTIO_MSIX_TAB   0x2000u
#define VIRTIO_MSIX_PBA   0x3000u
#define VIRTIO_NO_VECTOR  0xFFFFu

/* device status bits */
#define VIRTIO_S_ACK       0x01
#define VIRTIO_S_DRIVER    0x02
#define VIRTIO_S_DRIVER_OK 0x04
#define VIRTIO_S_FEAT_OK   0x08
#define VIRTIO_S_NEEDS_RST 0x40
#define VIRTIO_S_FAILED    0x80
#define VIRTIO_F_VERSION_1 (1ull << 32)
#define VIRTIO_F_RING_EVENT_IDX (1ull << 29)

/* descriptor flags */
#define VIRTQ_DESC_F_NEXT     1
#define VIRTQ_DESC_F_WRITE    2
#define VIRTQ_DESC_F_INDIRECT 4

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
} VirtioDev;
static void vio_hist(VirtioDev *v, char op, int qi, uint16_t idx, uint16_t head, uint32_t len)
{
    uint32_t i = v->hist_n++ % 64;
    v->hist[i].op = op; v->hist[i].qi = (uint8_t)qi; v->hist[i].idx = idx; v->hist[i].head = head; v->hist[i].len = len;
}

static void vio_fence(void) { static volatile atom_t f; ATOM_XCHG(&f, 0); }   /* full barrier */

static int vio_dma_ok(const VirtioDev *v) { return v->pci && (v->pci->cfg[0x04] & 4); }

/* ---- interrupts */
static void vio_intx_update(VirtioDev *v)
{
    if (!v->pci) return;
    if (pci_msix_on(v->pci)) { pci_irq(v->pci, 0); return; }
    pci_irq(v->pci, v->isr != 0);
}
static void vio_irq_queue(VirtioDev *v, int qi)
{
    if (v->irq_count) (*v->irq_count)++;
    if (pci_msix_on(v->pci)) {
        if (v->q[qi].msix != VIRTIO_NO_VECTOR) pci_msix_send(&v->msix, v->q[qi].msix);
        return;
    }
    v->isr |= 1;
    vio_intx_update(v);
}
static void vio_irq_config(VirtioDev *v)
{
    if (pci_msix_on(v->pci)) {
        if (v->msix_config != VIRTIO_NO_VECTOR) pci_msix_send(&v->msix, v->msix_config);
        return;
    }
    v->isr |= 2;
    vio_intx_update(v);
}

/* The driver broke the rules: no more work until it resets the device. */
static void vio_bad(VirtioDev *v, const char *why)
{
    if (v->status & VIRTIO_S_NEEDS_RST) return;
    if (!v->bad_warned++) {
        fprintf(stderr, "vslop: virtio device %02X: %s; device needs reset\n", v->slot, why);
        for (int qi = 0; qi < v->nq; qi++) {   /* where each queue stood, as vslop and the driver see it */
            const VirtQ *q = &v->q[qi];
            uint16_t aidx = 0, uidx = 0;
            if (!q->enabled) continue;
            gpa_ld16(q->avail + 2, &aidx); gpa_ld16(q->used + 2, &uidx);
            fprintf(stderr, "  queue %d: size %u, taken up to %u (driver's available index %u), used %u (in memory %u)\n",
                    qi, q->size, q->last_avail, aidx, q->used_idx, uidx);
        }
        uint32_t n = v->hist_n < 64 ? v->hist_n : 64;
        fprintf(stderr, "  last %u ring operations, oldest first (P popped at idx, U used at idx, R rolled back to idx):\n ", n);
        for (uint32_t k = 0; k < n; k++) {
            uint32_t i = (v->hist_n - n + k) % 64;
            fprintf(stderr, " %c%u:%u/%u/%u", v->hist[i].op, v->hist[i].qi, v->hist[i].idx, v->hist[i].head, v->hist[i].len);
            if (k % 8 == 7) fprintf(stderr, "\n ");
        }
        fprintf(stderr, "\n");
    }
    v->status |= VIRTIO_S_NEEDS_RST;
    vio_irq_config(v);
}

/* ---- reset */
static void vio_reset(VirtioDev *v)
{
    v->drv_features = 0; v->dfsel = v->gfsel = 0;
    v->status = 0; v->isr = 0; v->qsel = 0;
    v->msix_config = VIRTIO_NO_VECTOR;
    v->cfg_gen++;
    for (int i = 0; i < VIRTIO_MAX_QUEUES; i++) {
        VirtQ *q = &v->q[i];
        memset(q, 0, sizeof *q);
        q->max_size = i < v->nq ? v->qmax[i] : 0;
        q->size = q->max_size;
        q->msix = VIRTIO_NO_VECTOR;
    }
    if (v->pci) vio_intx_update(v);
    if (v->dev_reset) v->dev_reset(v);
}

/* ---- virtqueues */
/* Take the next available chain of queue qi into *c. 1 = a chain, 0 = none
 * (or the device is not running), -1 = malformed (device marked broken). */
static int virtq_pop(VirtioDev *v, int qi, VioChain *c)
{
    if (qi < 0 || qi >= v->nq) return 0;
    VirtQ *q = &v->q[qi];
    if (!q->enabled || !q->size || !(v->status & VIRTIO_S_DRIVER_OK) || (v->status & VIRTIO_S_NEEDS_RST) ||
        !vio_dma_ok(v)) return 0;
    uint16_t aidx;
    if (!gpa_ld16(q->avail + 2, &aidx)) { vio_bad(v, "available ring outside RAM"); return -1; }
    uint16_t ahead = (uint16_t)(aidx - q->last_avail);
    if (!ahead) return 0;
    if (ahead > q->size) { vio_bad(v, "available index ran ahead of the queue"); return -1; }
    vio_fence();   /* the ring entry after the index that published it */
    uint16_t head;
    if (!gpa_ld16(q->avail + 4 + 2ull * (q->last_avail & (q->size - 1)), &head)) {
        vio_bad(v, "available ring outside RAM"); return -1;
    }
    if (head >= q->size) { vio_bad(v, "descriptor index out of range"); return -1; }
    c->head = head; c->nrd = c->nwr = 0; c->rd_len = c->wr_len = 0;
    uint16_t i = head;
    for (uint32_t n = 0;; n++) {
        if (n >= q->size || n >= sizeof c->seg / sizeof c->seg[0]) { vio_bad(v, "descriptor chain loops"); return -1; }
        uint8_t d[16];   /* read once; only this copy is used */
        if (!gpa_read(q->desc + 16ull * i, d, 16)) { vio_bad(v, "descriptor table outside RAM"); return -1; }
        uint64_t addr; uint32_t len; uint16_t flags, next;
        memcpy(&addr, d, 8); memcpy(&len, d + 8, 4); memcpy(&flags, d + 12, 2); memcpy(&next, d + 14, 2);
        if (flags & VIRTQ_DESC_F_INDIRECT) { vio_bad(v, "indirect descriptor (not offered)"); return -1; }
        if (len && !gpa_ptr(addr, len)) { vio_bad(v, "buffer outside RAM"); return -1; }
        if (len) {
            if (flags & VIRTQ_DESC_F_WRITE) {
                c->seg[c->nrd + c->nwr].addr = addr; c->seg[c->nrd + c->nwr].len = len;
                c->nwr++; c->wr_len += len;
            } else {
                if (c->nwr) { vio_bad(v, "readable buffer after a writable one"); return -1; }
                c->seg[c->nrd].addr = addr; c->seg[c->nrd].len = len;
                c->nrd++; c->rd_len += len;
            }
        } else if (!(flags & VIRTQ_DESC_F_WRITE) && c->nwr) { vio_bad(v, "readable buffer after a writable one"); return -1; }
        if (!(flags & VIRTQ_DESC_F_NEXT)) break;
        if (next >= q->size) { vio_bad(v, "descriptor index out of range"); return -1; }
        i = next;
    }
    vio_hist(v, 'P', qi, q->last_avail, head, (uint32_t)(c->wr_len ? c->wr_len : c->rd_len));
    q->last_avail++;
    return 1;
}

/* Copy n bytes at offset `off` of the chain's readable part to dst; returns
 * the bytes copied (fewer if the chain is shorter or memory went away). */
static uint64_t vio_read(const VirtioDev *v, const VioChain *c, uint64_t off, void *dst, uint64_t n)
{
    uint64_t done = 0;
    if (!vio_dma_ok(v)) return 0;
    for (uint32_t s = 0; s < c->nrd && done < n; s++) {
        uint64_t l = c->seg[s].len;
        if (off >= l) { off -= l; continue; }
        uint64_t k = l - off;
        if (k > n - done) k = n - done;
        const uint8_t *g = gpa_ptr(c->seg[s].addr + off, k);   /* addr + off < addr + len: checked at pop */
        if (!g) break;
        memcpy((uint8_t *)dst + done, g, (size_t)k);
        done += k; off = 0;
    }
    return done;
}
/* Copy n bytes into the chain's writable part at offset `off`. */
static uint64_t vio_write(const VirtioDev *v, const VioChain *c, uint64_t off, const void *src, uint64_t n)
{
    uint64_t done = 0;
    if (!vio_dma_ok(v)) return 0;
    for (uint32_t s = c->nrd; s < c->nrd + c->nwr && done < n; s++) {
        uint64_t l = c->seg[s].len;
        if (off >= l) { off -= l; continue; }
        uint64_t k = l - off;
        if (k > n - done) k = n - done;
        uint8_t *g = gpa_ptr(c->seg[s].addr + off, k);
        if (!g) break;
        memcpy(g, (const uint8_t *)src + done, (size_t)k);
        done += k; off = 0;
    }
    return done;
}

static int vio_event_idx(const VirtioDev *v) { return (v->drv_features & VIRTIO_F_RING_EVENT_IDX) != 0; }

/* Hand back the chain whose head is `head`, with `written` bytes (at most
 * wr_len, the chain's writable size) in its writable part; no interrupt:
 * virtq_kick_guest() decides that once the batch is done. */
static void virtq_push_id(VirtioDev *v, int qi, uint16_t head, uint32_t written)
{
    VirtQ *q = &v->q[qi];
    if (!q->enabled || !q->size || !vio_dma_ok(v)) return;
    uint8_t e[8];
    uint32_t id = head;
    memcpy(e, &id, 4); memcpy(e + 4, &written, 4);
    if (!gpa_write(q->used + 4 + 8ull * (q->used_idx & (q->size - 1)), e, 8)) { vio_bad(v, "used ring outside RAM"); return; }
    vio_fence();   /* the element before the index that publishes it */
    vio_hist(v, 'U', qi, q->used_idx, head, written);
    q->used_idx++;
    if (!gpa_st16(q->used + 2, q->used_idx)) { vio_bad(v, "used ring outside RAM"); return; }
}

/* Buffers were handed back: interrupt the driver unless it said it does not
 * want one (VIRTQ_AVAIL_F_NO_INTERRUPT; with EVENT_IDX, used_event). */
static void virtq_kick_guest(VirtioDev *v, int qi)
{
    VirtQ *q = &v->q[qi];
    if (!q->enabled || !q->size || !vio_dma_ok(v) || q->signalled == q->used_idx) return;
    vio_fence();   /* the used index out before the driver's word on interrupts is read */
    uint16_t old = q->signalled, now = q->used_idx;
    q->signalled = now;
    if (vio_event_idx(v)) {
        uint16_t ev;
        if (!gpa_ld16(q->avail + 4 + 2ull * q->size, &ev)) { vio_bad(v, "available ring outside RAM"); return; }
        if ((uint16_t)(now - ev - 1) < (uint16_t)(now - old)) vio_irq_queue(v, qi);   /* vring_need_event */
        return;
    }
    uint16_t aflags = 0;
    gpa_ld16(q->avail, &aflags);
    if (!(aflags & 1)) vio_irq_queue(v, qi);   /* VIRTQ_AVAIL_F_NO_INTERRUPT */
}

/* Hand a chain back with `written` bytes in its writable part; raises the
 * queue's interrupt unless the driver suppressed it. */
static void virtq_push(VirtioDev *v, int qi, const VioChain *c, uint32_t written)
{
    if (written > c->wr_len) written = (uint32_t)c->wr_len;
    virtq_push_id(v, qi, c->head, written);
    virtq_kick_guest(v, qi);
}

/* Buffers waiting in queue qi (0 if it is not running). */
static uint16_t virtq_avail_n(const VirtioDev *v, int qi)
{
    if (qi < 0 || qi >= v->nq) return 0;
    const VirtQ *q = &v->q[qi];
    uint16_t aidx;
    if (!q->enabled || !q->size || !vio_dma_ok(v) || !gpa_ld16(q->avail + 2, &aidx)) return 0;
    uint16_t n = (uint16_t)(aidx - q->last_avail);
    return n > q->size ? 0 : n;   /* virtq_pop() reports the bad index */
}

/* Ask the driver to kick queue qi for new buffers (on) or not to bother
 * (off): VIRTQ_USED_F_NO_NOTIFY, or with EVENT_IDX avail_event (off: left
 * behind, where the driver's index never crosses it). Only a hint to the
 * driver either way. After turning kicks on, returns 1 if buffers arrived
 * before the driver could have seen it: the caller must look again, or a
 * buffer would wait for a kick that never comes. */
static int virtq_set_notify(VirtioDev *v, int qi, int on)
{
    if (qi < 0 || qi >= v->nq) return 0;
    VirtQ *q = &v->q[qi];
    if (!q->enabled || !q->size || !vio_dma_ok(v)) return 0;
    if (vio_event_idx(v)) {
        uint16_t ev = on ? q->last_avail : (uint16_t)(q->last_avail - 1);
        if (!gpa_st16(q->used + 4 + 8ull * q->size, ev)) { vio_bad(v, "used ring outside RAM"); return 0; }
    } else {
        uint16_t fl = on ? 0 : 1;
        if (!gpa_st16(q->used, fl)) { vio_bad(v, "used ring outside RAM"); return 0; }
    }
    if (!on) return 0;
    vio_fence();   /* our word out before the driver's index is read again */
    return virtq_avail_n(v, qi) != 0;
}

/* ---- the common configuration structure */
static uint32_t vio_common_rd32(VirtioDev *v, uint32_t off)
{
    VirtQ *q = v->qsel < VIRTIO_MAX_QUEUES ? &v->q[v->qsel] : NULL;
    uint64_t feat = v->dev_features | VIRTIO_F_VERSION_1;
    switch (off) {
    case 0x00: return v->dfsel;
    case 0x04: return v->dfsel == 0 ? (uint32_t)feat : v->dfsel == 1 ? (uint32_t)(feat >> 32) : 0;
    case 0x08: return v->gfsel;
    case 0x0C: return v->gfsel == 0 ? (uint32_t)v->drv_features : v->gfsel == 1 ? (uint32_t)(v->drv_features >> 32) : 0;
    case 0x10: return v->msix_config | (uint32_t)v->nq << 16;
    case 0x14: return v->status | (uint32_t)v->cfg_gen << 8 | (uint32_t)v->qsel << 16;
    case 0x18: return q ? (q->size | (uint32_t)q->msix << 16) : VIRTIO_NO_VECTOR << 16;
    case 0x1C: return q ? (q->enabled | (uint32_t)v->qsel << 16) : 0;   /* enable, notify_off = queue index */
    case 0x20: return q ? (uint32_t)q->desc : 0;
    case 0x24: return q ? (uint32_t)(q->desc >> 32) : 0;
    case 0x28: return q ? (uint32_t)q->avail : 0;
    case 0x2C: return q ? (uint32_t)(q->avail >> 32) : 0;
    case 0x30: return q ? (uint32_t)q->used : 0;
    case 0x34: return q ? (uint32_t)(q->used >> 32) : 0;
    default: return 0;
    }
}

static void vio_set_status(VirtioDev *v, uint8_t s)
{
    if (!s) { vio_reset(v); return; }
    if ((s & VIRTIO_S_FEAT_OK) && !(v->status & VIRTIO_S_FEAT_OK)) {
        uint64_t offered = v->dev_features | VIRTIO_F_VERSION_1;
        /* only what was offered, and VERSION_1 (there is no legacy interface) */
        if ((v->drv_features & ~offered) || !(v->drv_features & VIRTIO_F_VERSION_1)) s &= (uint8_t)~VIRTIO_S_FEAT_OK;
    }
    v->status = (uint8_t)(s | (v->status & VIRTIO_S_NEEDS_RST));
}

static void vio_queue_enable(VirtioDev *v, VirtQ *q)
{
    if (q->enabled) return;
    if (!q->size || (q->size & (q->size - 1)) || q->size > q->max_size) { vio_bad(v, "bad queue size"); return; }
    if ((q->desc & 15) || (q->avail & 1) || (q->used & 3)) { vio_bad(v, "misaligned queue"); return; }
    q->enabled = 1;
    q->last_avail = 0; q->used_idx = 0; q->signalled = 0;
}

/* One field write. 64-bit fields take two 32-bit halves or one 64-bit
 * access; anything else that is not a whole field is ignored. */
static void vio_common_wr(VirtioDev *v, uint32_t off, int sz, uint64_t val)
{
    VirtQ *q = v->qsel < v->nq ? &v->q[v->qsel] : NULL;
    int locked = q && q->enabled;   /* a live queue's set-up cannot change (spec 4.1.4.3.2) */
    uint32_t x = (uint32_t)val;
    if (sz == 8 && (off == 0x20 || off == 0x28 || off == 0x30)) {
        if (!q || locked) return;
        if (off == 0x20) q->desc = val; else if (off == 0x28) q->avail = val; else q->used = val;
        return;
    }
    if (sz == 4) switch (off) {
        case 0x00: v->dfsel = x; return;
        case 0x08: v->gfsel = x; return;
        case 0x0C:
            if (v->status & VIRTIO_S_FEAT_OK) return;
            if (v->gfsel == 0) v->drv_features = (v->drv_features & ~0xFFFFFFFFull) | x;
            else if (v->gfsel == 1) v->drv_features = (v->drv_features & 0xFFFFFFFFull) | (uint64_t)x << 32;
            return;
        case 0x20: if (q && !locked) q->desc  = (q->desc  & ~0xFFFFFFFFull) | x; return;
        case 0x24: if (q && !locked) q->desc  = (q->desc  & 0xFFFFFFFFull) | (uint64_t)x << 32; return;
        case 0x28: if (q && !locked) q->avail = (q->avail & ~0xFFFFFFFFull) | x; return;
        case 0x2C: if (q && !locked) q->avail = (q->avail & 0xFFFFFFFFull) | (uint64_t)x << 32; return;
        case 0x30: if (q && !locked) q->used  = (q->used  & ~0xFFFFFFFFull) | x; return;
        case 0x34: if (q && !locked) q->used  = (q->used  & 0xFFFFFFFFull) | (uint64_t)x << 32; return;
        default: return;
    }
    if (sz == 2) switch (off) {
        case 0x10: v->msix_config = (uint16_t)(x < (uint32_t)v->msix.nvec ? x : VIRTIO_NO_VECTOR); return;
        case 0x16: v->qsel = (uint16_t)x; return;
        case 0x18:
            if (q && !locked) q->size = (uint16_t)x;
            return;
        case 0x1A: if (q) q->msix = (uint16_t)(x < (uint32_t)v->msix.nvec ? x : VIRTIO_NO_VECTOR); return;
        case 0x1C: if (q && (x & 1)) vio_queue_enable(v, q); return;   /* writing 0 is not allowed: ignored */
        default: return;
    }
    if (sz == 1 && off == 0x14) vio_set_status(v, (uint8_t)x);
}

/* ---- BAR0 */
static uint64_t vio_mmio_rd(void *ctx, uint64_t a, int sz)
{
    VirtioDev *v = ctx;
    uint64_t base = pci_bar_addr(v->pci, v->bar), off = a - base, r = 0;
    if (!base || a < base || off >= VIRTIO_BAR_SIZE) return ~0ull;
    if (pci_msix_mmio(&v->msix, off, sz, &r, 0)) return r;
    if (off < VIRTIO_COMMON + 0x38) {
        /* any size: assemble from the 32-bit fields */
        for (int i = 0; i < sz; i++) {
            uint32_t o = (uint32_t)off + (uint32_t)i;
            if (o >= 0x38) break;
            r |= (uint64_t)((vio_common_rd32(v, o & ~3u) >> (8 * (o & 3))) & 0xFF) << (8 * i);
        }
        return r;
    }
    if (off == VIRTIO_ISR) {   /* read clears, and drops the INTx line */
        r = v->isr;
        v->isr = 0;
        vio_intx_update(v);
        return r;
    }
    if (off >= VIRTIO_DEVCFG && off - VIRTIO_DEVCFG < v->devcfg_len) {
        uint64_t o = off - VIRTIO_DEVCFG;
        for (int i = 0; i < sz && o + (uint64_t)i < v->devcfg_len; i++) r |= (uint64_t)v->devcfg[o + (uint64_t)i] << (8 * i);
        return r;
    }
    return 0;
}
static void vio_mmio_wr(void *ctx, uint64_t a, int sz, uint64_t val)
{
    VirtioDev *v = ctx;
    uint64_t base = pci_bar_addr(v->pci, v->bar), off = a - base;
    if (!base || a < base || off >= VIRTIO_BAR_SIZE) return;
    if (pci_msix_mmio(&v->msix, off, sz, &val, 1)) return;
    if (off < VIRTIO_COMMON + 0x38) { vio_common_wr(v, (uint32_t)off, sz, val); return; }
    if (off >= VIRTIO_NOTIFY && off < VIRTIO_NOTIFY + 4u * (uint64_t)v->nq) {
        int qi = (int)((off - VIRTIO_NOTIFY) / 4);
        if (v->q[qi].enabled && v->queue_notify) v->queue_notify(v, qi);
    }
    if (off >= VIRTIO_DEVCFG && off - VIRTIO_DEVCFG < v->devcfg_len && v->devcfg_write)
        v->devcfg_write(v, (uint32_t)(off - VIRTIO_DEVCFG), sz, val);
}

static void vio_cfg_written(PciFn *f)
{
    VirtioDev *v = f->ctx;
    uint64_t m = pci_bar_addr(f, v->bar);
    if (m) bus_move_mmio(v->mmio_h, m, m + VIRTIO_BAR_SIZE - 1); else bus_move_mmio(v->mmio_h, 1, 0);
    pci_msix_poll(&v->msix);
    vio_intx_update(v);
}

static void vio_cap(PciFn *f, uint8_t at, uint8_t type, uint32_t off, uint32_t len, uint8_t caplen)
{
    f->cfg[at] = 0x09;                    /* vendor-specific */
    f->cfg[at + 1] = f->cfg[0x34];
    f->cfg[0x34] = at;
    f->cfg[at + 2] = caplen;
    f->cfg[at + 3] = type;                /* 1 common, 2 notify, 3 ISR, 4 device */
    f->cfg[at + 4] = (uint8_t)((VirtioDev *)f->ctx)->bar;
    for (int k = 0; k < 4; k++) { f->cfg[at + 8 + k] = (uint8_t)(off >> (8 * k)); f->cfg[at + 12 + k] = (uint8_t)(len >> (8 * k)); }
}

/* Make PCI function f (already created, IDs set) a virtio device: the
 * registers in BAR v->bar, the capabilities from 40h. f->ctx and
 * f->cfg_written become the transport's; a module that has its own
 * cfg_written hook sets it again afterwards and calls vio_cfg_written()
 * from it. Call at every machine reset (from a pci_add_device() hook). */
static void virtio_pci_attach(VirtioDev *v, PciFn *f)
{
    if (v->nq < 1 || v->nq > VIRTIO_MAX_QUEUES || v->devcfg_len > VIRTIO_DEVCFG_MAX || v->bar < 0 || v->bar > 4)
        die("internal: virtio device set-up");
    f->ctx = v;
    f->cfg[0x3D] = 1;                     /* interrupt pin A */
    pci_bar_mem(f, v->bar, VIRTIO_BAR_SIZE, 1, 0);
    for (int i = 0x40; i < 0x100; i++) f->wmask[i] = 0;
    f->cfg[0x06] |= 0x10;
    vio_cap(f, 0x40, 1, VIRTIO_COMMON, 0x38, 16);
    vio_cap(f, 0x50, 3, VIRTIO_ISR, 4, 16);
    if (v->devcfg_len) vio_cap(f, 0x60, 4, VIRTIO_DEVCFG, v->devcfg_len, 16);
    vio_cap(f, 0x70, 2, VIRTIO_NOTIFY, 4u * (uint32_t)v->nq, 20);
    f->cfg[0x80] = 4;                     /* notify_off_multiplier */
    pci_add_msix(f, &v->msix, 0x90, v->nq + 1, v->bar, VIRTIO_MSIX_TAB, VIRTIO_MSIX_PBA);
    f->cfg_written = vio_cfg_written;
    v->pci = f;
    vio_reset(v);
    vio_cfg_written(f);
}

/* Create the PCI function (call from the module's pci_add_device() hook,
 * i.e. at every machine reset). */
static void virtio_pci_add(VirtioDev *v)
{
    PciFn *f = pci_fn_new(v->slot, 0, 0x1AF4, (uint16_t)(0x1040 + v->virtio_id), (v->class_rev & ~0xFFu) | 1, 0x00);
    pci_put16(f, 0x2C, 0x1AF4);           /* subsystem vendor */
    pci_put16(f, 0x2E, 0x1100);           /* subsystem */
    virtio_pci_attach(v, f);
}

/* Claim the (still unplaced) BAR range; call once from the module's
 * register function, before pci_add_device(). */
static void virtio_register(VirtioDev *v)
{
    v->mmio_h = bus_add_mmio(1, 0, vio_mmio_rd, vio_mmio_wr, v);
}
