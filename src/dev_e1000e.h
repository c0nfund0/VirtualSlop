/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_e1000e.h - network card: Intel 82574L gigabit Ethernet ("e1000e").
 *
 * Included by vslop_core.h when built; present in the machine only with
 * `-net user`. PCI function 00:04.0, 8086:10D3, class 0200h (Ethernet), the
 * card Linux (e1000e) and Windows drive with built-in drivers. Written from
 * the 82574 datasheet's register descriptions and checked against what the
 * Linux driver does with them; no code from other emulators.
 *
 *   BAR0  memory, 128 KB: the registers
 *   BAR2  I/O, 32 ports: IOADDR (+0) selects a register, IODATA (+4) reads
 *         or writes it
 *   interrupt: MSI (capability at D0h), else INTx pin A. No MSI-X: a driver
 *   that asks for it (Linux does) falls back to MSI.
 *
 * What is modelled:
 *  - EEPROM (64 words, read through EERD) holding the MAC address and a valid
 *    checksum; RAL0/RAH0 loaded from it at reset, as the hardware's auto-read.
 *  - PHY (BM, id 0141:0CB1) through MDIC, link always up at 1000 Mb/s full
 *    duplex, autonegotiation complete; STATUS says the same.
 *  - Interrupt causes ICR/ICS/IMS/IMC with auto-mask (CTRL_EXT.IAME + IAM)
 *    and clear-on-read. Throttling and delay registers are stored and
 *    ignored: every interrupt is immediate.
 *  - Receive queue 0: legacy or extended descriptors (RFCTL.EXTEN), buffer
 *    size from RCTL, a frame may span descriptors, CRC appended unless
 *    RCTL.SECRC, RXT0/RXDMT0/RXO causes. Packet-split descriptors are not
 *    implemented (Linux only uses them with jumbo frames).
 *    Receive queue 1 (RSS) is not implemented: every frame arrives on queue
 *    0, which a driver with RSS on accepts.
 *  - Transmit queues 0 and 1 (registers 100h apart, each with its own
 *    context and packet being gathered): Windows' driver with RSS on puts
 *    each flow on one of the two, so ignoring queue 1 silently lost about
 *    a third of its connections and DNS queries. Both:
 *    legacy descriptors (with their checksum insert) and
 *    extended context + data descriptors: IP and TCP/UDP checksum offload
 *    and TCP segmentation (TSO, IPv4 and IPv6); VLAN tag insertion. IPv4
 *    TCP TSO packets go to the NAT whole (net_backend_whole_tso()).
 *  - Statistics registers read as 0. Everything else is plain storage.
 *
 * The other end of the cable is a backend (net_user.h): frames the guest
 * sends go to net_backend_tx(), and net_backend_flush() follows each batch
 * (one pass over the transmit ring); the backend delivers frames with
 * e1k_receive(), which refuses them (returns 0) while the guest has no
 * receive buffers free, so the backend can hold them back.
 */

#define E1K_SLOT 4
#define E1K_MMIO_SIZE 0x20000u

/* register offsets (bytes) */
enum {
    E1K_CTRL = 0x0000, E1K_STATUS = 0x0008, E1K_EECD = 0x0010, E1K_EERD = 0x0014, E1K_CTRL_EXT = 0x0018,
    E1K_MDIC = 0x0020, E1K_ICR = 0x00C0, E1K_ITR = 0x00C4, E1K_ICS = 0x00C8, E1K_IMS = 0x00D0,
    E1K_IMC = 0x00D8, E1K_IAM = 0x00E0, E1K_RCTL = 0x0100, E1K_TCTL = 0x0400, E1K_EXTCNF_CTRL = 0x0F00,
    E1K_PBA = 0x1000, E1K_EEMNGCTL = 0x1010, E1K_RDBAL = 0x2800, E1K_RDBAH = 0x2804, E1K_RDLEN = 0x2808,
    E1K_RDH = 0x2810, E1K_RDT = 0x2818, E1K_TDBAL = 0x3800, E1K_TDBAH = 0x3804, E1K_TDLEN = 0x3808,
    E1K_TDH = 0x3810, E1K_TDT = 0x3818, E1K_STATS = 0x4000, E1K_STATS_END = 0x4100, E1K_RXCSUM = 0x5000,
    E1K_RFCTL = 0x5008, E1K_RAL0 = 0x5400, E1K_RAH0 = 0x5404, E1K_SYSTIML = 0xB600, E1K_SYSTIMH = 0xB604
};
/* interrupt causes */
#define E1K_ICR_TXDW   0x00000001u
#define E1K_ICR_TXQE   0x00000002u
#define E1K_ICR_LSC    0x00000004u
#define E1K_ICR_RXDMT0 0x00000010u
#define E1K_ICR_RXO    0x00000040u
#define E1K_ICR_RXT0   0x00000080u
#define E1K_ICR_MDAC   0x00000200u
#define E1K_ICR_ASSERTED 0x80000000u

