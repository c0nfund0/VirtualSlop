/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_e1000e.c - see dev_e1000e.h. */
#include "dev/dev_e1000e.h"
#include "core/guest_mem.h"
#include "core/bus.h"
#include "core/vslop_snap_dev.h"
#include "net/net_user.h"
#include "net/net_link.h"
#define E1K_SLOT 4                /* card 0's; card i of -nic: NET_SLOT0 + i */
static int e1k_card;              /* which card (net_user.h) the e1000e is: its NAT is selected on entry */
static uint8_t e1k_slot = E1K_SLOT;
#define E1K_ICR_TXQE   0x00000002u
#define E1K_ICR_MDAC   0x00000200u
#define E1K_ICR_ASSERTED 0x80000000u

struct e1k_state e1k;
uint8_t e1k_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
int g_net;   /* -net user: the card and its backend are in the machine */

#ifndef VNET_DEFAULT

#endif
int g_net_virtio = VNET_DEFAULT;   /* -net user,model=virtio: dev_virtio_net.h instead of this card */
uint16_t vnet_rx_gso;

#define E1KR(off) e1k.r[(off) >> 2]

/* VSLOP_DEBUG=net: counters since the last line (net_user.h prints them
 * once a second), to see where a guest's network speed goes. */
struct nst_state nst;

static int e1k_dma_ok(void) { return e1k.fn && (e1k.fn->cfg[0x04] & 4); }   /* bus mastering on */

/* ---- interrupts */
static void e1k_irq_update(void)
{
    if (!e1k.fn) return;
    int lv = (E1KR(E1K_ICR) & E1KR(E1K_IMS) & ~E1K_ICR_ASSERTED) != 0;
    if (lv && !e1k.fn->irq_level) nst.irqs++;
    pci_irq(e1k.fn, lv);
}
static void e1k_cause(uint32_t c) { E1KR(E1K_ICR) |= c; e1k_irq_update(); }
static uint32_t e1k_icr_read(void)
{
    uint32_t icr = E1KR(E1K_ICR) & ~E1K_ICR_ASSERTED, ims = E1KR(E1K_IMS);
    if (icr & ims) icr |= E1K_ICR_ASSERTED;
    /* Clear on read when the interrupt is asserted or none are enabled;
     * with CTRL_EXT.IAME, the read also masks the causes in IAM. */
    if ((icr & E1K_ICR_ASSERTED) || !ims) {
        E1KR(E1K_ICR) = 0;
        if ((icr & E1K_ICR_ASSERTED) && (E1KR(E1K_CTRL_EXT) & 0x08000000u)) E1KR(E1K_IMS) &= ~E1KR(E1K_IAM);
    }
    e1k_irq_update();
    return icr;
}

/* ---- EEPROM and PHY */
static void e1k_eeprom_init(void)
{
    memset(e1k.eeprom, 0, sizeof e1k.eeprom);
    for (int i = 0; i < 3; i++) e1k.eeprom[i] = (uint16_t)(e1k_mac[2 * i] | e1k_mac[2 * i + 1] << 8);
    e1k.eeprom[0x04] = 0xFFFF;      /* LED settings: the defaults */
    e1k.eeprom[0x0A] = 0x0000;
    uint16_t sum = 0;
    for (int i = 0; i < 0x3F; i++) sum = (uint16_t)(sum + e1k.eeprom[i]);
    e1k.eeprom[0x3F] = (uint16_t)(0xBABA - sum);   /* words 0-3Fh add up to BABAh */
}
static void e1k_phy_reset(void)
{
    memset(e1k.phy, 0, sizeof e1k.phy);
    uint16_t *p = e1k.phy[0];
    p[0] = 0x1140;    /* control: autonegotiation on, 1000 Mb/s, full duplex */
    p[1] = 0x796D;    /* status: link up, autonegotiation complete, extended status */
    p[2] = 0x0141;    /* PHY identifier: BM PHY of the 82574, revision 1 */
    p[3] = 0x0CB1;
    p[4] = 0x0DE1;    /* advertised: 10/100 half and full, pause */
    p[5] = 0x45E1;    /* link partner: the same, acknowledged */
    p[6] = 0x000F;    /* autonegotiation expansion */
    p[7] = 0x2001;
    p[9] = 0x0E00;    /* 1000BASE-T control: advertise 1000 full and half */
    p[10] = 0x3C00;   /* 1000BASE-T status: partner can do 1000 full/half, receivers OK */
    p[15] = 0x3000;   /* extended status: 1000BASE-T full and half */
    p[17] = 0xAC00;   /* PHY specific status: 1000 Mb/s, full duplex, resolved, link up */
    e1k.phy_page = 0;
}
static void e1k_mdic_write(uint32_t v)
{
    int reg = (v >> 16) & 0x1F, phyaddr = (v >> 21) & 0x1F, op = (v >> 26) & 3;
    uint16_t *p = e1k.phy[e1k.phy_page < 63 ? e1k.phy_page : 63];
    if (phyaddr != 1) { E1KR(E1K_MDIC) = (v & 0x03FF0000u) | 0x50000000u; return; }   /* ready + error */
    if (op == 1) {   /* write */
        uint16_t d = (uint16_t)v;
        if (reg == 22) e1k.phy_page = d;                  /* page select */
        else if (reg == 31) e1k.phy_page = d >> 5;        /* page select, other addressing */
        else if (e1k.phy_page == 0 && (reg == 1 || reg == 2 || reg == 3 || reg == 5 || reg == 10 || reg == 15 || reg == 17)) { }  /* read-only */
        else if (e1k.phy_page == 0 && reg == 0) {
            if (d & 0x8000) { e1k_phy_reset(); }
            else p[0] = (uint16_t)(d & ~0x0200);            /* restart autonegotiation: done at once */
        } else p[reg] = d;
        E1KR(E1K_MDIC) = (v & 0x0FFFFFFFu) | 0x10000000u;
    } else if (op == 2) {   /* read */
        uint16_t d = reg == 22 ? e1k.phy_page : p[reg];
        if (e1k.phy_page == 0 && !nlink_up(e1k_card)) {   /* the cable is out (net_link.h) */
            if (reg == 1) d &= (uint16_t)~0x0024u;     /* basic status: link down, autonegotiation not complete */
            if (reg == 17) d &= (uint16_t)~0x0C00u;    /* PHY specific status: not resolved, real-time link down */
        }
        E1KR(E1K_MDIC) = (v & 0x0FFF0000u) | d | 0x10000000u;
    } else E1KR(E1K_MDIC) = v | 0x50000000u;
    if (v & 0x20000000u) e1k_cause(E1K_ICR_MDAC);   /* interrupt on completion */
}

