/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_virtio_net.c - see dev_virtio_net.h. */
#include "dev/dev_virtio_net.h"
#include "dev/dev_pci.h"
#include "dev/dev_e1000e.h"
#include "core/vslop_snap_dev.h"
#include "net/net_user.h"
#include "net/net_link.h"
#define VNET_SLOT        4
#define VNET_QSIZE       256
#define VNET_HDR         12u          /* struct virtio_net_hdr_v1 (VERSION_1: with num_buffers) */
#define VNET_TX_PASSES   4
#define VNET_GSO_ECN   0x80

struct vn_state vn;   /* card 0's (or the first virtio card's); the header's `vn` */
/* -nic's cards (net_user.h): vn below is the selected card's */
static struct vn_state vnx[NET_CARDS - 1];
static struct vn_state *const vn_all[NET_CARDS] = { &vn, &vnx[0], &vnx[1], &vnx[2] };
static struct vn_state *vn_cur = &vn;
#define vn (*vn_cur)
void vnet_select(int card) { vn_cur = vn_all[card]; }
static int vn_card(const VirtioDev *v)
{
    for (int i = 0; i < NET_CARDS; i++) if (&vn_all[i]->v == v) return i;
    return 0;
}

#ifndef VNET_TO_BACKEND             /* a test may catch the frames instead */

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
    if (!nlink_up(net_cur)) { nlink_dropped[0]++; return; }   /* the cable is out (net_link.h): the packet is handed back, nothing goes */
    vn.tx_frames++;
    vn.tx_work += len;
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
/* The smallest gso_size taken, as the e1000e's MSS floor (SEC-006, review
 * D6): below it one 64 KB packet would become thousands of segments under
 * the device lock. No real peer asks for less: RFC 879/1122 make 536 the
 * default, IPv6's minimum MTU gives 1220, and the NAT (today's only
 * backend) advertises NU_MSS. Linux's own floor (tcp_min_snd_mss, 48 less
 * options) is reached only against a peer advertising a tiny MSS. */
#define VNET_MSS_MIN 64u