static struct {
    PciFn *fn;
    int mmio_h, io_h;
    uint32_t r[E1K_MMIO_SIZE / 4];   /* register file; most registers are plain storage */
    uint16_t eeprom[64];
    uint16_t phy[64][32];            /* [page][register]; pages 63 and up share the last one */
    uint16_t phy_page;
    uint32_t ioaddr;                 /* BAR2's IOADDR */
    /* transmit, per queue: the 82574L has two, and Windows' driver uses
     * both (it picks one per flow), so each keeps its own context and the
     * packet it is gathering. tq: the queue e1k_tx_run() is working on. */
    struct E1kTxq {
        uint8_t txp[65536 + 256];        /* the packet being gathered from data descriptors */
        uint32_t txp_n;
        int txp_over;                    /* more than fits: dropped at its end */
        uint8_t tx_popts;                /* data descriptor options of the packet's first descriptor */
        int tx_tse, tx_vle, tx_legacy_ic;
        uint8_t tx_cso, tx_css;          /* legacy checksum insert */
        uint16_t tx_vlan;
        struct { uint8_t ipcss, ipcso, tucss, tucso; uint16_t ipcse, tucse; uint32_t paylen;
                 uint8_t tucmd, hdrlen; uint16_t mss; } ctx;
    } txq[2], *tq;
    uint8_t seg[65536 + 256];        /* one TSO segment */
    uint8_t vbuf[65536 + 260];       /* a frame with its VLAN tag inserted */
    uint8_t rxb[16384 + 64];         /* a received frame, padded or with its CRC */
    uint64_t rx_frames, tx_frames;
} e1k;
static uint8_t e1k_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static int g_net;   /* -net user: the card and its backend are in the machine */
#ifndef VNET_DEFAULT
#define VNET_DEFAULT 1     /* -net user means virtio-net (default since 2026-12-18); ,model=e1000e for the Intel card */
#endif
static int g_net_virtio = VNET_DEFAULT;   /* -net user,model=virtio: dev_virtio_net.h instead of this card */
static uint16_t vnet_rx_gso;   /* the NAT's MSS for the frame it delivers now (0 = none; dev_virtio_net.h) */

static void net_backend_tx(const uint8_t *frame, uint32_t len);   /* net_user.h */
static void net_backend_flush(void);                               /* end of a batch of net_backend_tx() */
static int net_backend_whole_tso(void);   /* takes a TSO packet whole (an IPv4 TCP frame up to 64 KB) */
static void net_backend_reset(void);

#define E1KR(off) e1k.r[(off) >> 2]

/* VSLOP_DEBUG=net: counters since the last line (net_user.h prints them
 * once a second), to see where a guest's network speed goes. */
static struct {
    uint64_t rd, wr, irqs;                /* register reads / writes (each a VM exit), interrupts raised */
    uint64_t pk, pk_b;                    /* packets the guest handed over (after gathering), their bytes */
    uint64_t tso, tso_whole;              /* of those, TSO packets; given to the NAT whole */
    uint64_t out, out_b;                  /* frames to the backend (segments count one each), bytes */
    uint64_t in, in_b, in_refused;        /* frames into the guest, bytes; refused for want of buffers */
    uint64_t batches;                     /* passes over the transmit ring with work in them */
} nst;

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
        E1KR(E1K_MDIC) = (v & 0x0FFF0000u) | d | 0x10000000u;
    } else E1KR(E1K_MDIC) = v | 0x50000000u;
    if (v & 0x20000000u) e1k_cause(E1K_ICR_MDAC);   /* interrupt on completion */
}

