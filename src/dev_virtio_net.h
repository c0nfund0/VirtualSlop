/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_virtio_net.h - network card: virtio-net (-net user,model=virtio).
 * Written from the OASIS virtio 1.2 specification, section 5.1 (network
 * device); no code from other emulators. Included by vslop_core.h after
 * dev_virtio.h.
 *
 * Why it exists: the e1000e (dev_e1000e.h) costs about seven register
 * accesses - VM exits, 5-8 us each on WHP - per packet the guest sends, and
 * an interrupt per batch each way. A virtio driver writes its packets into
 * memory and kicks once per batch (often not at all while vslop is still
 * working through the queue), and the device takes whole 64 KB TCP packets
 * in both directions, so a guest's network costs a few exits per 64 KB.
 *
 * What the guest sees: PCI 00:04.0 (the e1000e's place; a machine has one
 * card or the other), 1AF4:1041, class 0200h, with dev_virtio.h's modern
 * transport (BAR0, MSI-X). Linux's virtio_net, OVMF's VirtioNetDxe and
 * virtio-win's netkvm drive it.
 *   features: MAC, STATUS (link always up), CSUM (the guest leaves
 *   checksums to us), GUEST_CSUM (frames from us carry DATA_VALID),
 *   HOST_TSO4/HOST_TSO6 (the guest sends TCP packets up to 64 KB),
 *   GUEST_TSO4 (we send TCP packets up to 64 KB, with MRG_RXBUF only),
 *   MRG_RXBUF (a frame may fill several receive buffers), EVENT_IDX.
 *   queues: 0 receive, 1 transmit, 256 entries each. No control queue, no
 *   multiqueue, no VLAN filtering, no UFO/USO, no GUEST_TSO6 (the NAT
 *   speaks IPv4 only), no MTU, no RSS.
 * Transmit: a kick turns further kicks off, takes every packet waiting
 * (and those that arrive meanwhile), hands them back, turns kicks on again
 * and raises one interrupt if the driver wants it; net_backend_flush()
 * follows the batch. IPv4 TCP packets with GSO go to the NAT whole (as the
 * e1000e's TSO packets do); other GSO packets are cut into segments here.
 * Receive: the NAT's frames go into the receive queue; kicks on it are off
 * for good (the NAT retries refused frames at its next poll, as with the
 * e1000e), so filling the queue costs the guest no exits.
 *
 * Security (the guest writes the rings and every header field):
 *  - dev_virtio.h's checks on queues and chains apply (bounded chains,
 *    every range checked at the time of the copy, a broken ring marks the
 *    device DEVICE_NEEDS_RESET);
 *  - a packet larger than VNET_TX_MAX is dropped without being read; its
 *    header's csum_start/csum_offset, hdr_len and gso_size are checked
 *    against the packet's own length before use; segmentation has at most
 *    VNET_TX_MAX / 8 segments (gso_size of 8 or less is refused);
 *  - a received frame uses at most VNET_RX_MAXBUF buffers; one that needs
 *    more is dropped, and the buffers it took are given back unused;
 *  - per kick, at most VNET_TX_PASSES passes of a queue's worth of packets:
 *    a guest that keeps adding cannot keep the vCPU here (net_poll()
 *    finishes what is left).
 * Not done: snapshots of this device (dev_virtio.h's transport has no
 * save/load yet either, docs/CODING.md 1.5).
 */

#define VNET_SLOT        4
#define VNET_QSIZE       256
#define VNET_HDR         12u          /* struct virtio_net_hdr_v1 (VERSION_1: with num_buffers) */
#define VNET_TX_MAX      (65536u + 256u)
#define VNET_RX_MAXBUF   128u
#define VNET_TX_PASSES   4

#define VNET_F_CSUM        (1ull << 0)
#define VNET_F_GUEST_CSUM  (1ull << 1)
#define VNET_F_MAC         (1ull << 5)
#define VNET_F_GUEST_TSO4  (1ull << 7)
#define VNET_F_HOST_TSO4   (1ull << 11)
#define VNET_F_HOST_TSO6   (1ull << 12)
#define VNET_F_MRG_RXBUF   (1ull << 15)
#define VNET_F_STATUS      (1ull << 16)