static int vnet_segment(const uint8_t *p, uint32_t len, uint32_t l3, uint32_t l4, uint32_t mss)
{
    if (l3 + 40 > len || l4 + 20 > len || mss < VNET_MSS_MIN) return 0;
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
            vn.tx_work += len;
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

/* The transmit queue: everything waiting, with kicks off meanwhile, at
 * most VNET_TX_PASSES passes and VNET_TX_WORK_MAX bytes (AUD-08); the
 * rest from vnet_poll(), with the kicks still off. */
static void vnet_tx_run(void)
{
    VirtioDev *v = &vn.v;
    int any = 0;
    vn.tx_more = 0;
    vn.tx_work = 0;
    if (!vnet_running()) return;
    for (int pass = 0;; pass++) {
        if (pass == VNET_TX_PASSES) { vn.tx_more = 1; break; }   /* net_poll() comes back */
        virtq_set_notify(v, 1, 0);
        for (int k = 0; k < VNET_QSIZE; k++) {
            if (vn.tx_work >= VNET_TX_WORK_MAX) { vn.tx_more = 1; goto out; }
            int r = virtq_pop(v, 1, &vn.ch);
            if (r <= 0) break;
            uint16_t head = vn.ch.head;
            vn.tx_work += vn.ch.rd_len;   /* copied in */
            vnet_tx_one();
            virtq_push_id(v, 1, head, 0);
            any = 1;
        }
        if (!vnet_running() || !virtq_set_notify(v, 1, 1)) break;
    }
out:
    if (vn.tx_more) { vn.tx_pauses++; kick(); }   /* CPU 0 to machine_poll() soon */
    if (!any) return;
    nst.batches++;
    net_backend_flush();   /* the batch is over: one host send and one ACK per connection */
    virtq_kick_guest(v, 1);
}

/* ---- receive */
/* Room for `frames` more full-size frames? For the NAT's flow control. */
int vnet_rx_room(uint32_t frames)
{
    if (!vnet_running()) return 0;
    return virtq_avail_n(&vn.v, 0) >= frames;
}

/* The largest TCP frame the NAT may hand us whole (0: MSS-sized frames only). */
uint32_t vnet_tso_max(void)
{
    if (!vnet_running() || !vnet_has(VNET_F_GUEST_TSO4 | VNET_F_GUEST_CSUM | VNET_F_MRG_RXBUF)) return 0;
    return 65535u + 14u;
}

/* Deliver a frame to the guest. 1 = taken (or dropped), 0 = no receive
 * buffers: try again later. vnet_rx_gso (the NAT's MSS for this frame)
 * makes a TCP frame longer than one segment a GSO frame. */
int vnet_receive(const uint8_t *f, uint32_t n)
{
    VirtioDev *v = &vn.v;
    if (!nlink_up(net_cur)) { nlink_dropped[1]++; return 1; }   /* the cable is out: nothing arrives */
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
    net_select(vn_card(v));
    vn.notifies++;
    nst.wr++;   /* a kick is one VM exit */
    if (q == 1) vnet_tx_run();
    /* receive kicks are off; one that comes anyway needs nothing: the NAT
     * looks for buffers at its next poll */
}
static void vnet_dev_reset(VirtioDev *v)
{
    net_select(vn_card(v));
    vn.tx_more = 0;
}
/* The cable (net_link.h), the card selected: the configuration's status
 * field says VIRTIO_NET_S_LINK_UP while it is in. A change moves the
 * configuration generation and raises the configuration interrupt, as
 * the specification's device does (5.1.4.2); a driver that took
 * VIRTIO_NET_F_STATUS reads the field again, Linux's virtio_net from its
 * config_changed handler. Before the driver is ready the field alone. */
void vnet_link_loaded(void) { vn_p16(vn.v.devcfg + 6, nlink_up(net_cur) ? 1u : 0u); }
void vnet_link_changed(void)
{
    VirtioDev *v = &vn.v;
    if (!v->pci) return;
    vnet_link_loaded();
    v->cfg_gen++;
    if ((v->status & VIRTIO_S_DRIVER_OK) && !(v->status & VIRTIO_S_NEEDS_RST)) vio_irq_config(v);
}
/* Called from net_poll(): packets left by a long transmit batch, and the
 * receive queue's kicks kept off (a driver reset or a new queue set-up
 * puts the flag back). */
void vnet_poll(void)
{
    if (!vnet_running()) return;
    if (vn.tx_more) vnet_tx_run();
    virtq_set_notify(&vn.v, 0, 0);
}
static void vnet_pci_add_card(int card)
{
    net_select(card);
    virtio_pci_add(&vn.v);
    net_backend_reset();   /* the machine is starting again: forget its connections */
    net_select(0);
}
static void vnet_pci_add0(void) { vnet_pci_add_card(0); }
static void vnet_pci_add1(void) { vnet_pci_add_card(1); }
static void vnet_pci_add2(void) { vnet_pci_add_card(2); }
static void vnet_pci_add3(void) { vnet_pci_add_card(3); }
static void (*const vnet_pci_adders[NET_CARDS])(void) = { vnet_pci_add0, vnet_pci_add1, vnet_pci_add2, vnet_pci_add3 };

static void virtio_net_register_one(int card);
void virtio_net_register(void)
{
    for (int i = 0; i < net_ncards(); i++)
        if (net_card_virtio(i)) virtio_net_register_one(i);
    net_select(0);
}
static void virtio_net_register_one(int card)
{
    net_select(card);
    vn_cur = vn_all[card];   /* also with one card (net_select() does nothing then) */
    VirtioDev *v = &vn.v;
    v->slot = card ? (uint8_t)(NET_SLOT0 + card) : VNET_SLOT;
    v->virtio_id = 1;
    v->class_rev = 0x02000001u;
    v->bar = 0;
    v->nq = 2;
    v->qmax[0] = VNET_QSIZE; v->qmax[1] = VNET_QSIZE;
    v->dev_features = VNET_F_CSUM | VNET_F_GUEST_CSUM | VNET_F_MAC | VNET_F_GUEST_TSO4 | VNET_F_HOST_TSO4 |
                      VNET_F_HOST_TSO6 | VNET_F_MRG_RXBUF | VNET_F_STATUS | VIRTIO_F_RING_EVENT_IDX;
    net_card_mac(card, v->devcfg);
    vn_p16(v->devcfg + 6, nlink_up(card) ? 1u : 0u);   /* status: VIRTIO_NET_S_LINK_UP unless started with link=off */
    vn_p16(v->devcfg + 8, 1);      /* max_virtqueue_pairs (read only with MQ) */
    v->devcfg_len = 12;            /* mac, status, max_virtqueue_pairs, mtu (read only with MTU) */
    v->queue_notify = vnet_notify;
    /* no doorbell by default (VSLOP_DEBUG=doorbells makes one): with its
     * notifies on the doorbell thread, Linux's virtio_net stalled in an
     * HTTP download through the NAT in most runs of tests/test_net.sh
     * (NET_MODEL=virtio, KVM, 2026-12-28), and a kick() of CPU 0 after
     * each transmit batch did not cure it */
    v->dev_reset = vnet_dev_reset;
    v->irq_count = &nst.irqs;
    virtio_register(v);
    pci_add_device(vnet_pci_adders[card]);
}

/* ---------------------------------------------------------- snapshot
 * Every card in card order: u8 count, then per card u8 virtio; a virtio
 * card adds u8 present, its transport and u8 tx_more. Saved between
 * kicks (the control port's pause holds every vCPU), so no packet is half
 * done; frames the NAT holds for the guest are dropped with its
 * connections on load. */
void snap_save_vnet(SnapBuf *out)
{
    SnapBuf b = { 0 };
    int n = net_ncards();
    snap_pu8(&b, (uint8_t)n);
    for (int i = 0; i < n && i < NET_CARDS; i++) {
        const struct vn_state *s = vn_all[i];
        int virt = net_card_virtio(i);
        snap_pu8(&b, (uint8_t)virt);
        if (!virt) continue;
        snap_pu8(&b, (uint8_t)(s->v.pci != NULL));
        if (!s->v.pci) continue;
        snap_put_vio(&b, &s->v);
        snap_pu8(&b, (uint8_t)(s->tx_more != 0));
    }
    snap_section(out, SNAP_T_VNET, &b);
}
int snap_load_vnet(SnapRd *r, int apply)
{
    uint8_t n;
    if (!snap_gu8(r, &n)) return 0;
    if (n != net_ncards())
        return snap_fail("the snapshot was taken with %u network card(s); this machine has %d (-net, -nic)", n, net_ncards());
    VirtioDev *t = (VirtioDev *)malloc(NET_CARDS * sizeof *t);
    if (!t) return snap_fail("out of memory");
    uint8_t has[NET_CARDS] = { 0 }, more[NET_CARDS] = { 0 };
    int ok = 1;
    for (int i = 0; ok && i < n; i++) {
        uint8_t virt, present;
        const struct vn_state *s = vn_all[i];
        if (!snap_gu8(r, &virt)) { ok = 0; break; }
        if (virt != (uint8_t)net_card_virtio(i)) {
            ok = snap_fail("network card %d was %s in the snapshot; here it is %s", i, virt ? "virtio-net" : "an e1000e",
                           virt ? "an e1000e" : "virtio-net");
            break;
        }
        if (!virt) continue;
        ok = snap_gu8(r, &present) && present == (s->v.pci != NULL);
        if (ok && present) ok = snap_get_vio(r, &t[i], &s->v) && snap_gu8(r, &more[i]);
        has[i] = present;
    }
    if (ok && apply) {
        LOCK();
        for (int i = 0; i < n; i++) {
            if (!has[i]) continue;
            snap_vio_apply(&vn_all[i]->v, &t[i]);
            vn_all[i]->tx_more = more[i] != 0;
        }
        UNLOCK();
        if (n) snap_net_dropped = 1;
    }
    free(t);
    return ok;
}
const char *snap_vnet_needed(void)
{
    if (net_ncards() > 1)
        return "the snapshot was made by vslop 0.2, which did not save -nic cards; this machine has them: take a new snapshot";
    if (net_ncards() && net_card_virtio(0))
        return "the snapshot was made by vslop 0.2, which did not save the virtio-net card; take a new snapshot "
               "(or load it on a machine started with -net user,model=e1000e, if it was taken that way)";
    return NULL;
}