/* ---- reset */
static void e1k_hw_reset(void)
{
    memset(e1k.r, 0, sizeof e1k.r);
    e1k.tx_more = 0;
    for (int q = 0; q < 2; q++) {
        e1k.txq[q].txp_n = 0; e1k.txq[q].txp_over = 0;
        memset(&e1k.txq[q].ctx, 0, sizeof e1k.txq[q].ctx);
    }
    e1k.tq = &e1k.txq[0];
    E1KR(E1K_CTRL) = 0x00100241u;        /* full duplex, set link up, 1000 Mb/s, D3 wake-up advertising */
    E1KR(E1K_EECD) = 0x00000300u;        /* EEPROM present, auto-read done; SPI, 64 words */
    E1KR(E1K_EEMNGCTL) = 0x00040000u;    /* configuration cycle done (port 0) */
    E1KR(E1K_PBA) = 0x00140014u;
    E1KR(0x0E00) = 0x07068302u;          /* LEDCTL */
    E1KR(E1K_RXCSUM) = 0x00000300u;
    E1KR(E1K_RAL0) = (uint32_t)e1k_mac[0] | e1k_mac[1] << 8 | e1k_mac[2] << 16 | (uint32_t)e1k_mac[3] << 24;
    E1KR(E1K_RAH0) = (uint32_t)e1k_mac[4] | e1k_mac[5] << 8 | 0x80000000u;   /* address valid */
    e1k_eeprom_init();
    e1k_phy_reset();
    e1k_irq_update();
}

/* ---- receive */
static uint32_t e1k_ring_n(uint32_t len_reg) { return E1KR(len_reg) / 16; }
static uint32_t e1k_rx_bufsize(void)
{
    uint32_t rctl = E1KR(E1K_RCTL), sz = (rctl >> 16) & 3;
    if (rctl & 0x02000000u) return sz == 1 ? 16384 : sz == 2 ? 8192 : sz == 3 ? 4096 : 2048;
    return sz == 0 ? 2048 : sz == 1 ? 1024 : sz == 2 ? 512 : 256;
}
/* Receive descriptors the guest has handed over and the card not yet used. */
static uint32_t e1k_rx_free(void)
{
    uint32_t n = e1k_ring_n(E1K_RDLEN), h = E1KR(E1K_RDH), t = E1KR(E1K_RDT);
    if (!n || h >= n || t >= n) return 0;
    return t >= h ? t - h : n - h + t;
}
/* Room for `frames` more full-size frames? For the backend's flow control. */
int e1k_rx_room(uint32_t frames)
{
    if (!e1k.fn || !(E1KR(E1K_RCTL) & 2) || !e1k_dma_ok()) return 0;
    uint32_t per = (1518 + e1k_rx_bufsize() - 1) / e1k_rx_bufsize();
    return e1k_rx_free() >= frames * per;
}
static uint32_t crc32_eth(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}
/* Deliver a frame (without CRC) to the guest. 1 = taken (or dropped because
 * receiving is off), 0 = no receive buffers: try again later. */
