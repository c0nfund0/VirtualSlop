// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_e1000e.c - the e1000e's TCP segmentation (src/dev/dev_e1000e.c)
 * driven like a guest driver, with no hypervisor: a context descriptor and
 * a TSO packet on the transmit ring, the frames the card hands to the
 * backend caught here (the NAT's "take it whole" path off, so the card cuts
 * the packet itself). Checks the segments of a good packet, and that a
 * context whose header length cannot hold a TCP header (review D12: hdrlen
 * below tucss + 20) is not cut up but sent as it came.
 * Also the per-write budget (SEC-006): a long ring is walked in parts,
 * the rest from e1k_poll(), every frame once and in order.
 * And the cable (src/net/net_link.c, 0.7.0): STATUS.LU, the PHY's link
 * bits and LSC follow it, no frame either way while it is out, link=.
 * tests/test_e1000e.sh runs it under ASan and UBSan.
 */
#include <stdint.h>
#include "control_stub.h"
static void te_catch(const uint8_t *p, uint32_t n);
static int te_whole;
#define net_backend_tx(p, n) te_catch((p), (n))
#define net_backend_whole_tso() te_whole
#include "dev/dev_e1000e.c"   /* built here, with the backend above */

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint8_t caught[64][2048];
static uint32_t caught_n[64];
static int ncaught;
static uint32_t ids[8192];   /* bytes 54..57 of each frame: the order check */
static void te_catch(const uint8_t *p, uint32_t n)
{
    if (ncaught < 8192 && n >= 58) memcpy(&ids[ncaught], p + 54, 4);
    if (ncaught < 64) { uint32_t k = n < sizeof caught[0] ? n : sizeof caught[0]; memcpy(caught[ncaught], p, k); caught_n[ncaught] = n; }
    ncaught++;
}

static uint32_t NDESC = 64;
#define TXR   0x100000u
#define PKT   0x200000u
static uint64_t bar0;
static uint32_t tx_tail;
static void wr(uint32_t off, uint32_t v) { mmio_write(bar0 + off, 4, v); }
static uint8_t *txd(uint32_t i) { return gpa_ptr(TXR + (uint64_t)(i % NDESC) * 16, 16); }
static void put_ctx(uint32_t paylen, uint8_t tucmd, uint8_t tucss, uint8_t hdrlen, uint16_t mss)
{
    uint8_t *d = txd(tx_tail++);
    d[0] = 14; d[1] = 14 + 10; d[2] = 14 + 19; d[3] = 0;         /* IP: start, checksum, end */
    d[4] = tucss; d[5] = (uint8_t)(tucss + ((tucmd & 1) ? 16 : 6));   /* TCP or UDP checksum */ d[6] = d[7] = 0; /* L4: start, checksum, to the end */
    uint32_t lo = (paylen & 0xFFFFF) | (uint32_t)(tucmd | 0x28) << 24, hi = (uint32_t)hdrlen << 8 | (uint32_t)mss << 16;
    memcpy(d + 8, &lo, 4); memcpy(d + 12, &hi, 4);
}
static void put_data(uint64_t addr, uint32_t len, uint8_t cmd, uint8_t popts)
{
    uint8_t *d = txd(tx_tail++);
    memcpy(d, &addr, 8);
    uint32_t lo = len | 1u << 20 | (uint32_t)(cmd | 0x28) << 24, hi = (uint32_t)popts << 8;
    memcpy(d + 8, &lo, 4); memcpy(d + 12, &hi, 4);
}
static void pbe16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

/* An IPv4 TCP packet with `pay` bytes of data at PKT; returns its length. */
static uint32_t mk_tcp4(uint32_t pay)
{
    uint32_t n = 54 + pay;
    uint8_t *p = gpa_ptr(PKT, n);
    memset(p, 0, 54);
    pbe16(p + 12, 0x0800);
    uint8_t *ip = p + 14, *t = ip + 20;
    ip[0] = 0x45; ip[8] = 64; ip[9] = 6;
    ip[12] = 10; ip[13] = 0; ip[14] = 2; ip[15] = 15; ip[16] = 1; ip[17] = 2; ip[18] = 3; ip[19] = 4;
    pbe16(t, 40000); pbe16(t + 2, 80); t[12] = 5 << 4; t[13] = 0x18;
    for (uint32_t i = 0; i < pay; i++) p[54 + i] = (uint8_t)(i * 7);
    return n;
}
/* One TSO packet through the ring: context, then the whole packet in one data descriptor. */
static void send_tso(uint32_t n, uint8_t tucmd, uint8_t tucss, uint8_t hdrlen, uint16_t mss)
{
    ncaught = 0;
    put_ctx(n - hdrlen, (uint8_t)(tucmd | 0x04), tucss, hdrlen, mss);
    put_data(PKT, n, 0x04 | 0x01 | 0x02 | 0x08, 3);   /* TSE, EOP, IFCS, RS; IXSM + TXSM */
    wr(E1K_TDT, tx_tail % NDESC);
}

