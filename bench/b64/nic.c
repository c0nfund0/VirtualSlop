/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * nic.c - see nic.h. Written from Intel's PCI/PCI-X Family of Gigabit
 * Ethernet Controllers Software Developer's Manual (legacy descriptors,
 * RCTL/TCTL, EERD) and the OASIS virtio 1.2 specification (4.1 PCI, 2.7
 * split virtqueues, 5.1 network device; 4.1.5 for the legacy interface).
 *
 * The card is a device of the machine, not a peer: its registers and the
 * descriptors it writes back are trusted no more than needed. Lengths it
 * reports are bounded by the buffer they describe, and a used-ring id is
 * checked before it is used; a frame that does not fit is dropped.
 */
#include "kernel.h"
#include "nic.h"

#define BUF 2048                    /* one receive / transmit buffer */

static int kind;                    /* K_* */
enum { K_NONE, K_E1000, K_VMODERN, K_VLEGACY };
static uint16_t pci_b, pci_d, pci_f;

/* ------------------------------------------------------------ PCI */

static uint32_t pci_rd(int b, int d, int f, int off)
{
    outl(0xCF8, 0x80000000u | (uint32_t)b << 16 | (uint32_t)d << 11 | (uint32_t)f << 8 | (uint32_t)(off & 0xFC));
    return inl(0xCFC);
}
static void pci_wr(int b, int d, int f, int off, uint32_t v)
{
    outl(0xCF8, 0x80000000u | (uint32_t)b << 16 | (uint32_t)d << 11 | (uint32_t)f << 8 | (uint32_t)(off & 0xFC));
    outl(0xCFC, v);
}
static uint32_t cfg(int off) { return pci_rd(pci_b, pci_d, pci_f, off); }

static int supported(uint16_t ven, uint16_t dev)
{
    if (ven == 0x8086 && (dev == 0x100E || dev == 0x100F || dev == 0x1004 || dev == 0x10D3)) return K_E1000;
    if (ven == 0x1AF4 && (dev == 0x1041 || dev == 0x1000)) return K_VMODERN;   /* legacy decided later */
    return K_NONE;
}

static uint8_t bus_seen[32];
/* depth first through the bridges the firmware numbered */
static int scan(int bus, int depth)
{
    if (depth > 8 || (bus_seen[bus >> 3] >> (bus & 7)) & 1) return 0;
    bus_seen[bus >> 3] |= (uint8_t)(1 << (bus & 7));
    for (int d = 0; d < 32; d++)
        for (int f = 0; f < 8; f++) {
            uint32_t id = pci_rd(bus, d, f, 0);
            if ((id & 0xFFFF) == 0xFFFF || (id & 0xFFFF) == 0) { if (!f) break; continue; }
            uint8_t ht = (uint8_t)(pci_rd(bus, d, f, 0x0C) >> 16);
            int k = supported((uint16_t)id, (uint16_t)(id >> 16));
            if (k && (ht & 0x7F) == 0) { kind = k; pci_b = (uint16_t)bus; pci_d = (uint16_t)d; pci_f = (uint16_t)f; return 1; }
            if ((ht & 0x7F) == 1) {
                int sec = (int)((pci_rd(bus, d, f, 0x18) >> 8) & 0xFF);
                if (sec > bus && scan(sec, depth + 1)) return 1;
            }
            if (!f && !(ht & 0x80)) break;
        }
    return 0;
}

/* BAR i: its address (0: none), *io = 1 for an I/O BAR */
static uint64_t bar(int i, int *io)
{
    if (i < 0 || i > 5) return 0;
    uint32_t lo = cfg(0x10 + 4 * i);
    if (lo & 1) { *io = 1; return lo & 0xFFFCu; }
    *io = 0;
    uint64_t a = lo & ~0xFu;
    if (((lo >> 1) & 3) == 2 && i < 5) a |= (uint64_t)cfg(0x14 + 4 * i) << 32;
    return a;
}