#define VNET_HDR_F_NEEDS_CSUM 1
#define VNET_HDR_F_DATA_VALID 2
#define VNET_GSO_NONE  0
#define VNET_GSO_TCPV4 1
#define VNET_GSO_UDP   3
#define VNET_GSO_TCPV6 4
#define VNET_GSO_ECN   0x80


static struct {
    VirtioDev v;
    VioChain ch;                      /* the transmit chain being worked on */
    VioChain rx_first;                /* a received frame's first buffer: num_buffers goes in its header */
    VioChain rx_more;                 /* its later buffers. Not ch: the NAT can answer the guest (vnet_receive())
                                       * from inside vnet_tx_one(), and ch.head must survive that to be handed back */
    uint8_t txb[VNET_TX_MAX];         /* a packet from the guest, without its header */
    uint8_t seg[VNET_TX_MAX];         /* one segment cut from it */
    uint8_t rxb[65536 + 128];         /* a frame to the guest whose TCP checksum must change (GSO) */
    struct { uint16_t head; uint32_t len; } rxu[VNET_RX_MAXBUF];
    int tx_more;                      /* packets were left in the transmit queue: net_poll() goes on */
    uint64_t rx_frames, tx_frames, notifies;
} vn;

#ifndef VNET_TO_BACKEND             /* a test may catch the frames instead */
#define VNET_TO_BACKEND(p, n) net_backend_tx((p), (n))
#endif

static uint16_t vn_g16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static void vn_p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static int vnet_running(void)
{
    return vn.v.pci && (vn.v.status & VIRTIO_S_DRIVER_OK) && !(vn.v.status & VIRTIO_S_NEEDS_RST) && vio_dma_ok(&vn.v);
}
static int vnet_has(uint64_t f) { return (vn.v.drv_features & f) == f; }

/* ---- transmit */
static void vnet_send(const uint8_t *p, uint32_t len)
{
    vn.tx_frames++;
    nst.out++; nst.out_b += len;
    VNET_TO_BACKEND(p, len);
}

/* Fill in a checksum the guest left to us: the 16-bit field at
 * start + off holds the pseudo-header's sum, the rest is summed over it. */
static int vnet_csum(uint8_t *p, uint32_t len, uint32_t start, uint32_t off)
{
    if (start >= len || off > len - start || len - start - off < 2) return 0;
    uint16_t c = csum_fold(csum_add(0, p + start, len - start));
    p[start + off] = (uint8_t)(c >> 8); p[start + off + 1] = (uint8_t)c;
    return 1;
}

/* Cut a TCP packet (IPv4 or IPv6 at l3, TCP at l4) into mss-sized
 * segments, each with its own lengths, IPv4 id, sequence number and
 * checksums. 0 = not a packet this can cut (dropped). */