/* ---- reset */
static void e1k_hw_reset(void)
{
    memset(e1k.r, 0, sizeof e1k.r);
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
static int e1k_rx_room(uint32_t frames)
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
static int e1k_receive(const uint8_t *frame, uint32_t len)
{
    if (!e1k.fn) return 1;
    if (!(E1KR(E1K_RCTL) & 2) || !e1k_dma_ok()) return 1;
    if (len > 16384) return 1;
    if (E1KR(E1K_RCTL) & 0x00000400u) {   /* packet split: not implemented */
        static int told;
        if (!told++) fprintf(stderr, "vslop: e1000e: packet-split receive descriptors are not supported\n");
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
static uint32_t csum_add(uint32_t s, const uint8_t *p, uint32_t n)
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
static uint16_t csum_fold(uint32_t s)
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
    net_backend_tx(p, len);
}
/* A whole packet has been gathered: segment it and/or insert checksums. */
static void e1k_tx_packet(void)
{
    uint8_t *p = e1k.tq->txp;
    uint32_t len = e1k.tq->txp_n;
    int ixsm = e1k.tq->tx_popts & 1, txsm = (e1k.tq->tx_popts & 2) != 0;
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
     * into 65,000 segments under the device lock (SEC-006): malformed too */
    if (hl > len || hl < tucss + 8 || mss < 64 || ipcss + 20 > hl) { e1k_send(p, len); return; }
    /* A backend that ends the guest's TCP connections itself (the NAT) takes
     * an IPv4 TCP packet whole, as one big segment: no cutting up, no
     * checksums (it checks none), one frame instead of 45. Only the IP total
     * length is set, which the guest leaves for the card to fill in. */
    if (is_ip4 && is_tcp && ipcss == 14 && len - ipcss <= 65535 && !e1k.tq->tx_vle && net_backend_whole_tso()) {
        p[ipcss + 2] = (uint8_t)((len - ipcss) >> 8); p[ipcss + 3] = (uint8_t)(len - ipcss);
        e1k.tx_frames++;
        nst.tso_whole++; nst.out++; nst.out_b += len;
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
    if (!(E1KR(E1K_TCTL) & 2) || !e1k_dma_ok()) return;
    e1k.tq = &e1k.txq[q];
    const uint32_t TDH = E1K_TQ(E1K_TDH, q), TDT = E1K_TQ(E1K_TDT, q);
    uint32_t n = e1k_ring_n(E1K_TQ(E1K_TDLEN, q)), cause = 0;
    uint64_t base = (uint64_t)E1KR(E1K_TQ(E1K_TDBAH, q)) << 32 | (E1KR(E1K_TQ(E1K_TDBAL, q)) & ~0xFu);
    if (!n || E1KR(TDT) >= n) return;
    for (int guard = 0; E1KR(TDH) != E1KR(TDT) && guard < 65536; guard++) {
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
}

/* ---- register access */
static uint32_t e1k_reg_read(uint32_t off)
{
    off &= E1K_MMIO_SIZE - 4;
    switch (off) {
    case E1K_STATUS: {
        uint32_t s = 0x00000083u;                                   /* full duplex, link up, 1000 Mb/s */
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
    (void)ctx;
    nst.rd++;
    uint32_t off = (uint32_t)(a - pci_bar_addr(e1k.fn, 0));
    if (sz == 8) return e1k_reg_read(off) | (uint64_t)e1k_reg_read(off + 4) << 32;
    uint32_t v = e1k_reg_read(off & ~3u) >> (8 * (off & 3));
    return sz == 4 ? v : v & ((1u << (8 * sz)) - 1);
}
static void e1k_mmio_wr(void *ctx, uint64_t a, int sz, uint64_t v)
{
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
    (void)ctx; (void)sz;
    uint32_t off = (uint32_t)(port - pci_bar_addr(e1k.fn, 2));
    if (off < 4) return e1k.ioaddr;
    if (off < 8) return e1k_reg_read(e1k.ioaddr);
    return 0xFFFFFFFFu;
}
static void e1k_io_out(void *ctx, uint16_t port, int sz, uint32_t v)
{
    (void)ctx; (void)sz;
    uint32_t off = (uint32_t)(port - pci_bar_addr(e1k.fn, 2));
    if (off < 4) e1k.ioaddr = v & (E1K_MMIO_SIZE - 4);
    else if (off < 8) e1k_reg_write(e1k.ioaddr, v);
}

/* ---- PCI */
static void e1k_cfg_written(PciFn *f)
{
    uint64_t m = pci_bar_addr(f, 0), io = pci_bar_addr(f, 2);
    if (m) bus_move_mmio(e1k.mmio_h, m, m + E1K_MMIO_SIZE - 1); else bus_move_mmio(e1k.mmio_h, 1, 0);
    if (io) bus_move_port(e1k.io_h, (uint16_t)io, (uint16_t)(io + 31)); else bus_move_port(e1k.io_h, 1, 0);
    e1k_irq_update();   /* MSI or INTx may have been switched */
}
static void e1k_pci_add(void)
{
    PciFn *f = pci_fn_new(E1K_SLOT, 0, 0x8086, 0x10D3, 0x02000000u, 0x00);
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

static void e1k_register(void)
{
    if (!g_net || g_net_virtio) return;
    e1k.mmio_h = bus_add_mmio(1, 0, e1k_mmio_rd, e1k_mmio_wr, NULL);
    e1k.io_h = bus_add_port(1, 0, e1k_io_in, e1k_io_out, NULL);
    pci_add_device(e1k_pci_add);
}