int main(void)
{
    ram_size = 16u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 0;
    g_net = 1; g_net_virtio = 0;
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    PciFn *f = e1k.fn;
    CHECK(f != NULL, "the e1000e is on the bus");
    if (!f) return 1;
    f->cfg[0x04] |= 7;
    f->cfg_written(f);
    bar0 = pci_bar_addr(f, 0);
    wr(E1K_TDBAL, TXR); wr(E1K_TDBAH, 0); wr(E1K_TDLEN, NDESC * 16); wr(E1K_TDH, 0); wr(E1K_TDT, 0);
    wr(E1K_TCTL, 0x0103F0FAu);

    /* a good packet: 4000 bytes at MSS 1000 -> 4 segments of 1054 */
    uint32_t n = mk_tcp4(4000);
    send_tso(n, 0x01 | 0x02, 34, 54, 1000);
    CHECK(ncaught == 4, "TSO: 4 segments (%d)", ncaught);
    for (int i = 0; i < ncaught && i < 4; i++)
        CHECK(caught_n[i] == 1054, "segment %d: 1054 bytes (%u)", i, caught_n[i]);

    /* review D12: a TCP context whose header length leaves less than 20
     * bytes for TCP (tucss 34, hdrlen 52 and 53; the checksum field at 50
     * still inside): the urgent pointer, or more, would come from past the
     * header. Not cut up: sent as it came. */
    static const uint8_t bad[] = { 52, 53 };
    for (int k = 0; k < 2; k++) {
        send_tso(n, 0x01 | 0x02, 34, bad[k], 1000);
        CHECK(ncaught == 1 && caught_n[0] == n, "TCP, hdrlen %u (tucss 34): not cut, one frame of %u (%d frames, first %u)",
              bad[k], n, ncaught, ncaught ? caught_n[0] : 0);
    }
    /* the boundary: hdrlen = tucss + 20 is cut */
    send_tso(n, 0x01 | 0x02, 34, 54, 1000);
    CHECK(ncaught == 4, "TCP, hdrlen 54 (tucss + 20): 4 segments (%d)", ncaught);
    /* UDP keeps the 8-byte floor: hdrlen 42 with tucss 34 is cut */
    send_tso(n, 0x02, 34, 42, 1000);
    CHECK(ncaught == 5, "UDP, hdrlen 42 (tucss + 8): cut, 5 frames (%d)", ncaught);

    /* SEC-006: one TDT write with 3000 one-descriptor packets on a 4096
     * ring walks at most E1K_TX_DESC_MAX of them; e1k_poll() the rest, in
     * order. Packet 1023 spans descriptors 1023 and 1024, across the
     * first pause (the gathered part waits in txq[0]). */
    NDESC = 4096;
    wr(E1K_TDLEN, NDESC * 16); wr(E1K_TDH, 0); wr(E1K_TDT, 0);
    tx_tail = 0;
    te_whole = 0;
    {
        enum { NP = 3000 };
        for (uint32_t i = 0; i < NP; i++) {
            uint64_t a = PKT + 0x10000 + (uint64_t)i * 128;
            uint8_t *p = gpa_ptr(a, 128);
            memset(p, 0, 128);
            memcpy(p + 54, &i, 4);
            if (i == 1023) {   /* two descriptors: the first is descriptor 1023, the second 1024 */
                put_data(a, 60, 0x02, 0); put_data(a + 60, 40, 0x02 | 0x01, 0);
            } else { put_data(a, 100, 0x02 | 0x01 | 0x08, 0); }
        }
        ncaught = 0;
        uint64_t pauses0 = e1k.tx_pauses;
        wr(E1K_TDT, tx_tail % NDESC);
        CHECK(E1KR(E1K_TDH) == E1K_TX_DESC_MAX, "first write: %u descriptors walked (TDH %u)", E1K_TX_DESC_MAX, E1KR(E1K_TDH));
        CHECK(ncaught == (int)E1K_TX_DESC_MAX - 1, "first write: %u frames (%d)", E1K_TX_DESC_MAX - 1, ncaught);
        CHECK(e1k.tx_more == 1 && e1k.tx_pauses == pauses0 + 1, "the rest left for e1k_poll() (more %u)", e1k.tx_more);
        CHECK(e1k.txq[0].txp_n == 60, "the straddling packet's first part waits (%u bytes)", e1k.txq[0].txp_n);
        int polls = 0;
        while (e1k.tx_more && polls < 10) { e1k_poll(); polls++; }
        CHECK(polls == 2, "two more passes (%d)", polls);
        CHECK(E1KR(E1K_TDH) == E1KR(E1K_TDT), "ring empty (TDH %u TDT %u)", E1KR(E1K_TDH), E1KR(E1K_TDT));
        CHECK(ncaught == NP, "every packet sent once (%d of %d)", ncaught, NP);
        int order = 1;
        for (int i = 0; i < ncaught && i < NP; i++) if (ids[i] != (uint32_t)i) { order = 0; break; }
        CHECK(order, "in order");
        CHECK(caught_n[0] == 100, "frame size");
        e1k_poll();
        CHECK(ncaught == NP && !e1k.tx_more, "a poll with nothing left does nothing");
    }
    /* the byte budget: 64 KB packets taken whole by the backend count what
     * was gathered and what was sent, so 32 of them per write at 4 MB */
    te_whole = 1;
    {
        uint32_t big = mk_tcp4(65536 - 54 - 14);
        ncaught = 0;
        for (int i = 0; i < 100; i++) {
            put_ctx(big - 54, 0x01 | 0x02 | 0x04, 34, 54, 1448);
            put_data(PKT, big, 0x04 | 0x01 | 0x02, 3);
        }
        wr(E1K_TDT, tx_tail % NDESC);
        uint32_t per = (uint32_t)((E1K_TX_WORK_MAX + 2 * big - 1) / (2 * big));
        CHECK(ncaught == (int)per, "byte budget: %u whole packets in the first write (%d)", per, ncaught);
        CHECK(e1k.tx_more == 1, "the rest left");
        /* a reset forgets it */
        wr(E1K_CTRL, 0x04000000u);
        CHECK(e1k.tx_more == 0, "device reset clears the rest");
    }

    /* the cable (net_link.h, 0.7.0): STATUS.LU, the PHY's link bits and
     * LSC follow it; while it is out no frame goes either way */
    {
        char msg[300];
        NDESC = 64; tx_tail = 0; te_whole = 0;
        wr(E1K_TDBAL, TXR); wr(E1K_TDBAH, 0); wr(E1K_TDLEN, NDESC * 16); wr(E1K_TDH, 0); wr(E1K_TDT, 0);
        wr(E1K_TCTL, 0x0103F0FAu);
        const uint64_t RXR = 0x300000u, RXB = 0x310000u;
        for (uint32_t i = 0; i < 8; i++) { uint64_t a = RXB + i * 2048ull; uint8_t *d = gpa_ptr(RXR + i * 16ull, 16); memset(d, 0, 16); memcpy(d, &a, 8); }
        wr(E1K_RDBAL, (uint32_t)RXR); wr(E1K_RDBAH, 0); wr(E1K_RDLEN, 8 * 16); wr(E1K_RDH, 0); wr(E1K_RDT, 7);
        wr(E1K_RCTL, 0x00008002u);   /* EN, broadcast accept, 2048-byte buffers */
        wr(E1K_IMS, E1K_ICR_LSC);
        (void)mmio_read(bar0 + E1K_ICR, 4);   /* causes read away */
        uint8_t fr[60];
        memset(fr, 0xFF, 6); memset(fr + 6, 0x52, 6); fr[12] = 0x08; fr[13] = 0x06; memset(fr + 14, 0, 46);
        uint64_t rx0 = e1k.rx_frames;
        CHECK(e1k_receive(fr, 60) == 1 && e1k.rx_frames == rx0 + 1, "cable in: a frame arrives");
        CHECK(mmio_read(bar0 + E1K_STATUS, 4) & 2, "cable in: STATUS.LU set");
        wr(E1K_MDIC, 0x08000000u | 1u << 21 | 1u << 16);   /* read PHY register 1 */
        CHECK((mmio_read(bar0 + E1K_MDIC, 4) & 0x24) == 0x24, "cable in: PHY link up, autonegotiation complete");
        (void)mmio_read(bar0 + E1K_ICR, 4);
        CHECK(!nlink_set(1, 0, msg, sizeof msg), "card 1 does not exist: %s", msg);
        CHECK(nlink_set(0, 0, msg, sizeof msg) && !nlink_up(0), "pulled out: %s", msg);
        CHECK(strstr(msg, "e1000e, NAT") != NULL, "the card described: %s", msg);
        CHECK(mmio_read(bar0 + E1K_ICR, 4) & E1K_ICR_LSC, "ICR says LSC");
        CHECK(!(mmio_read(bar0 + E1K_STATUS, 4) & 2), "cable out: STATUS.LU clear");
        wr(E1K_MDIC, 0x08000000u | 1u << 21 | 1u << 16);
        CHECK(!(mmio_read(bar0 + E1K_MDIC, 4) & 0x24), "cable out: PHY basic status link down");
        wr(E1K_MDIC, 0x08000000u | 1u << 21 | 17u << 16);
        CHECK(!(mmio_read(bar0 + E1K_MDIC, 4) & 0x0C00), "cable out: PHY specific status not resolved, no link");
        rx0 = e1k.rx_frames;
        uint64_t d0 = nlink_dropped[1];
        CHECK(e1k_receive(fr, 60) == 1 && e1k.rx_frames == rx0 && nlink_dropped[1] == d0 + 1, "cable out: nothing arrives (dropped, counted)");
        ncaught = 0;
        uint32_t n = mk_tcp4(100);
        put_data(PKT, n, 0x01 | 0x02 | 0x08, 0);
        wr(E1K_TDT, tx_tail % NDESC);
        CHECK(ncaught == 0 && E1KR(E1K_TDH) == E1KR(E1K_TDT), "cable out: the descriptor completes, nothing reaches the backend (%d)", ncaught);
        CHECK(nlink_set(0, 0, msg, sizeof msg) && strstr(msg, "already"), "out again: says so (%s)", msg);
        CHECK(!(mmio_read(bar0 + E1K_ICR, 4) & E1K_ICR_LSC), "no LSC when nothing changed");
        CHECK(nlink_set(0, 1, msg, sizeof msg) && nlink_up(0), "plugged in: %s", msg);
        CHECK(mmio_read(bar0 + E1K_ICR, 4) & E1K_ICR_LSC, "LSC again");
        CHECK(mmio_read(bar0 + E1K_STATUS, 4) & 2, "STATUS.LU set again");
        put_data(PKT, n, 0x01 | 0x02 | 0x08, 0);
        wr(E1K_TDT, tx_tail % NDESC);
        CHECK(ncaught == 1 && caught_n[0] == n, "cable in: the frame goes (%d)", ncaught);
        /* -net user,link=off: the card starts with it out */
        CHECK(net_option("user,model=e1000e,link=off") && !nlink_up(0), "link=off: starts out");
        CHECK(net_option("user,model=e1000e,link=on") && nlink_up(0), "link=on: in");
        NetCard nc;
        char err[300];
        CHECK(!net_parse_card("user,link=maybe", 0, &nc, err, sizeof err) && strstr(err, "link=on or link=off") &&
              !net_parse_card("user,link=", 0, &nc, err, sizeof err) && !net_parse_card("user,link=offf", 0, &nc, err, sizeof err),
              "link= takes on or off only (%s)", err);
        CHECK(net_parse_card("internal=lab,link=off", 1, &nc, err, sizeof err) && !nlink_up(1) &&
              net_parse_card("bridge,ifname=tap0,link=on", 1, &nc, err, sizeof err) && nlink_up(1), "link= on internal and bridged cards (%s)", err);
        g_net_virtio = 0;
    }

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