int e1k_receive(const uint8_t *frame, uint32_t len)
{
    if (!e1k.fn) return 1;
    if (!nlink_up(e1k_card)) { nlink_dropped[1]++; return 1; }   /* the cable is out: nothing arrives */
    if (!(E1KR(E1K_RCTL) & 2) || !e1k_dma_ok()) return 1;
    if (len > 16384) return 1;
    if (E1KR(E1K_RCTL) & 0x00000400u) {   /* packet split: not implemented */
        log_once(LOG_WARN, "e1000e: packet-split receive descriptors are not supported");
        return 1;
    }
    const uint8_t *src = frame;
    if (len < 60) {   /* pad runts to the Ethernet minimum, as the wire would */
        memcpy(e1k.rxb, frame, len); memset(e1k.rxb + len, 0, 60 - len);
        src = e1k.rxb; len = 60;
    }
    if (!(E1KR(E1K_RCTL) & 0x04000000u)) {   /* not stripping the CRC: it is part of the data */
        if (src != e1k.rxb) memcpy(e1k.rxb, src, len);
        uint32_t c = crc32_eth(e1k.rxb, len);
        for (int i = 0; i < 4; i++) e1k.rxb[len + i] = (uint8_t)(c >> (8 * i));
        src = e1k.rxb; len += 4;
    }
    uint32_t bs = e1k_rx_bufsize(), need = (len + bs - 1) / bs;
    if (e1k_rx_free() < need) { nst.in_refused++; e1k_cause(E1K_ICR_RXO); return 0; }
    uint32_t n = e1k_ring_n(E1K_RDLEN), h = E1KR(E1K_RDH);
    uint64_t base = (uint64_t)E1KR(E1K_RDBAH) << 32 | (E1KR(E1K_RDBAL) & ~0xFu);
    int ext = (E1KR(E1K_RFCTL) & 0x8000u) != 0;
    for (uint32_t done = 0; done < len; ) {
        uint8_t *d = gpa_ptr(base + (uint64_t)h * 16, 16);
        if (!d) return 1;
        uint64_t ba; memcpy(&ba, d, 8);
        uint32_t chunk = len - done < bs ? len - done : bs;
        uint8_t *b = gpa_ptr(ba, chunk);
        if (b) memcpy(b, src + done, chunk);
        done += chunk;
        int eop = done == len;
        /* status: done, end of packet, "ignore checksum indication" (the
         * guest checks checksums itself) */
        uint32_t st = 0x01 | (eop ? 0x02 : 0) | 0x04;
        /* the status word (DD) last, after a fence: a driver polling it on
         * another CPU must not see "done" beside a stale length. (The
         * extended format wrote the length after the status before.) */
        if (ext) {
            gm_st32(d + 8, 0);
            memset(d, 0, 8);
            d[12] = (uint8_t)chunk; d[13] = (uint8_t)(chunk >> 8); d[14] = d[15] = 0;
            gm_fence();
            gm_st32(d + 8, st);
        } else {
            d[8] = (uint8_t)chunk; d[9] = (uint8_t)(chunk >> 8);
            d[10] = d[11] = 0; d[14] = d[15] = 0;
            gm_fence();
            gm_st32(d + 12, st);   /* status, errors, special: 0 */
        }
        h = (h + 1) % n;
        E1KR(E1K_RDH) = h;
    }
    e1k.rx_frames++;
    nst.in++; nst.in_b += len;
    uint32_t cause = E1K_ICR_RXT0, thr = n >> (1 + ((E1KR(E1K_RCTL) >> 8) & 3));
    if (e1k_rx_free() <= thr) cause |= E1K_ICR_RXDMT0;
    e1k_cause(cause);
    return 1;
}

/* ---- transmit */
/* Internet checksum: add the big-endian 16-bit words of p[0..n) (an odd
 * last byte as the high half of a word) to the unfolded sum s. Summed 8
 * bytes at a time in host (little-endian) order: the ones' complement sum
 * of byte-swapped words is the byte-swapped sum (RFC 1071), swapped back at
 * the end. About 3.5 times faster than word by word; every frame the NAT
 * builds for the guest goes through here. */

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#error "csum_add() assumes a little-endian host"

#endif
uint32_t csum_add(uint32_t s, const uint8_t *p, uint32_t n)
{
    uint64_t a = 0, w;
    uint32_t i = 0;
    for (; n - i >= 8; i += 8) { memcpy(&w, p + i, 8); a += (w & 0xFFFFFFFFu) + (w >> 32); }
    uint8_t t[8] = { 0 };
    memcpy(t, p + i, n - i);
    memcpy(&w, t, 8); a += (w & 0xFFFFFFFFu) + (w >> 32);
    while (a >> 16) a = (a & 0xFFFF) + (a >> 16);
    return s + (uint32_t)((a >> 8) | (a & 0xFF) << 8);
}
uint16_t csum_fold(uint32_t s)
{
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)~s;
}
/* Insert a checksum over [css, cse] (cse 0 = to the end) at cso; `add` goes
 * into the sum too (TSO: the segment's length for the pseudo-header). */