static int vnet_segment(const uint8_t *p, uint32_t len, uint32_t l3, uint32_t l4, uint32_t mss)
{
    if (l3 + 40 > len || l4 + 20 > len || mss <= 8) return 0;
    int v4 = (p[l3] >> 4) == 4;
    if (v4 ? (l4 != l3 + (uint32_t)(p[l3] & 15) * 4 || l4 < l3 + 20 || p[l3 + 9] != 6)
           : ((p[l3] >> 4) != 6 || l4 != l3 + 40 || p[l3 + 6] != 6)) return 0;
    uint32_t hl = l4 + (uint32_t)(p[l4 + 12] >> 4) * 4;
    if (hl < l4 + 20 || hl > len) return 0;
    uint32_t pay = len - hl, seq0 = nu_get32(p + l4 + 4);
    uint16_t id0 = (uint16_t)(p[l3 + 4] << 8 | p[l3 + 5]);
    uint8_t flags0 = p[l4 + 13];
    /* the pseudo-header's addresses, summed once */
    uint32_t addr = v4 ? csum_add(0, p + l3 + 12, 8) : csum_add(0, p + l3 + 8, 32);
    for (uint32_t off = 0, n = 0; off < pay || (!pay && !n); off += mss, n++) {
        uint32_t chunk = pay - off < mss ? pay - off : mss, sl = hl + chunk;
        int last = off + chunk >= pay;
        uint8_t *s = vn.seg;
        memcpy(s, p, hl);
        memcpy(s + hl, p + hl + off, chunk);
        if (v4) {
            nu_put16(s + l3 + 2, sl - l3);
            nu_put16(s + l3 + 4, (uint16_t)(id0 + n));
            s[l3 + 10] = s[l3 + 11] = 0;
            nu_put16(s + l3 + 10, csum_fold(csum_add(0, s + l3, l4 - l3)));
        } else {
            nu_put16(s + l3 + 4, sl - l3 - 40);
        }
        nu_put32(s + l4 + 4, seq0 + off);
        if (!last) s[l4 + 13] = (uint8_t)(flags0 & ~0x09);   /* FIN and PSH only on the last */
        if (n) s[l4 + 13] &= (uint8_t)~0x80;                  /* CWR only on the first */
        s[l4 + 16] = s[l4 + 17] = 0;
        nu_put16(s + l4 + 16, csum_fold(csum_add(addr + 6 + (sl - l4), s + l4, sl - l4)));
        vnet_send(s, sl);
        if (last) break;
    }
    return 1;
}

/* One packet from the transmit queue, in vn.ch. */
static void vnet_tx_one(void)
{
    VioChain *c = &vn.ch;
    uint8_t h[VNET_HDR];
    if (c->rd_len < VNET_HDR || c->rd_len - VNET_HDR > VNET_TX_MAX) return;   /* dropped */
    if (vio_read(&vn.v, c, 0, h, VNET_HDR) != VNET_HDR) return;
    uint32_t len = (uint32_t)(c->rd_len - VNET_HDR);
    if (vio_read(&vn.v, c, VNET_HDR, vn.txb, len) != len || len < 14) return;
    uint8_t *p = vn.txb;
    uint8_t gso = h[1] & (uint8_t)~VNET_GSO_ECN;
    uint32_t cstart = vn_g16(h + 6), coff = vn_g16(h + 8), mss = vn_g16(h + 4);
    nst.pk++; nst.pk_b += len;
    if (gso == VNET_GSO_TCPV4 || gso == VNET_GSO_TCPV6) {
        nst.tso++;
        uint32_t l3 = 14;
        uint16_t et = nu_get16(p + 12);
        if (et == 0x8100) { l3 = 18; et = len >= 18 ? nu_get16(p + 16) : 0; }   /* a VLAN tag */
        if (gso == VNET_GSO_TCPV4 && et != 0x0800) return;
        if (gso == VNET_GSO_TCPV6 && et != 0x86DD) return;
        if (len < l3 + 40) return;
        uint32_t l4 = (h[0] & VNET_HDR_F_NEEDS_CSUM) ? cstart
                    : l3 + (gso == VNET_GSO_TCPV4 ? (uint32_t)(p[l3] & 15) * 4 : 40);
        /* The NAT ends the guest's TCP itself: an IPv4 packet goes to it
         * whole (one frame instead of 45), with only the total length set,
         * and no checksums (nothing there checks them). */
        if (gso == VNET_GSO_TCPV4 && l3 == 14 && len - l3 <= 65535 && len >= 34 && net_backend_whole_tso()) {
            nu_put16(p + l3 + 2, len - l3);
            vn.tx_frames++;
            nst.tso_whole++; nst.out++; nst.out_b += len;
            VNET_TO_BACKEND(p, len);
            return;
        }
        vnet_segment(p, len, l3, l4, mss);
        return;
    }
    if (gso != VNET_GSO_NONE) return;   /* UFO/USO: not offered */
    if ((h[0] & VNET_HDR_F_NEEDS_CSUM) && !vnet_csum(p, len, cstart, coff)) return;
    vnet_send(p, len);
}