static void wmb(void) { __asm__ volatile("" ::: "memory"); }      /* x86: stores stay in order */
static void mb(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

/* ------------------------------------------------------------ e1000 */

struct e_tx { uint64_t addr; uint16_t len; uint8_t cso, cmd, sta, css; uint16_t special; };
struct e_rx { uint64_t addr; uint16_t len, csum; uint8_t sta, err; uint16_t special; };
#define E_RXN 64
#define E_TXN 64
static volatile uint32_t *er;
#define ER(o) er[(o) >> 2]
enum { E_CTRL = 0, E_STATUS = 8, E_EERD = 0x14, E_ICR = 0xC0, E_IMC = 0xD8, E_RCTL = 0x100, E_TCTL = 0x400,
       E_TIPG = 0x410, E_RDBAL = 0x2800, E_RDBAH = 0x2804, E_RDLEN = 0x2808, E_RDH = 0x2810, E_RDT = 0x2818,
       E_TDBAL = 0x3800, E_TDBAH = 0x3804, E_TDLEN = 0x3808, E_TDH = 0x3810, E_TDT = 0x3818,
       E_MTA = 0x5200, E_RAL = 0x5400, E_RAH = 0x5404 };
static volatile struct e_rx *erx;
static volatile struct e_tx *etx;
static uint8_t *erxbuf, *etxbuf;
static unsigned e_rxnext, e_txtail, e_txclean;

static int e_eeprom(int addr, uint16_t *v, int is82574)
{
    ER(E_EERD) = is82574 ? ((uint32_t)addr << 2 | 1) : ((uint32_t)addr << 8 | 1);
    uint32_t done = is82574 ? 2 : 0x10;
    for (int i = 0; i < 1000; i++) {
        uint32_t r = ER(E_EERD);
        if (r & done) { *v = (uint16_t)(r >> 16); return 0; }
        delay_us(10);
    }
    return -1;
}

static int e_init(struct nic_info *ni, char *why, unsigned whyn)
{
    int io;
    uint64_t base = bar(0, &io);
    if (!base || io) { b_snprintf(why, whyn, "BAR0 not assigned"); return -1; }
    er = mmio_map(base, 0x20000);
    if (!er) { b_snprintf(why, whyn, "cannot map BAR0"); return -1; }
    ER(E_IMC) = 0xFFFFFFFF;
    ER(E_RCTL) = 0;
    ER(E_TCTL) = 0;
    delay_us(10000);
    ER(E_CTRL) = ER(E_CTRL) | (1u << 26);                         /* reset */
    delay_us(20000);
    for (int i = 0; i < 100 && (ER(E_CTRL) & (1u << 26)); i++) delay_us(1000);
    ER(E_IMC) = 0xFFFFFFFF;
    (void)ER(E_ICR);

    uint32_t ral = ER(E_RAL), rah = ER(E_RAH);
    if ((rah & 0x80000000u) && (ral || (rah & 0xFFFF))) {
        for (int i = 0; i < 4; i++) ni->mac[i] = (uint8_t)(ral >> (8 * i));
        ni->mac[4] = (uint8_t)rah; ni->mac[5] = (uint8_t)(rah >> 8);
    } else {
        for (int i = 0; i < 3; i++) {
            uint16_t w;
            if (e_eeprom(i, &w, ni->dev == 0x10D3)) { b_snprintf(why, whyn, "no MAC (EEPROM)"); return -1; }
            ni->mac[2 * i] = (uint8_t)w; ni->mac[2 * i + 1] = (uint8_t)(w >> 8);
        }
    }
    ER(E_RAL) = (uint32_t)ni->mac[0] | (uint32_t)ni->mac[1] << 8 | (uint32_t)ni->mac[2] << 16 | (uint32_t)ni->mac[3] << 24;
    ER(E_RAH) = (uint32_t)ni->mac[4] | (uint32_t)ni->mac[5] << 8 | 0x80000000u;
    for (int i = 0; i < 128; i++) ER(E_MTA + 4 * i) = 0;
    /* link up: SLU + ASDE; no link reset, no PHY reset, no VLAN mode */
    ER(E_CTRL) = (ER(E_CTRL) | 0x60) & ~(0x08u | 0x80u | (1u << 30) | (1u << 31));

    uint8_t *m = kalloc_keep(4096 + (E_RXN + E_TXN) * BUF);
    if (!m) { b_snprintf(why, whyn, "no memory for the rings"); return -1; }
    erx = (volatile struct e_rx *)m;
    etx = (volatile struct e_tx *)(m + 2048);
    erxbuf = m + 4096;
    etxbuf = erxbuf + E_RXN * BUF;
    for (int i = 0; i < E_RXN; i++) erx[i].addr = (uint64_t)(uintptr_t)(erxbuf + i * BUF);
    uint64_t ra = (uint64_t)(uintptr_t)erx, ta = (uint64_t)(uintptr_t)etx;
    ER(E_RDBAL) = (uint32_t)ra; ER(E_RDBAH) = (uint32_t)(ra >> 32);
    ER(E_RDLEN) = E_RXN * 16; ER(E_RDH) = 0; ER(E_RDT) = E_RXN - 1;
    e_rxnext = 0;
    ER(E_RCTL) = 2u | (1u << 15) | (1u << 26);                    /* EN, broadcast, strip CRC, 2 KB */
    ER(E_TDBAL) = (uint32_t)ta; ER(E_TDBAH) = (uint32_t)(ta >> 32);
    ER(E_TDLEN) = E_TXN * 16; ER(E_TDH) = 0; ER(E_TDT) = 0;
    e_txtail = e_txclean = 0;
    ER(E_TIPG) = 0x0060200A;
    ER(E_TCTL) = 2u | 8u | (0x0Fu << 4) | (0x40u << 12);           /* EN, pad short, CT, COLD */
    for (int i = 0; i < 1000 && !(ER(E_STATUS) & 2); i++) delay_us(1000);   /* link up */
    b_snprintf(ni->driver, sizeof ni->driver, "e1000-legacy");
    return 0;
}

static void e_reclaim(void)
{
    while (e_txclean != e_txtail && (etx[e_txclean].sta & 1)) e_txclean = (e_txclean + 1) % E_TXN;
}

static int e_send(const void *f, uint32_t len)
{
    unsigned next = (e_txtail + 1) % E_TXN;
    if (next == e_txclean) { e_reclaim(); if (next == e_txclean) return -1; }
    uint8_t *b = etxbuf + e_txtail * BUF;
    memcpy(b, f, len);
    if (len < 60) { kmemset(b + len, 0, 60 - len); len = 60; }
    volatile struct e_tx *d = &etx[e_txtail];
    d->addr = (uint64_t)(uintptr_t)b;
    d->len = (uint16_t)len;
    d->cso = 0; d->css = 0; d->special = 0; d->sta = 0;
    d->cmd = 0x0B;                                                 /* EOP, insert FCS, report status */
    wmb();
    e_txtail = next;
    ER(E_TDT) = e_txtail;
    return 0;
}

static int e_poll(void (*fn)(const uint8_t *, uint32_t), int max)
{
    int n = 0, back = 0;
    while (n < max) {
        volatile struct e_rx *d = &erx[e_rxnext];
        uint8_t st = d->sta;
        if (!(st & 1)) break;                                      /* DD */
        __asm__ volatile("" ::: "memory");
        uint32_t len = d->len;
        if ((st & 2) && !d->err && len >= 14 && len <= BUF) fn(erxbuf + e_rxnext * BUF, len);
        d->sta = 0;
        e_rxnext = (e_rxnext + 1) % E_RXN;
        back = 1;
        n++;
    }
    if (back) { wmb(); ER(E_RDT) = (e_rxnext + E_RXN - 1) % E_RXN; }
    e_reclaim();
    return n;
}

/* ------------------------------------------------------------ virtio-net */

struct vdesc { uint64_t addr; uint32_t len; uint16_t flags, next; };
struct vq {
    uint16_t n, m, idx;             /* ring size, slots (two descriptors each), queue index */
    volatile struct vdesc *desc;
    volatile uint16_t *avail;       /* flags, idx, ring[n] */
    volatile uint16_t *used;        /* flags, idx, then {u32 id, u32 len}[n] */
    uint16_t avail_idx, last_used;
    uint8_t *hdr, *buf;             /* per slot: 16 header bytes, BUF data bytes */
    volatile uint16_t *notify;      /* modern */
    uint16_t freelist[64], nfree;
};
static struct vq vrx, vtx;
static volatile uint8_t *vcom, *vdev;
static uint16_t vio;                /* legacy I/O base */
static uint32_t vhdr;               /* 12 modern, 10 legacy */

/* the rings: descriptors, available ring, used ring at the next 4 KB (legacy layout) */
static int vq_alloc(struct vq *q, uint16_t n, uint16_t idx, int rx)
{
    q->n = n; q->idx = idx;
    q->m = n / 2 < 64 ? n / 2 : 64;
    uint8_t *r = kalloc_keep(32768 + (uint64_t)q->m * (BUF + 16));
    if (!r) return -1;
    q->desc = (volatile struct vdesc *)r;
    q->avail = (volatile uint16_t *)(r + 16u * n);
    q->used = (volatile uint16_t *)(r + ((16u * n + 6 + 2u * n + 4095) & ~4095u));
    q->hdr = r + 32768;
    q->buf = q->hdr + 16 * q->m;
    q->avail_idx = q->last_used = 0;
    q->avail[0] = 1;                                             /* no interrupts: we poll */
    for (uint16_t i = 0; i < q->m; i++) {
        volatile struct vdesc *h = &q->desc[2 * i], *d = &q->desc[2 * i + 1];
        h->addr = (uint64_t)(uintptr_t)(q->hdr + 16 * i); h->len = vhdr;
        h->flags = (uint16_t)(1 | (rx ? 2 : 0)); h->next = (uint16_t)(2 * i + 1);
        d->addr = (uint64_t)(uintptr_t)(q->buf + (uint64_t)BUF * i); d->len = BUF;
        d->flags = rx ? 2 : 0; d->next = 0;
        q->freelist[i] = (uint16_t)(q->m - 1 - i);
    }
    q->nfree = q->m;
    return 0;
}

static void vq_add(struct vq *q, uint16_t slot)
{
    q->avail[2 + q->avail_idx % q->n] = (uint16_t)(2 * slot);
    wmb();
    q->avail[1] = ++q->avail_idx;
}
static void vq_kick(struct vq *q)
{
    mb();
    if (q->used[0] & 1) return;                                  /* the device asked not to be told */
    if (kind == K_VMODERN) *q->notify = q->idx;
    else outw((uint16_t)(vio + 0x10), q->idx);
}
/* the next used slot: 1 and *slot / *len, 0 when none, -1 for a bad id */
static int vq_used(struct vq *q, uint16_t *slot, uint32_t *len)
{
    if (q->used[1] == q->last_used) return 0;
    __asm__ volatile("" ::: "memory");
    /* used ring element: id, len (8 bytes) after the 4-byte header */
    volatile uint32_t *e = (volatile uint32_t *)((volatile uint8_t *)q->used + 4 + 8u * (q->last_used % q->n));
    uint32_t id = e[0];
    *len = e[1];
    q->last_used++;
    if ((id & 1) || id / 2 >= q->m) return -1;
    *slot = (uint16_t)(id / 2);
    return 1;
}

static uint8_t c8(int o) { return vcom[o]; }
static uint16_t c16(int o) { return *(volatile uint16_t *)(vcom + o); }
static uint32_t c32(int o) { return *(volatile uint32_t *)(vcom + o); }
static void w8(int o, uint8_t v) { vcom[o] = v; }
static void w16(int o, uint16_t v) { *(volatile uint16_t *)(vcom + o) = v; }
static void w32(int o, uint32_t v) { *(volatile uint32_t *)(vcom + o) = v; }
static void w64(int o, uint64_t v) { w32(o, (uint32_t)v); w32(o + 4, (uint32_t)(v >> 32)); }

/* the virtio vendor capabilities: common, notify, device; 0 when all found */
static int v_caps(uint32_t *notify_mult, uint64_t *notify_len)
{
    volatile uint8_t *notify = 0;
    vcom = vdev = 0;
    if (!(cfg(0x04) & (1u << 20))) return -1;                    /* no capability list */
    int p = (int)(cfg(0x34) & 0xFC);
    for (int guard = 0; p >= 0x40 && guard < 48; guard++) {
        uint32_t h = cfg(p);
        if ((h & 0xFF) == 0x09 && ((h >> 16) & 0xFF) >= 16) {
            int type = (int)((h >> 24) & 0xFF), bi = (int)(cfg(p + 4) & 0xFF), io;
            uint32_t off = cfg(p + 8), len = cfg(p + 12);
            uint64_t b = bar(bi, &io);
            if (b && !io && len && len <= (1u << 24) && (type == 1 || type == 2 || type == 4)) {
                volatile uint8_t *v = mmio_map(b + off, len);
                if (type == 1 && len >= 0x38 && !vcom) vcom = v;
                if (type == 4 && len >= 6 && !vdev) vdev = v;
                if (type == 2 && ((h >> 16) & 0xFF) >= 20 && !notify) { notify = v; *notify_mult = cfg(p + 16); *notify_len = len; }
            }
        }
        p = (int)((h >> 8) & 0xFC);
    }
    if (!vcom || !notify) return -1;
    vtx.notify = vrx.notify = (volatile uint16_t *)notify;     /* offsets added per queue */
    return 0;
}

static int vm_queue(struct vq *q, uint16_t idx, int rx, uint32_t mult, uint64_t nlen)
{
    w16(0x16, idx);
    uint16_t max = c16(0x18), n = 128;
    while (n > max) n >>= 1;
    if (n < 2 || vq_alloc(q, n, idx, rx)) return -1;
    w16(0x18, n);
    w16(0x1A, 0xFFFF);                                           /* no MSI-X vector */
    w64(0x20, (uint64_t)(uintptr_t)q->desc);
    w64(0x28, (uint64_t)(uintptr_t)q->avail);
    w64(0x30, (uint64_t)(uintptr_t)q->used);
    uint64_t at = (uint64_t)c16(0x1E) * mult;
    if (at + 2 > nlen) return -1;
    q->notify = (volatile uint16_t *)((volatile uint8_t *)q->notify + at);
    w16(0x1C, 1);
    return 0;
}

static int vl_queue(struct vq *q, uint16_t idx, int rx)
{
    outw((uint16_t)(vio + 0x0E), idx);
    uint16_t n = inw((uint16_t)(vio + 0x0C));
    if (n < 2 || n > 1024 || (n & (n - 1)) || vq_alloc(q, n, idx, rx)) return -1;
    outl((uint16_t)(vio + 0x08), (uint32_t)((uint64_t)(uintptr_t)q->desc >> 12));
    return 0;
}

static int v_init(struct nic_info *ni, char *why, unsigned whyn)
{
    uint32_t mult = 0;
    uint64_t nlen = 0;
    int mac = 0;
    if (!v_caps(&mult, &nlen)) {
        kind = K_VMODERN;
        vhdr = 12;
        w8(0x14, 0);
        for (int i = 0; i < 100 && c8(0x14); i++) delay_us(1000);
        w8(0x14, 1); w8(0x14, 3);                                /* ACKNOWLEDGE, DRIVER */
        w32(0x00, 1);
        uint32_t hi = c32(0x04);
        w32(0x00, 0);
        uint32_t lo = c32(0x04);
        if (!(hi & 1)) { b_snprintf(why, whyn, "virtio: no VERSION_1"); return -1; }
        mac = (lo >> 5) & 1 && vdev;
        w32(0x08, 0); w32(0x0C, lo & (1u << 5));                 /* MAC only */
        w32(0x08, 1); w32(0x0C, 1);                              /* VERSION_1 */
        w8(0x14, 3 | 8);
        if (!(c8(0x14) & 8)) { b_snprintf(why, whyn, "virtio: features refused"); return -1; }
        if (vm_queue(&vrx, 0, 1, mult, nlen) || vm_queue(&vtx, 1, 0, mult, nlen)) {
            b_snprintf(why, whyn, "virtio: queue setup failed"); w8(0x14, 0x80); return -1;
        }
        if (mac) for (int i = 0; i < 6; i++) ni->mac[i] = vdev[i];
        w8(0x14, 0x0F);                                          /* DRIVER_OK */
        b_snprintf(ni->driver, sizeof ni->driver, "virtio-modern");
    } else {
        int io;
        uint64_t b = bar(0, &io);
        if (ni->dev != 0x1000 || !b || !io) { b_snprintf(why, whyn, "virtio: no usable interface"); return -1; }
        kind = K_VLEGACY;
        vio = (uint16_t)b;
        vhdr = 10;
        outb((uint16_t)(vio + 0x12), 0);
        outb((uint16_t)(vio + 0x12), 1); outb((uint16_t)(vio + 0x12), 3);
        uint32_t f = inl(vio);
        mac = (f >> 5) & 1;
        outl((uint16_t)(vio + 0x04), f & (1u << 5));
        if (vl_queue(&vrx, 0, 1) || vl_queue(&vtx, 1, 0)) {
            b_snprintf(why, whyn, "virtio: queue setup failed"); outb((uint16_t)(vio + 0x12), 0x80); return -1;
        }
        if (mac) for (int i = 0; i < 6; i++) ni->mac[i] = inb((uint16_t)(vio + 0x14 + i));   /* no MSI-X: config at 14h */
        outb((uint16_t)(vio + 0x12), 7);
        b_snprintf(ni->driver, sizeof ni->driver, "virtio-legacy");
    }
    if (!mac) {                                                  /* a locally administered address */
        uint64_t t = rdtsc();
        ni->mac[0] = 0x02; ni->mac[1] = 0x56;
        for (int i = 2; i < 6; i++) ni->mac[i] = (uint8_t)(t >> (8 * i));
    }
    for (uint16_t i = 0; i < vrx.m; i++) vq_add(&vrx, i);
    vrx.nfree = 0;
    vq_kick(&vrx);
    return 0;
}

static void v_reclaim(void)
{
    uint16_t s;
    uint32_t len;
    int r;
    while ((r = vq_used(&vtx, &s, &len)) != 0)
        if (r > 0 && vtx.nfree < vtx.m) vtx.freelist[vtx.nfree++] = s;
}

static int v_send(const void *f, uint32_t len)
{
    if (!vtx.nfree) { v_reclaim(); if (!vtx.nfree) return -1; }
    uint16_t s = vtx.freelist[--vtx.nfree];
    kmemset(vtx.hdr + 16 * s, 0, 16);
    memcpy(vtx.buf + (uint64_t)BUF * s, f, len);
    vtx.desc[2 * s + 1].len = len;
    vq_add(&vtx, s);
    vq_kick(&vtx);
    return 0;
}

static int v_poll(void (*fn)(const uint8_t *, uint32_t), int max)
{
    int n = 0, back = 0, r;
    uint16_t s;
    uint32_t len;
    while (n < max && (r = vq_used(&vrx, &s, &len)) != 0) {
        if (r < 0) continue;
        if (len >= vhdr + 14 && len - vhdr <= BUF) fn(vrx.buf + (uint64_t)BUF * s, len - vhdr);
        vq_add(&vrx, s);
        back = 1;
        n++;
    }
    if (back) vq_kick(&vrx);
    v_reclaim();
    return n;
}

/* ------------------------------------------------------------ the interface */

int nic_init(struct nic_info *ni, char *why, unsigned whyn)
{
    kmemset(ni, 0, sizeof *ni);
    kmemset(bus_seen, 0, sizeof bus_seen);
    if (!scan(0, 0)) { b_snprintf(why, whyn, "no supported NIC"); return -1; }
    uint32_t id = cfg(0);
    ni->ven = (uint16_t)id; ni->dev = (uint16_t)(id >> 16);
    ni->bus = (uint8_t)pci_b; ni->slot = (uint8_t)pci_d; ni->fn = (uint8_t)pci_f;
    const char *m = ni->dev == 0x10D3 ? "e1000e 82574L" : ni->dev == 0x100E ? "e1000 82540EM" :
                    ni->dev == 0x100F ? "e1000 82545EM" : ni->dev == 0x1004 ? "e1000 82543GC" :
                    ni->dev == 0x1041 ? "virtio-net" : "virtio-net transitional";
    b_snprintf(ni->model, sizeof ni->model, "%s", m);
    /* memory and I/O decode, bus master, INTx off */
    pci_wr(pci_b, pci_d, pci_f, 0x04, (cfg(0x04) & 0xFFFF) | 0x7 | (1u << 10));
    int r = kind == K_E1000 ? e_init(ni, why, whyn) : v_init(ni, why, whyn);
    if (r) kind = K_NONE;
    return r;
}

int nic_send(const void *frame, uint32_t len)
{
    if (len < 14 || len > NIC_FRAME_MAX) return 0;               /* never sent: the caller's bug */
    if (kind == K_E1000) return e_send(frame, len);
    if (kind == K_VMODERN || kind == K_VLEGACY) return v_send(frame, len);
    return 0;
}

int nic_poll(void (*fn)(const uint8_t *, uint32_t), int max)
{
    if (kind == K_E1000) return e_poll(fn, max);
    if (kind == K_VMODERN || kind == K_VLEGACY) return v_poll(fn, max);
    return 0;
}

void nic_doorbell(uint64_t n)
{
    if (kind == K_E1000) { uint32_t t = e_txtail; for (uint64_t i = 0; i < n; i++) ER(E_TDT) = t; }
    else if (kind == K_VMODERN) for (uint64_t i = 0; i < n; i++) *vtx.notify = vtx.idx;
    else if (kind == K_VLEGACY) for (uint64_t i = 0; i < n; i++) outw((uint16_t)(vio + 0x10), vtx.idx);
}