static void e1k_csum_insert(uint8_t *p, uint32_t len, uint32_t css, uint32_t cso, uint32_t cse, uint32_t add)
{
    if (!cse || cse >= len) cse = len - 1;
    if (css > cse || cso + 2 > len) return;
    uint16_t c = csum_fold(csum_add(add, p + css, cse - css + 1));
    p[cso] = (uint8_t)(c >> 8); p[cso + 1] = (uint8_t)c;
}
static void e1k_send(uint8_t *p, uint32_t len)
{
    if (e1k.tq->tx_vle && (E1KR(E1K_CTRL) & 0x40000000u) && len >= 12 && len + 4 <= sizeof e1k.vbuf) {   /* CTRL.VME */
        uint8_t *q = e1k.vbuf;
        uint16_t vet = (uint16_t)E1KR(0x0038);
        memcpy(q, p, 12);
        q[12] = (uint8_t)(vet >> 8); q[13] = (uint8_t)vet; q[14] = (uint8_t)(e1k.tq->tx_vlan >> 8); q[15] = (uint8_t)e1k.tq->tx_vlan;
        memcpy(q + 16, p + 12, len - 12);
        p = q; len += 4;
    }
    e1k.tx_frames++;
    nst.out++; nst.out_b += len;
    e1k.tx_work += len;
    net_backend_tx(p, len);
}
/* A whole packet has been gathered: segment it and/or insert checksums. */
static void e1k_tx_packet(void)
{
    uint8_t *p = e1k.tq->txp;
    uint32_t len = e1k.tq->txp_n;
    int ixsm = e1k.tq->tx_popts & 1, txsm = (e1k.tq->tx_popts & 2) != 0;
    if (!nlink_up(e1k_card)) { nlink_dropped[0]++; return; }   /* the cable is out (net_link.h): the descriptors complete, nothing goes */
    nst.pk++; nst.pk_b += len;
    if (e1k.tq->tx_tse) nst.tso++;
    if (e1k.tq->tx_legacy_ic) {
        e1k_csum_insert(p, len, e1k.tq->tx_css, e1k.tq->tx_cso, 0, 0);
        e1k_send(p, len);
        return;
    }
    if (!e1k.tq->tx_tse) {
        if (ixsm) e1k_csum_insert(p, len, e1k.tq->ctx.ipcss, e1k.tq->ctx.ipcso, e1k.tq->ctx.ipcse, 0);
        if (txsm) e1k_csum_insert(p, len, e1k.tq->ctx.tucss, e1k.tq->ctx.tucso, e1k.tq->ctx.tucse, 0);
        e1k_send(p, len);
        return;
    }
    /* TCP segmentation: the first hdrlen bytes are the headers of every
     * segment; the rest is cut into mss-sized payloads. */
    uint32_t hl = e1k.tq->ctx.hdrlen, mss = e1k.tq->ctx.mss, ipcss = e1k.tq->ctx.ipcss, tucss = e1k.tq->ctx.tucss;
    int is_ip4 = (e1k.tq->ctx.tucmd & 0x02) != 0, is_tcp = (e1k.tq->ctx.tucmd & 0x01) != 0;
    /* an MSS below 64 (no real stack sends one) would cut one 64 KB packet
     * into 65,000 segments under the device lock (SEC-006): malformed too.
     * The headers must hold a whole TCP header (20 bytes; 8 for UDP): the
     * sequence number, flags and checksum are rewritten in each segment
     * (review D12). */
    if (hl > len || hl < tucss + (is_tcp ? 20u : 8u) || mss < 64 || ipcss + 20 > hl) { e1k_send(p, len); return; }
    /* A backend that ends the guest's TCP connections itself (the NAT) takes
     * an IPv4 TCP packet whole, as one big segment: no cutting up, no
     * checksums (it checks none), one frame instead of 45. Only the IP total
     * length is set, which the guest leaves for the card to fill in. */
    if (is_ip4 && is_tcp && ipcss == 14 && len - ipcss <= 65535 && !e1k.tq->tx_vle && net_backend_whole_tso()) {
        p[ipcss + 2] = (uint8_t)((len - ipcss) >> 8); p[ipcss + 3] = (uint8_t)(len - ipcss);
        e1k.tx_frames++;
        nst.tso_whole++; nst.out++; nst.out_b += len;
        e1k.tx_work += len;
        net_backend_tx(p, len);
        return;
    }
    uint32_t pay = len - hl, seq0 = 0, nseg = 0;
    if (is_tcp) seq0 = (uint32_t)p[tucss + 4] << 24 | p[tucss + 5] << 16 | p[tucss + 6] << 8 | p[tucss + 7];
    uint16_t id0 = (uint16_t)(p[ipcss + 4] << 8 | p[ipcss + 5]);
    uint8_t flags0 = is_tcp ? p[tucss + 13] : 0;
    /* the guest's seed: the pseudo-header checksum without the length */
    /* tucso comes from the guest's context descriptor: it must point inside
     * this packet, not at stale bytes after it (second review NEW-3) */
    if ((uint32_t)e1k.tq->ctx.tucso + 2 > hl) { e1k_send(p, len); return; }
    uint32_t seed = (uint32_t)(p[e1k.tq->ctx.tucso] << 8 | p[e1k.tq->ctx.tucso + 1]);
    for (uint32_t off = 0; off < pay || (pay == 0 && nseg == 0); off += mss, nseg++) {
        uint32_t chunk = pay - off < mss ? pay - off : mss, sl = hl + chunk;
        int last = off + chunk >= pay;
        uint8_t *s = e1k.seg;
        memcpy(s, p, hl);
        memcpy(s + hl, p + hl + off, chunk);
        if (is_ip4) {
            uint32_t tl = sl - ipcss;
            s[ipcss + 2] = (uint8_t)(tl >> 8); s[ipcss + 3] = (uint8_t)tl;
            uint16_t id = (uint16_t)(id0 + nseg);
            s[ipcss + 4] = (uint8_t)(id >> 8); s[ipcss + 5] = (uint8_t)id;
            if (ixsm) {
                s[e1k.tq->ctx.ipcso] = s[e1k.tq->ctx.ipcso + 1] = 0;
                e1k_csum_insert(s, sl, ipcss, e1k.tq->ctx.ipcso, e1k.tq->ctx.ipcse ? e1k.tq->ctx.ipcse : hl - 1, 0);
            }
        } else {   /* IPv6: payload length */
            uint32_t pl = sl - ipcss - 40;
            s[ipcss + 4] = (uint8_t)(pl >> 8); s[ipcss + 5] = (uint8_t)pl;
        }
        uint32_t l4 = sl - tucss;
        if (is_tcp) {
            uint32_t seq = seq0 + off;
            s[tucss + 4] = (uint8_t)(seq >> 24); s[tucss + 5] = (uint8_t)(seq >> 16);
            s[tucss + 6] = (uint8_t)(seq >> 8); s[tucss + 7] = (uint8_t)seq;
            if (!last) s[tucss + 13] = (uint8_t)(flags0 & ~0x09);   /* FIN and PSH only on the last */
        } else {   /* UDP */
            s[tucss + 4] = (uint8_t)(l4 >> 8); s[tucss + 5] = (uint8_t)l4;
        }
        if (txsm) {
            s[e1k.tq->ctx.tucso] = s[e1k.tq->ctx.tucso + 1] = 0;
            e1k_csum_insert(s, sl, tucss, e1k.tq->ctx.tucso, 0, seed + l4);
        }
        e1k_send(s, sl);
        if (last) break;
    }
}
/* Transmit queue q's registers: queue 1's sit 100h above queue 0's. */
#define E1K_TQ(reg, q) ((reg) + 0x100u * (uint32_t)(q))
static void e1k_tx_run(int q)
{
    e1k.tx_more &= ~(1u << q);
    if (!(E1KR(E1K_TCTL) & 2) || !e1k_dma_ok()) return;
    e1k.tq = &e1k.txq[q];
    const uint32_t TDH = E1K_TQ(E1K_TDH, q), TDT = E1K_TQ(E1K_TDT, q);
    uint32_t n = e1k_ring_n(E1K_TQ(E1K_TDLEN, q)), cause = 0;
    uint64_t base = (uint64_t)E1KR(E1K_TQ(E1K_TDBAH, q)) << 32 | (E1KR(E1K_TQ(E1K_TDBAL, q)) & ~0xFu);
    if (!n || E1KR(TDT) >= n) return;
    e1k.tx_work = 0;
    for (uint32_t done = 0; E1KR(TDH) != E1KR(TDT); done++) {
        /* SEC-006: a bounded amount of work per register write; the rest
         * from e1k_poll() (net_poll()), from TDH on, so the order holds.
         * A packet being gathered stays in txq[q] across the pause. */
        if (done >= E1K_TX_DESC_MAX || e1k.tx_work >= E1K_TX_WORK_MAX) {
            e1k.tx_more |= 1u << q;
            e1k.tx_pauses++;
            break;
        }
        uint32_t h = E1KR(TDH);
        if (h >= n) { E1KR(TDH) = 0; break; }
        uint8_t *dg = gpa_ptr(base + (uint64_t)h * 16, 16), d[16];
        if (!dg) break;
        memcpy(d, dg, 16);   /* read once: another vCPU may be changing it */
        uint64_t addr; memcpy(&addr, d, 8);
        uint32_t lo = rd32_p(d + 8), hi = rd32_p(d + 12);
        uint8_t cmd = (uint8_t)(lo >> 24);
        int dext = (cmd & 0x20) != 0, dtyp = (lo >> 20) & 0xF;
        if (dext && dtyp == 0) {   /* context descriptor */
            e1k.tq->ctx.ipcss = d[0]; e1k.tq->ctx.ipcso = d[1]; e1k.tq->ctx.ipcse = (uint16_t)(d[2] | d[3] << 8);
            e1k.tq->ctx.tucss = d[4]; e1k.tq->ctx.tucso = d[5]; e1k.tq->ctx.tucse = (uint16_t)(d[6] | d[7] << 8);
            e1k.tq->ctx.paylen = lo & 0xFFFFF; e1k.tq->ctx.tucmd = cmd;
            e1k.tq->ctx.hdrlen = (uint8_t)(hi >> 8); e1k.tq->ctx.mss = (uint16_t)(hi >> 16);
        } else {   /* data (extended) or legacy descriptor */
            uint32_t dl = dext ? (lo & 0xFFFFF) : (lo & 0xFFFF);
            if (e1k.tq->txp_n == 0 && !e1k.tq->txp_over) {   /* first descriptor of a packet */
                if (dext) {
                    e1k.tq->tx_popts = (uint8_t)(hi >> 8);
                    e1k.tq->tx_tse = (cmd & 0x04) != 0;
                    e1k.tq->tx_legacy_ic = 0;
                } else {
                    e1k.tq->tx_popts = 0; e1k.tq->tx_tse = 0;
                    e1k.tq->tx_legacy_ic = (cmd & 0x04) != 0;
                    e1k.tq->tx_cso = (uint8_t)(lo >> 16); e1k.tq->tx_css = (uint8_t)(hi >> 8);
                }
            }
            if (cmd & 0x40) { e1k.tq->tx_vle = 1; e1k.tq->tx_vlan = (uint16_t)(hi >> 16); }
            if (e1k.tq->txp_n + dl > sizeof e1k.tq->txp) e1k.tq->txp_over = 1;
            else if (dl) {
                uint8_t *b = gpa_ptr(addr, dl);
                if (b) memcpy(e1k.tq->txp + e1k.tq->txp_n, b, dl); else e1k.tq->txp_over = 1;
                e1k.tq->txp_n += dl;
                e1k.tx_work += dl;
            }
            if (cmd & 0x01) {   /* end of packet */
                if (!e1k.tq->txp_over && e1k.tq->txp_n) e1k_tx_packet();
                e1k.tq->txp_n = 0; e1k.tq->txp_over = 0; e1k.tq->tx_vle = 0;
            }
        }
        if (cmd & 0x08) { dg[12] |= 1; cause |= E1K_ICR_TXDW; }   /* report status: descriptor done */
        E1KR(TDH) = (h + 1) % n;
    }
    nst.batches++;
    net_backend_flush();   /* the batch is over: one host send and one ACK per connection */
    if (E1KR(TDH) == E1KR(TDT)) cause |= E1K_ICR_TXQE;
    if (cause) e1k_cause(cause);
    if (e1k.tx_more) kick();   /* CPU 0 to machine_poll() soon */
}
/* From net_poll(): what a long transmit batch left (SEC-006). */
void e1k_poll(void)
{
    if (!e1k.fn || !e1k.tx_more) return;
    for (int q = 0; q < 2; q++)
        if (e1k.tx_more & (1u << q)) {
            if (E1KR(E1K_TQ(E1K_TDH, q)) != E1KR(E1K_TQ(E1K_TDT, q))) e1k_tx_run(q);
            else e1k.tx_more &= ~(1u << q);
        }
}