/* The transmit queue: everything waiting, with kicks off meanwhile. */
static void vnet_tx_run(void)
{
    VirtioDev *v = &vn.v;
    int any = 0;
    vn.tx_more = 0;
    if (!vnet_running()) return;
    for (int pass = 0;; pass++) {
        if (pass == VNET_TX_PASSES) { vn.tx_more = 1; break; }   /* net_poll() comes back */
        virtq_set_notify(v, 1, 0);
        for (int k = 0; k < VNET_QSIZE; k++) {
            int r = virtq_pop(v, 1, &vn.ch);
            if (r <= 0) break;
            uint16_t head = vn.ch.head;
            vnet_tx_one();
            virtq_push_id(v, 1, head, 0);
            any = 1;
        }
        if (!vnet_running() || !virtq_set_notify(v, 1, 1)) break;
    }
    if (!any) return;
    nst.batches++;
    net_backend_flush();   /* the batch is over: one host send and one ACK per connection */
    virtq_kick_guest(v, 1);
}

/* ---- receive */
/* Room for `frames` more full-size frames? For the NAT's flow control. */
static int vnet_rx_room(uint32_t frames)
{
    if (!vnet_running()) return 0;
    return virtq_avail_n(&vn.v, 0) >= frames;
}

/* The largest TCP frame the NAT may hand us whole (0: MSS-sized frames only). */
static uint32_t vnet_tso_max(void)
{
    if (!vnet_running() || !vnet_has(VNET_F_GUEST_TSO4 | VNET_F_GUEST_CSUM | VNET_F_MRG_RXBUF)) return 0;
    return 65535u + 14u;
}

/* Deliver a frame to the guest. 1 = taken (or dropped), 0 = no receive
 * buffers: try again later. vnet_rx_gso (the NAT's MSS for this frame)
 * makes a TCP frame longer than one segment a GSO frame. */
static int vnet_receive(const uint8_t *f, uint32_t n)
{
    VirtioDev *v = &vn.v;
    if (!vnet_running() || !v->q[0].enabled) return 1;
    if (n < 14 || n > 14 + 65535) return 1;
    uint8_t h[VNET_HDR];
    memset(h, 0, sizeof h);
    if (vnet_has(VNET_F_GUEST_CSUM)) h[0] = VNET_HDR_F_DATA_VALID;   /* the NAT's checksums are right */
    /* a TCP frame bigger than one segment: GSO, its checksum left partial */
    if (vnet_rx_gso && n >= 54 && nu_get16(f + 12) == 0x0800 && f[23] == 6 && (f[14] & 15) == 5) {
        uint32_t thl = (uint32_t)(f[46] >> 4) * 4, hl = 34 + thl;
        if (thl >= 20 && hl <= n && n - hl > vnet_rx_gso) {
            if (!vnet_tso_max()) return 1;   /* cannot happen: the NAT asked first */
            memcpy(vn.rxb, f, n);
            f = vn.rxb;
            /* CHECKSUM_PARTIAL: the field holds the pseudo-header's sum */
            uint32_t ps = csum_add(0, vn.rxb + 26, 8) + 6 + (n - 34);
            while (ps >> 16) ps = (ps & 0xFFFF) + (ps >> 16);
            nu_put16(vn.rxb + 50, ps);
            h[0] = VNET_HDR_F_NEEDS_CSUM;
            h[1] = VNET_GSO_TCPV4;
            vn_p16(h + 2, hl); vn_p16(h + 4, vnet_rx_gso);
            vn_p16(h + 6, 34); vn_p16(h + 8, 16);
        }
    }
    int mrg = vnet_has(VNET_F_MRG_RXBUF);
    VirtQ *q = &v->q[0];
    uint16_t save = q->last_avail;
    uint32_t total = VNET_HDR + n, off = 0, nb = 0;
    while (off < total) {
        VioChain *c = nb ? &vn.rx_more : &vn.rx_first;
        int r = virtq_pop(v, 0, c);
        if (r < 0) return 1;
        if (r == 0) { q->last_avail = save; vio_hist(v, 'R', 0, save, 0, nb); nst.in_refused++; return 0; }
        if (nb == VNET_RX_MAXBUF || !c->wr_len || (!mrg && c->wr_len < total)) {
            /* tiny buffers, or one buffer too small without MRG_RXBUF: the
             * frame is dropped, the buffers go back unused */
            q->last_avail = save;
            vio_hist(v, 'R', 0, save, 1, nb + 1);
            uint32_t give = nb + 1;
            for (uint32_t i = 0; i < give; i++) {
                VioChain *g = i ? &vn.rx_more : &vn.rx_first;
                if (virtq_pop(v, 0, g) <= 0) break;
                virtq_push_id(v, 0, g->head, 0);
            }
            virtq_kick_guest(v, 0);
            return 1;
        }
        /* this buffer takes bytes [off, off + k) of the header and frame */
        uint32_t k = total - off < c->wr_len ? total - off : (uint32_t)c->wr_len, hk = 0;
        if (off < VNET_HDR) {
            hk = VNET_HDR - off < k ? VNET_HDR - off : k;
            vio_write(v, c, 0, h + off, hk);
        }
        if (k > hk) vio_write(v, c, hk, f + (off + hk - VNET_HDR), k - hk);
        vn.rxu[nb].head = c->head; vn.rxu[nb].len = k;
        nb++;
        off += k;
    }
    if (mrg) { uint8_t nbuf[2]; vn_p16(nbuf, nb); vio_write(v, &vn.rx_first, 10, nbuf, 2); }
    for (uint32_t i = 0; i < nb; i++) virtq_push_id(v, 0, vn.rxu[i].head, vn.rxu[i].len);
    vn.rx_frames++;
    nst.in++; nst.in_b += n;
    virtq_kick_guest(v, 0);
    return 1;
}

