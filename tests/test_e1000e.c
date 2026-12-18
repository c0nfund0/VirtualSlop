// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * test_e1000e.c - the e1000e's TCP segmentation (src/dev/dev_e1000e.c)
 * driven like a guest driver, with no hypervisor: a context descriptor and
 * a TSO packet on the transmit ring, the frames the card hands to the
 * backend caught here (the NAT's "take it whole" path off, so the card cuts
 * the packet itself). Checks the segments of a good packet, and that a
 * context whose header length cannot hold a TCP header (review D12: hdrlen
 * below tucss + 20) is not cut up but sent as it came.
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
static void te_catch(const uint8_t *p, uint32_t n)
{
    if (ncaught < 64) { uint32_t k = n < sizeof caught[0] ? n : sizeof caught[0]; memcpy(caught[ncaught], p, k); caught_n[ncaught] = n; }
    ncaught++;
}

#define NDESC 64u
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

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