/* The cable went in or out (net_link.c, the card selected): STATUS.LU and
 * the PHY's bits follow nlink_up() on their next read; the guest hears of
 * it through the LSC cause, as from the hardware. */
void e1k_link_changed(void)
{
    if (!e1k.fn) return;
    e1k_cause(E1K_ICR_LSC);
}

/* ---- register access */
static uint32_t e1k_reg_read(uint32_t off)
{
    off &= E1K_MMIO_SIZE - 4;
    switch (off) {
    case E1K_STATUS: {
        uint32_t s = 0x00000083u;                                   /* full duplex, link up, 1000 Mb/s */
        if (!nlink_up(e1k_card)) s &= ~0x00000002u;                 /* LU: the cable is out (net_link.h) */
        if (!(E1KR(E1K_CTRL) & 4)) s |= 0x00080000u;                /* GIO master enabled */
        return s | (E1KR(E1K_STATUS) & 0x00000300u); }
    case E1K_ICR: return e1k_icr_read();
    case E1K_ICS: case E1K_IMC: return 0;
    case E1K_SYSTIML: return (uint32_t)host_ns();
    case E1K_SYSTIMH: return (uint32_t)(host_ns() >> 32);
    default: break;
    }
    if (off >= E1K_STATS && off < E1K_STATS_END) return 0;   /* statistics: nothing counted */
    return E1KR(off);
}
static void e1k_reg_write(uint32_t off, uint32_t v)
{
    off &= E1K_MMIO_SIZE - 4;
    switch (off) {
    case E1K_CTRL:
        if (v & 0x04000000u) { e1k_hw_reset(); return; }     /* device reset; self-clearing */
        if (v & 0x80000000u) e1k_phy_reset();                 /* PHY reset */
        E1KR(off) = v & ~0x84000000u;
        return;
    case E1K_STATUS: E1KR(off) &= ~(v & 0x00000400u); return;   /* PHY reset asserted: write 1 to clear */
    case E1K_EECD: E1KR(off) = (v & ~0x00000300u) | 0x00000300u; return;
    case E1K_EERD: {
        uint32_t a = (v >> 2) & 0x3FFF;
        uint16_t w = a < 64 ? e1k.eeprom[a] : 0xFFFF;
        E1KR(off) = (v & 0xFFFC) | 2u | (uint32_t)w << 16;   /* done */
        return; }
    case E1K_MDIC: e1k_mdic_write(v); return;
    case E1K_ICR: E1KR(off) &= ~v; e1k_irq_update(); return;   /* write 1 to clear */
    case E1K_ICS: e1k_cause(v & ~E1K_ICR_ASSERTED); return;
    case E1K_IMS: E1KR(E1K_IMS) |= v; e1k_irq_update(); return;
    case E1K_IMC: E1KR(E1K_IMS) &= ~v; e1k_irq_update(); return;
    case E1K_TCTL: E1KR(off) = v; e1k_tx_run(0); e1k_tx_run(1); return;
    case E1K_RDLEN: case E1K_TDLEN: case E1K_TQ(E1K_TDLEN, 1): E1KR(off) = v & 0xFFF80u; return;
    case E1K_RDH: case E1K_RDT: case E1K_TDH: case E1K_TQ(E1K_TDH, 1): E1KR(off) = v & 0xFFFF; return;
    case E1K_TDT: E1KR(off) = v & 0xFFFF; e1k_tx_run(0); return;
    case E1K_TQ(E1K_TDT, 1): E1KR(off) = v & 0xFFFF; e1k_tx_run(1); return;
    case E1K_SYSTIML: case E1K_SYSTIMH: return;
    default: break;
    }
    if (off >= E1K_STATS && off < E1K_STATS_END) return;
    E1KR(off) = v;
}