/* ---- the device */
static void vnet_notify(VirtioDev *v, int q)
{
    (void)v;
    vn.notifies++;
    nst.wr++;   /* a kick is one VM exit */
    if (q == 1) vnet_tx_run();
    /* receive kicks are off; one that comes anyway needs nothing: the NAT
     * looks for buffers at its next poll */
}
static void vnet_dev_reset(VirtioDev *v)
{
    (void)v;
    vn.tx_more = 0;
}
/* Called from net_poll(): packets left by a long transmit batch, and the
 * receive queue's kicks kept off (a driver reset or a new queue set-up
 * puts the flag back). */
static void vnet_poll(void)
{
    if (!vnet_running()) return;
    if (vn.tx_more) vnet_tx_run();
    virtq_set_notify(&vn.v, 0, 0);
}
static void vnet_pci_add(void)
{
    virtio_pci_add(&vn.v);
    net_backend_reset();   /* the machine is starting again: forget its connections */
}

static void virtio_net_register(void)
{
    if (!g_net || !g_net_virtio) return;
    VirtioDev *v = &vn.v;
    v->slot = VNET_SLOT;
    v->virtio_id = 1;
    v->class_rev = 0x02000001u;
    v->bar = 0;
    v->nq = 2;
    v->qmax[0] = VNET_QSIZE; v->qmax[1] = VNET_QSIZE;
    v->dev_features = VNET_F_CSUM | VNET_F_GUEST_CSUM | VNET_F_MAC | VNET_F_GUEST_TSO4 | VNET_F_HOST_TSO4 |
                      VNET_F_HOST_TSO6 | VNET_F_MRG_RXBUF | VNET_F_STATUS | VIRTIO_F_RING_EVENT_IDX;
    memcpy(v->devcfg, e1k_mac, 6);
    vn_p16(v->devcfg + 6, 1);      /* status: link up */
    vn_p16(v->devcfg + 8, 1);      /* max_virtqueue_pairs (read only with MQ) */
    v->devcfg_len = 12;            /* mac, status, max_virtqueue_pairs, mtu (read only with MTU) */
    v->queue_notify = vnet_notify;
    v->dev_reset = vnet_dev_reset;
    v->irq_count = &nst.irqs;
    virtio_register(v);
    pci_add_device(vnet_pci_add);
}