static uint64_t e1k_mmio_rd(void *ctx, uint64_t a, int sz)
{
    net_select(e1k_card);
    (void)ctx;
    nst.rd++;
    uint32_t off = (uint32_t)(a - pci_bar_addr(e1k.fn, 0));
    if (sz == 8) return e1k_reg_read(off) | (uint64_t)e1k_reg_read(off + 4) << 32;
    uint32_t v = e1k_reg_read(off & ~3u) >> (8 * (off & 3));
    return sz == 4 ? v : v & ((1u << (8 * sz)) - 1);
}
static void e1k_mmio_wr(void *ctx, uint64_t a, int sz, uint64_t v)
{
    net_select(e1k_card);
    (void)ctx;
    nst.wr++;
    uint32_t off = (uint32_t)(a - pci_bar_addr(e1k.fn, 0));
    if (sz == 8) { e1k_reg_write(off, (uint32_t)v); e1k_reg_write(off + 4, (uint32_t)(v >> 32)); return; }
    if (sz < 4) {   /* partial: merge into the stored value */
        uint32_t sh = 8 * (off & 3), m = ((sz == 1 ? 0xFFu : 0xFFFFu) << sh);
        v = (E1KR(off & ~3u) & ~m) | (((uint32_t)v << sh) & m);
        off &= ~3u;
    }
    e1k_reg_write(off, (uint32_t)v);
}
static uint32_t e1k_io_in(void *ctx, uint16_t port, int sz)
{
    net_select(e1k_card);
    (void)ctx; (void)sz;
    uint32_t off = (uint32_t)(port - pci_bar_addr(e1k.fn, 2));
    if (off < 4) return e1k.ioaddr;
    if (off < 8) return e1k_reg_read(e1k.ioaddr);
    return 0xFFFFFFFFu;
}
static void e1k_io_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    net_select(e1k_card);
    (void)ctx; (void)sz;
    uint32_t off = (uint32_t)(port - pci_bar_addr(e1k.fn, 2));
    if (off < 4) e1k.ioaddr = v & (E1K_MMIO_SIZE - 4);
    else if (off < 8) e1k_reg_write(e1k.ioaddr, v);
}

/* ---- PCI */
static void e1k_cfg_written(PciFn *f)
{
    net_select(e1k_card);
    uint64_t m = pci_bar_addr(f, 0), io = pci_bar_addr(f, 2);
    if (m) bus_move_mmio(e1k.mmio_h, m, m + E1K_MMIO_SIZE - 1); else bus_move_mmio(e1k.mmio_h, 1, 0);
    if (io) bus_move_port(e1k.io_h, (uint16_t)io, (uint16_t)(io + 31)); else bus_move_port(e1k.io_h, 1, 0);
    e1k_irq_update();   /* MSI or INTx may have been switched */
}
static void e1k_pci_add(void)
{
    net_select(e1k_card);
    PciFn *f = pci_fn_new(e1k_slot, 0, 0x8086, 0x10D3, 0x02000000u, 0x00);
    pci_put16(f, 0x2C, 0x8086);           /* subsystem vendor */
    pci_put16(f, 0x2E, 0x0000);
    f->cfg[0x3D] = 1;                     /* interrupt pin A */
    pci_bar_mem(f, 0, E1K_MMIO_SIZE, 0, 0);
    pci_bar_io(f, 2, 32);
    for (int i = 0x40; i < 0x100; i++) f->wmask[i] = 0;
    /* capabilities: MSI (D0h) -> power management (C8h) -> PCI Express (E0h) */
    f->cfg[0xE0] = 0x10; f->cfg[0xE1] = 0x00;
    pci_put16(f, 0xE2, 0x0002);           /* PCIe capability version 2, endpoint */
    f->cfg[0xE4] = 0x00;                  /* device capabilities: 128-byte payload */
    f->wmask[0xE8] = 0xFF; f->wmask[0xE9] = 0x7F;   /* device control */
    pci_put16(f, 0xEC, 0x0011); f->cfg[0xEE] = 0x00;   /* link: 2.5 GT/s, x1 */
    f->wmask[0xF0] = 0xFF; f->wmask[0xF1] = 0x0F;   /* link control */
    pci_put16(f, 0xF2, 0x1011);           /* link status: 2.5 GT/s, x1, slot clock */
    f->cfg[0xC8] = 0x01; f->cfg[0xC9] = 0xE0;
    pci_put16(f, 0xCA, 0x0022);           /* PM version 2 (D0/D3 only) */
    f->wmask[0xCC] = 0x03; f->wmask[0xCD] = 0x81;   /* PMCSR: power state, PME enable/status */
    f->cfg[0x34] = 0xC8;
    f->cfg[0x06] |= 0x10;
    pci_add_msi(f, 0xD0);
    f->cfg_written = e1k_cfg_written;
    e1k.fn = f;
    e1k_hw_reset();
    net_backend_reset();   /* the machine is starting again: forget its connections */
    e1k_cfg_written(f);
}

void e1k_register(void)
{
    if (!g_net) return;
    e1k_card = -1;
    for (int i = 0; i < net_ncards(); i++)
        if (!net_card_virtio(i)) {
            if (e1k_card >= 0) die("-net/-nic: only one network card can be an e1000e (model=e1000e)");
            e1k_card = i;
        }
    if (e1k_card < 0) { e1k_card = 0; return; }
    e1k_slot = e1k_card ? (uint8_t)(NET_SLOT0 + e1k_card) : E1K_SLOT;
    net_card_mac(e1k_card, e1k_mac);
    e1k.mmio_h = bus_add_mmio(1, 0, e1k_mmio_rd, e1k_mmio_wr, NULL);
    e1k.io_h = bus_add_port(1, 0, e1k_io_in, e1k_io_out, NULL);
    pci_add_device(e1k_pci_add);
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* -------------------------------------------------------------- e1000e
 * The register file, EEPROM, PHY and each transmit queue's gathering
 * state (with the part of a packet already gathered); the NAT's
 * connections are dropped on load (snap_dev_finish()). */
static void snap_put_txq(SnapBuf *b, const struct E1kTxq *q)
{
    uint32_t n = q->txp_n > sizeof q->txp ? 0 : q->txp_n;
    snap_pbytes(b, q->txp, n);
    snap_pu8(b, (uint8_t)q->txp_over); snap_pu8(b, q->tx_popts);
    snap_pu8(b, (uint8_t)q->tx_tse); snap_pu8(b, (uint8_t)q->tx_vle); snap_pu8(b, (uint8_t)q->tx_legacy_ic);
    snap_pu8(b, q->tx_cso); snap_pu8(b, q->tx_css); snap_pu16(b, q->tx_vlan);
    snap_pu8(b, q->ctx.ipcss); snap_pu8(b, q->ctx.ipcso); snap_pu8(b, q->ctx.tucss); snap_pu8(b, q->ctx.tucso);
    snap_pu16(b, q->ctx.ipcse); snap_pu16(b, q->ctx.tucse); snap_pu32(b, q->ctx.paylen);
    snap_pu8(b, q->ctx.tucmd); snap_pu8(b, q->ctx.hdrlen); snap_pu16(b, q->ctx.mss);
}
static int snap_get_txq(SnapRd *r, struct E1kTxq *q)
{
    uint32_t n;
    uint8_t over, tse, vle, lic;
    if (!snap_gu32(r, &n) || n > sizeof q->txp || !snap_get(r, q->txp, n)) return 0;
    q->txp_n = n;
    if (!snap_gu8(r, &over) || !snap_gu8(r, &q->tx_popts) || !snap_gu8(r, &tse) || !snap_gu8(r, &vle) || !snap_gu8(r, &lic) ||
        !snap_gu8(r, &q->tx_cso) || !snap_gu8(r, &q->tx_css) || !snap_gu16(r, &q->tx_vlan) ||
        !snap_gu8(r, &q->ctx.ipcss) || !snap_gu8(r, &q->ctx.ipcso) || !snap_gu8(r, &q->ctx.tucss) || !snap_gu8(r, &q->ctx.tucso) ||
        !snap_gu16(r, &q->ctx.ipcse) || !snap_gu16(r, &q->ctx.tucse) || !snap_gu32(r, &q->ctx.paylen) ||
        !snap_gu8(r, &q->ctx.tucmd) || !snap_gu8(r, &q->ctx.hdrlen) || !snap_gu16(r, &q->ctx.mss)) return 0;
    q->txp_over = over; q->tx_tse = tse; q->tx_vle = vle; q->tx_legacy_ic = lic;
    return 1;
}
void snap_save_e1k(SnapBuf *out)
{
    SnapBuf b = { 0 };
    snap_pu8(&b, (uint8_t)(g_net != 0));
    if (g_net) {
        snap_pu32(&b, E1K_MMIO_SIZE / 4);
        for (uint32_t i = 0; i < E1K_MMIO_SIZE / 4; i++) snap_pu32(&b, e1k.r[i]);
        for (int i = 0; i < 64; i++) snap_pu16(&b, e1k.eeprom[i]);
        for (int p = 0; p < 64; p++) for (int i = 0; i < 32; i++) snap_pu16(&b, e1k.phy[p][i]);
        snap_pu16(&b, e1k.phy_page); snap_pu32(&b, e1k.ioaddr);
        snap_put_txq(&b, &e1k.txq[0]); snap_put_txq(&b, &e1k.txq[1]);
        snap_pu8(&b, (uint8_t)(e1k.tq == &e1k.txq[1]));
        snap_pu64(&b, e1k.rx_frames); snap_pu64(&b, e1k.tx_frames);
    }
    snap_section(out, SNAP_T_E1K, &b);
}
int snap_load_e1k(SnapRd *r, int apply)
{
    uint8_t present;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (g_net != 0)) return snap_fail("the snapshot was taken %s -net; this machine is the other way", present ? "with" : "without");
    if (!present) return 1;
    /* parsed into heap copies first: e1k's own buffers are large */
    uint32_t *rr = (uint32_t *)malloc(E1K_MMIO_SIZE);
    uint16_t *phy = (uint16_t *)malloc(64 * 32 * sizeof *phy);
    struct E1kTxq *tq = (struct E1kTxq *)malloc(2 * sizeof *tq);
    int ok = rr && phy && tq;
    if (!ok) { free(rr); free(phy); free(tq); return snap_fail("out of memory"); }
    uint16_t ee[64], page = 0; uint32_t nr, ioaddr = 0; uint8_t q1 = 0; uint64_t rxf = 0, txf = 0;
    tq[0] = e1k.txq[0]; tq[1] = e1k.txq[1];
    ok = snap_gu32(r, &nr) && nr == E1K_MMIO_SIZE / 4;
    for (uint32_t i = 0; ok && i < nr; i++) ok = snap_gu32(r, &rr[i]);
    for (int i = 0; ok && i < 64; i++) ok = snap_gu16(r, &ee[i]);
    for (int i = 0; ok && i < 64 * 32; i++) ok = snap_gu16(r, &phy[i]);
    ok = ok && snap_gu16(r, &page) && snap_gu32(r, &ioaddr) &&
         snap_get_txq(r, &tq[0]) && snap_get_txq(r, &tq[1]) && snap_gu8(r, &q1) &&
         snap_gu64(r, &rxf) && snap_gu64(r, &txf);
    if (ok && apply) {
        LOCK();
        memcpy(e1k.r, rr, sizeof e1k.r);
        memcpy(e1k.eeprom, ee, sizeof e1k.eeprom);
        for (int p = 0; p < 64; p++) for (int i = 0; i < 32; i++) e1k.phy[p][i] = phy[p * 32 + i];
        e1k.phy_page = page; e1k.ioaddr = ioaddr;
        e1k.txq[0] = tq[0]; e1k.txq[1] = tq[1];
        e1k.tq = &e1k.txq[q1 ? 1 : 0];
        e1k.rx_frames = rxf; e1k.tx_frames = txf;
        e1k.tx_more = 3;   /* descriptors the saved machine had left: e1k_poll() looks */
        UNLOCK();
        snap_net_dropped = 1;
    }
    free(rr); free(phy); free(tq);
    return ok;
}
