// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_virtio_net.c - virtio-net (src/dev/dev_virtio_net.c, -net user,model=virtio)
 * driven like a guest driver, with no hypervisor: PCI identity in the
 * e1000e's place, features and configuration, queue set-up with EVENT_IDX
 * and MSI-X; transmit with checksum offload, a whole IPv4 TSO packet, an
 * IPv6 one cut into segments (every segment's checksums, sequence numbers,
 * flags and payload checked); receive through the real NAT (an ARP reply),
 * a 64 KB GSO frame over many mergeable buffers, refusal without buffers,
 * kick and interrupt suppression. Then hostile packets: checksum offsets
 * past the end, tiny and zero gso_size, unknown GSO types, oversize
 * packets, buffers too small to hold a frame, read-only receive buffers, a
 * looping chain. The network cable (src/net/net_link.c): LINK_UP, the
 * configuration interrupt, nothing either way while it is out, LNK0.
 * tests/test_virtio_net.sh runs it under ASan and UBSan.
 */
#include <stdint.h>
static void tv_catch(const uint8_t *p, uint32_t n);
#define VNET_TO_BACKEND(p, n) tv_catch((p), (n))
#include "control_stub.h"
#include "dev/dev_virtio_net.c"   /* built here, with VNET_TO_BACKEND above */

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* frames the device handed to the backend; ARP goes on to the NAT too */
static uint8_t caught[64][70000];
static uint32_t caught_n[64];
static int ncaught, pass_on;
static uint64_t caught_bytes;   /* every byte handed to the backend */
/* reenter: the NAT answers the guest from inside the transmit (as it can on
 * WHP: a segment from the guest, an ACK or data back at once) with this
 * frame, which needs several receive buffers */
static uint8_t reenter_f[70000];
static uint32_t reenter_n;
static int reenter_r = -2;
static void tv_catch(const uint8_t *p, uint32_t n)
{
    if (reenter_n) {
        uint32_t k = reenter_n;
        reenter_n = 0;
        vnet_rx_gso = 1460;
        reenter_r = vnet_receive(reenter_f, k);
        vnet_rx_gso = 0;
    }
    if (ncaught < 64 && n <= sizeof caught[0]) { memcpy(caught[ncaught], p, n); caught_n[ncaught] = n; }
    ncaught++;
    caught_bytes += n;
    if (pass_on) net_backend_tx(p, n);
}

static uint32_t cfg_rd(int slot, int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void cfg_wr(int slot, int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}

#define QN 256u
static uint64_t BAR;
static const uint64_t qdesc[2] = { 0x100000, 0x110000 }, qavail[2] = { 0x108000, 0x118000 }, qused[2] = { 0x10C000, 0x11C000 };
static uint16_t aidx[2], useen[2];
static uint64_t mr(uint32_t off, int sz) { return mmio_read(BAR + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(BAR + off, sz, v); }
static uint8_t status(void) { return (uint8_t)mr(0x14, 1); }
static void g_put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g_get(uint64_t a, void *p, size_t n) { if (!gpa_read(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g16(uint64_t a, uint16_t v) { g_put(a, &v, 2); }
static uint16_t r16(uint64_t a) { uint16_t v; g_get(a, &v, 2); return v; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void pbe16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void pbe32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
/* ones' complement sum, big-endian words, unfolded start s */
static uint16_t sum16(uint32_t s, const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i + 1 < n; i += 2) s += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (n & 1) s += (uint32_t)p[n - 1] << 8;
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)s;
}

static int msix_on(void)
{
    int at = (int)cfg_rd(4, 0x34, 1), n = 0;
    while (at && n++ < 48) {
        if (cfg_rd(4, at, 1) == 0x11) {
            cfg_wr(4, at + 2, 2, cfg_rd(4, at + 2, 2) | 0x8000);
            return 1;
        }
        at = (int)cfg_rd(4, at + 1, 1);
    }
    return 0;
}
#define FEAT_ALL (VNET_F_CSUM | VNET_F_GUEST_CSUM | VNET_F_MAC | VNET_F_GUEST_TSO4 | VNET_F_HOST_TSO4 | VNET_F_HOST_TSO6 | \
                  VNET_F_MRG_RXBUF | VNET_F_STATUS | VIRTIO_F_RING_EVENT_IDX | VIRTIO_F_VERSION_1)
static int drv_setup(uint64_t feat)
{
    mw(0x14, 1, 0);
    mw(0x14, 1, 1); mw(0x14, 1, 3);
    mw(0x08, 4, 0); mw(0x0C, 4, (uint32_t)feat);
    mw(0x08, 4, 1); mw(0x0C, 4, (uint32_t)(feat >> 32));
    mw(0x14, 1, 0x0B);
    if (!(status() & 8)) return 0;
    for (int q = 0; q < 2; q++) {
        mw(0x16, 2, (uint64_t)q);
        mw(0x18, 2, QN);
        mw(0x1A, 2, (uint64_t)q);   /* MSI-X vector q */
        mw(0x20, 8, qdesc[q]); mw(0x28, 8, qavail[q]); mw(0x30, 8, qused[q]);
        uint8_t z[0x4000]; memset(z, 0, sizeof z);
        g_put(qavail[q], z, 4 + 2 * QN + 2); g_put(qused[q], z, 4 + 8 * QN + 2);
        mw(0x1C, 2, 1);
        aidx[q] = useen[q] = 0;
    }
    mw(0x14, 1, 0x0F);
    return status() == 0x0F;
}
static void desc(int q, uint16_t i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next)
{
    uint8_t e[16];
    memcpy(e, &addr, 8); memcpy(e + 8, &len, 4); memcpy(e + 12, &flags, 2); memcpy(e + 14, &next, 2);
    g_put(qdesc[q] + 16u * i, e, 16);
}
static void avail_add(int q, uint16_t head)
{
    g16(qavail[q] + 4 + 2u * (aidx[q] % QN), head);
    aidx[q]++;
    g16(qavail[q] + 2, aidx[q]);
}
static void qkick(int q) { mw(0x1800 + 4u * (uint32_t)q, 2, (uint64_t)q); }
static uint16_t used_idx(int q) { return r16(qused[q] + 2); }
static void used_el(int q, uint16_t i, uint32_t *id, uint32_t *len)
{
    uint8_t e[8];
    g_get(qused[q] + 4 + 8u * (i % QN), e, 8);
    memcpy(id, e, 4); memcpy(len, e + 4, 4);
}

/* ---- transmit: one packet (12-byte header + frame) per descriptor */
#define TXB 0x400000u
static uint16_t tx_slot;
static void tx(const uint8_t *hdr, const uint8_t *frame, uint32_t n)
{
    uint64_t a = TXB + (uint64_t)(tx_slot % 16) * 0x11000;
    g_put(a, hdr, 12); g_put(a + 12, frame, n);
    desc(1, (uint16_t)(tx_slot % QN), a, 12 + n, 0, 0);
    avail_add(1, (uint16_t)(tx_slot % QN));
    tx_slot++;
    qkick(1);
}
static void vhdr(uint8_t *h, uint8_t flags, uint8_t gso, uint16_t hdr_len, uint16_t gso_size, uint16_t cs, uint16_t co)
{
    memset(h, 0, 12);
    h[0] = flags; h[1] = gso;
    memcpy(h + 2, &hdr_len, 2); memcpy(h + 4, &gso_size, 2); memcpy(h + 6, &cs, 2); memcpy(h + 8, &co, 2);
}
static const uint8_t GW[6] = { 0x52, 0x55, 0x0A, 0x00, 0x02, 0x02 }, ME[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static uint8_t pkt[70000];
/* Ethernet + IPv4 + TCP (20-byte header) + n bytes of pattern; the TCP
 * checksum field holds the pseudo-header sum (as a driver leaves it). */
static uint32_t mk_tcp4(uint32_t n, uint32_t seq, uint8_t flags)
{
    uint8_t *f = pkt, *ip = f + 14, *t = ip + 20;
    memcpy(f, GW, 6); memcpy(f + 6, ME, 6); pbe16(f + 12, 0x0800);
    memset(ip, 0, 20); ip[0] = 0x45; pbe16(ip + 2, 40 + n); pbe16(ip + 4, 0x1234); ip[8] = 64; ip[9] = 6;
    pbe32(ip + 12, 0x0A00020F); pbe32(ip + 16, 0x0A000202);
    memset(t, 0, 20); pbe16(t, 40000); pbe16(t + 2, 80); pbe32(t + 4, seq); pbe32(t + 8, 7); t[12] = 0x50; t[13] = flags;
    pbe16(t + 14, 1000);
    for (uint32_t i = 0; i < n; i++) t[20 + i] = (uint8_t)(i * 7 + (i >> 9));
    pbe16(t + 16, sum16(0x0A00 + 0x020F + 0x0A00 + 0x0202 + 6 + 20 + n, NULL, 0));
    return 54 + n;
}
static uint32_t mk_tcp6(uint32_t n, uint32_t seq, uint8_t flags)
{
    uint8_t *f = pkt, *ip = f + 14, *t = ip + 40;
    memcpy(f, GW, 6); memcpy(f + 6, ME, 6); pbe16(f + 12, 0x86DD);
    memset(ip, 0, 40); ip[0] = 0x60; pbe16(ip + 4, 20 + n); ip[6] = 6; ip[7] = 64;
    for (int i = 0; i < 16; i++) { ip[8 + i] = (uint8_t)(0xFD + i); ip[24 + i] = (uint8_t)(0x20 + i); }
    memset(t, 0, 20); pbe16(t, 40000); pbe16(t + 2, 80); pbe32(t + 4, seq); pbe32(t + 8, 7); t[12] = 0x50; t[13] = flags;
    for (uint32_t i = 0; i < n; i++) t[20 + i] = (uint8_t)(i * 5 + (i >> 8));
    return 74 + n;
}

static void test_pci(void)
{
    CHECK(cfg_rd(4, 0, 2) == 0x1AF4 && cfg_rd(4, 2, 2) == 0x1041, "1AF4:1041 at 00:04.0 (got %04X:%04X)", cfg_rd(4, 0, 2), cfg_rd(4, 2, 2));
    CHECK((cfg_rd(4, 8, 4) >> 8) == 0x020000, "class: Ethernet");
    CHECK(cfg_rd(4, 8, 1) == 1, "revision 1 (modern)");
    CHECK(!e1k.fn, "no e1000e beside it");
    cfg_wr(4, 4, 2, 6);   /* memory + bus master */
    BAR = (uint64_t)(cfg_rd(4, 0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(4, 0x14, 4) << 32;
    CHECK(BAR != 0, "BAR0 placed");
    mw(0x00, 4, 0); uint32_t f0 = (uint32_t)mr(0x04, 4);
    mw(0x00, 4, 1); uint32_t f1 = (uint32_t)mr(0x04, 4);
    uint64_t f = (uint64_t)f1 << 32 | f0;
    CHECK(f == FEAT_ALL, "features offered: %llx", (unsigned long long)f);
    uint8_t mac[6]; for (int i = 0; i < 6; i++) mac[i] = (uint8_t)mr(0x1000 + (uint32_t)i, 1);
    CHECK(!memcmp(mac, ME, 6), "MAC in the configuration");
    CHECK(mr(0x1006, 2) == 1, "link up");
    CHECK(msix_on(), "MSI-X capability");
    for (int v = 0; v < 3; v++) {
        mw(0x2000 + 16u * (uint32_t)v, 4, 0xFEE00000u); mw(0x2004 + 16u * (uint32_t)v, 4, 0);
        mw(0x2008 + 16u * (uint32_t)v, 4, 0x50u + (uint32_t)v); mw(0x200C + 16u * (uint32_t)v, 4, 0);
    }
}

static void test_tx(void)
{
    CHECK(drv_setup(FEAT_ALL), "set up with every feature");
    uint8_t h[12];
    /* a UDP frame with its checksum left to the device */
    uint8_t *f = pkt;
    memcpy(f, GW, 6); memcpy(f + 6, ME, 6); pbe16(f + 12, 0x0800);
    uint8_t *ip = f + 14, *u = ip + 20;
    memset(ip, 0, 20); ip[0] = 0x45; pbe16(ip + 2, 28 + 101); ip[8] = 64; ip[9] = 17;
    pbe32(ip + 12, 0x0A00020F); pbe32(ip + 16, 0x01020304);
    pbe16(ip + 10, (uint16_t)~sum16(0, ip, 20));
    pbe16(u, 5000); pbe16(u + 2, 6000); pbe16(u + 4, 8 + 101);
    for (int i = 0; i < 101; i++) u[8 + i] = (uint8_t)(i * 3);
    pbe16(u + 6, sum16(0x0A00 + 0x020F + 0x0102 + 0x0304 + 17 + 109, NULL, 0));
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, VNET_GSO_NONE, 0, 0, 34, 6);
    ncaught = 0;
    tx(h, f, 42 + 101);
    CHECK(ncaught == 1 && caught_n[0] == 143, "one UDP frame out (%d)", ncaught);
    CHECK(sum16(0x0A00 + 0x020F + 0x0102 + 0x0304 + 17 + 109, caught[0] + 34, 109) == 0xFFFF, "UDP checksum filled in");
    CHECK(used_idx(1) == 1, "the packet handed back");
    CHECK(r16(qused[1] + 4 + 8 * QN) == aidx[1], "kicks on again from the next packet (avail_event)");

    /* IPv4 TSO: to the NAT whole, total length set */
    uint32_t n = mk_tcp4(30000, 1000, 0x18);
    pbe16(pkt + 16, 0);   /* Linux leaves the IP length to the card for GSO, sometimes */
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, VNET_GSO_TCPV4, 54, 1460, 34, 16);
    ncaught = 0;
    tx(h, pkt, n);
    CHECK(ncaught == 1 && caught_n[0] == n, "IPv4 TSO: one frame, whole (%d frames)", ncaught);
    CHECK(be16(caught[0] + 16) == n - 14, "IPv4 TSO: total length set");

    /* IPv6 TSO: cut into segments here */
    n = mk_tcp6(10000, 0xFFFFF000u, 0x19);   /* FIN + PSH + ACK, sequence wrapping */
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, VNET_GSO_TCPV6, 74, 1400, 54, 16);
    ncaught = 0;
    tx(h, pkt, n);
    CHECK(ncaught == 8, "IPv6 TSO: 8 segments of 1400 (%d)", ncaught);
    uint32_t off = 0;
    for (int i = 0; i < ncaught && i < 8; i++) {
        uint8_t *s = caught[i], *ip6 = s + 14, *t = ip6 + 40;
        uint32_t pl = caught_n[i] - 74;
        CHECK(pl == (i < 7 ? 1400u : 200u), "segment %d: %u bytes", i, pl);
        CHECK(be16(ip6 + 4) == 20 + pl, "segment %d: payload length", i);
        CHECK(be32(t + 4) == 0xFFFFF000u + off, "segment %d: sequence", i);
        CHECK((t[13] & 0x09) == (i == 7 ? 0x09 : 0), "segment %d: FIN/PSH only on the last", i);
        uint32_t ps = sum16(0, ip6 + 8, 32) + 6 + 20 + pl;
        CHECK(sum16(ps, t, 20 + pl) == 0xFFFF, "segment %d: TCP checksum", i);
        CHECK(!memcmp(t + 20, pkt + 74 + off, pl), "segment %d: payload", i);
        off += pl;
    }
}

/* ---- receive */
#define RXB 0x800000u
static void rx_post(uint16_t n, uint32_t size, uint16_t flags)
{
    for (uint16_t i = 0; i < n; i++) {
        uint16_t id = (uint16_t)(aidx[0] % QN);
        desc(0, id, RXB + (uint64_t)id * 4096, size, flags, 0);
        avail_add(0, id);
    }
}
static void test_rx(void)
{
    CHECK(drv_setup(FEAT_ALL), "set up");
    g16(qavail[0] + 4 + 2 * QN, 0);   /* used_event: interrupt from the first buffer */
    rx_post(64, 2048, VIRTQ_DESC_F_WRITE);
    /* an ARP request for the gateway: the NAT answers through the device */
    uint8_t *f = pkt, *a = f + 14;
    memset(f, 0xFF, 6); memcpy(f + 6, ME, 6); pbe16(f + 12, 0x0806);
    pbe16(a, 1); pbe16(a + 2, 0x0800); a[4] = 6; a[5] = 4; pbe16(a + 6, 1);
    memcpy(a + 8, ME, 6); pbe32(a + 14, 0x0A00020F); memset(a + 18, 0, 6); pbe32(a + 24, 0x0A000202);
    uint8_t h[12]; vhdr(h, 0, 0, 0, 0, 0, 0);
    pass_on = 1; ncaught = 0;
    unsigned long msi0 = stub_msi_n;
    tx(h, f, 42);
    pass_on = 0;
    CHECK(used_idx(0) == 1, "ARP reply received");
    uint32_t id, len;
    used_el(0, 0, &id, &len);
    uint8_t b[2048]; g_get(RXB + id * 4096ull, b, sizeof b);
    CHECK(len == 12 + 42 && b[10] == 1 && b[11] == 0, "one buffer, num_buffers 1 (len %u)", len);
    CHECK(b[0] == VNET_HDR_F_DATA_VALID && b[1] == 0, "DATA_VALID, no GSO");
    CHECK(be16(b + 12 + 12) == 0x0806 && be16(b + 12 + 20) == 2 && !memcmp(b + 12 + 22, GW, 6), "an ARP reply from the gateway's MAC");
    CHECK(stub_msi_n >= msi0 + 2, "receive and transmit interrupts (%lu)", stub_msi_n - msi0);
    useen[0] = 1;

    /* interrupt suppression: used_event left behind -> none */
    g16(qavail[0] + 4 + 2 * QN, (uint16_t)(useen[0] - 5));
    msi0 = stub_msi_n;
    uint8_t small[60]; memset(small, 0, sizeof small); memcpy(small, ME, 6); memcpy(small + 6, GW, 6); pbe16(small + 12, 0x0800);
    CHECK(vnet_receive(small, 60) == 1, "frame taken");
    CHECK(stub_msi_n == msi0, "no interrupt while used_event is behind");
    g16(qavail[0] + 4 + 2 * QN, used_idx(0));
    CHECK(vnet_receive(small, 60) == 1 && stub_msi_n == msi0 + 1, "interrupt once used_event asks");
    useen[0] = used_idx(0);

    /* a 64 KB GSO frame over many 1 KB buffers */
    CHECK(drv_setup(FEAT_ALL), "set up again");
    rx_post(80, 1024, VIRTQ_DESC_F_WRITE);
    uint32_t n = mk_tcp4(65495, 5000, 0x10);
    CHECK(vnet_tso_max() >= n, "the NAT may hand over 64 KB");
    vnet_rx_gso = 1460;
    CHECK(vnet_receive(pkt, n) == 1, "GSO frame taken");
    vnet_rx_gso = 0;
    uint16_t nb = used_idx(0);
    CHECK(nb == (12 + n + 1023) / 1024, "%u buffers used", nb);
    static uint8_t got[70000];
    uint32_t pos = 0;
    for (uint16_t i = 0; i < nb; i++) {
        used_el(0, i, &id, &len);
        CHECK(len <= 1024, "buffer %u: length within the buffer", i);
        if (len <= 1024 && pos + len <= sizeof got) { g_get(RXB + id * 4096ull, got + pos, len); pos += len; }
    }
    CHECK(pos == 12 + n, "all bytes there");
    CHECK(got[10] == (uint8_t)nb && got[11] == (uint8_t)(nb >> 8), "num_buffers");
    CHECK(got[0] == VNET_HDR_F_NEEDS_CSUM && got[1] == VNET_GSO_TCPV4, "NEEDS_CSUM + GSO_TCPV4");
    uint16_t hl, gs, cs, co; memcpy(&hl, got + 2, 2); memcpy(&gs, got + 4, 2); memcpy(&cs, got + 6, 2); memcpy(&co, got + 8, 2);
    CHECK(hl == 54 && gs == 1460 && cs == 34 && co == 16, "hdr_len %u gso_size %u csum %u+%u", hl, gs, cs, co);
    CHECK(be16(got + 12 + 50) == sum16(0x0A00 + 0x020F + 0x0A00 + 0x0202 + 6 + (n - 34), NULL, 0), "checksum field: the pseudo-header sum");
    CHECK(!memcmp(got + 12 + 54, pkt + 54, n - 54), "payload intact");
    CHECK(!memcmp(got + 12, pkt, 50), "headers intact");

    /* no buffers left: refused, nothing taken; then buffers come and it goes */
    CHECK(drv_setup(FEAT_ALL), "set up again");
    rx_post(2, 1024, VIRTQ_DESC_F_WRITE);
    vnet_rx_gso = 1460;
    CHECK(vnet_receive(pkt, n) == 0, "refused: two buffers are not enough");
    CHECK(used_idx(0) == 0 && vn.v.q[0].last_avail == 0, "and nothing was taken");
    CHECK(!vnet_rx_room(3), "no room for three frames");
    rx_post(70, 1024, VIRTQ_DESC_F_WRITE);
    CHECK(vnet_rx_room(3), "room now");
    CHECK(vnet_receive(pkt, n) == 1 && used_idx(0) == (12 + n + 1023) / 1024, "taken once there are buffers");
    vnet_rx_gso = 0;

    /* kicks on the receive queue stay off */
    vnet_poll();
    uint16_t ev = r16(qused[0] + 4 + 8 * QN);
    CHECK((uint16_t)(aidx[0] - ev - 1) >= (uint16_t)(aidx[0] - (aidx[0] - 1)), "receive kicks off (avail_event %u, avail %u)", ev, aidx[0]);

    /* without MRG_RXBUF: one buffer per frame, and a too-small one drops it */
    CHECK(drv_setup(FEAT_ALL & ~(VNET_F_MRG_RXBUF | VNET_F_GUEST_TSO4)), "set up without MRG_RXBUF");
    CHECK(!vnet_tso_max(), "no GSO frames without MRG_RXBUF");
    rx_post(2, 100, VIRTQ_DESC_F_WRITE);
    uint32_t m = mk_tcp4(500, 1, 0x10);
    CHECK(vnet_receive(pkt, m) == 1, "dropped, not refused");
    used_el(0, 0, &id, &len);
    CHECK(used_idx(0) == 1 && len == 0, "the small buffer back unused");
}

/* GitHub CI (v0.5.0, 2026-12-23): after a snapshot load the second card
 * received nothing. The queues' "signalled" (the used index the last
 * interrupt decision was made at) was not in the snapshot and kept the
 * value of the moment of the load; when the first batch after the load
 * brought the restored used index up to exactly that value, no interrupt
 * was considered, and with EVENT_IDX the driver's used_event was behind
 * from then on: no receive interrupt ever again. */
static void test_snap_signalled(void)
{
    static uint8_t ring_avail[4 + 2 * QN + 2], ring_used[4 + 8 * QN + 2];
    CHECK(drv_setup(FEAT_ALL), "set up");
    g16(qavail[0] + 4 + 2 * QN, 0);   /* used_event: interrupt from the first buffer */
    rx_post(16, 2048, VIRTQ_DESC_F_WRITE);
    uint8_t small[60]; memset(small, 0, sizeof small); memcpy(small, ME, 6); memcpy(small + 6, GW, 6); pbe16(small + 12, 0x0800);
    unsigned long msi0 = stub_msi_n;
    CHECK(vnet_receive(small, 60) == 1 && stub_msi_n == msi0 + 1, "a frame, an interrupt");
    g16(qavail[0] + 4 + 2 * QN, used_idx(0));   /* the driver took it: interrupt for the next one */
    /* the snapshot: the device's section and the rings in guest RAM */
    SnapBuf sb = { 0 };
    snap_save_vnet(&sb);
    g_get(qavail[0], ring_avail, sizeof ring_avail); g_get(qused[0], ring_used, sizeof ring_used);
    /* the machine runs on: one more frame */
    msi0 = stub_msi_n;
    CHECK(vnet_receive(small, 60) == 1 && stub_msi_n == msi0 + 1, "run on: a frame, an interrupt");
    /* load: RAM and the device go back */
    g_put(qavail[0], ring_avail, sizeof ring_avail); g_put(qused[0], ring_used, sizeof ring_used);
    SnapRd rd = { sb.p + 12, sb.n - 12, 0, 0 };
    CHECK(snap_load_vnet(&rd, 1) == 1 && vn.v.q[0].used_idx == 1, "loaded (used index %u)", vn.v.q[0].used_idx);
    snap_net_dropped = 0;
    msi0 = stub_msi_n;
    CHECK(vnet_receive(small, 60) == 1 && used_idx(0) == 2, "after the load: a frame");
    CHECK(stub_msi_n == msi0 + 1, "after the load: its interrupt (%lu)", stub_msi_n - msi0);
    g16(qavail[0] + 4 + 2 * QN, used_idx(0));
    msi0 = stub_msi_n;
    CHECK(vnet_receive(small, 60) == 1 && stub_msi_n == msi0 + 1, "and the next one's");
    free(sb.p);
}

/* Ubuntu 24.04 on WHP (2026-12-18): the receive path reused the transmit
 * chain's slot, so the transmit queue handed back a receive buffer's id;
 * the driver freed the wrong descriptors and its available index ran ahead
 * ("device needs reset"), and the network stopped. */
static void test_reentry(void)
{
    CHECK(drv_setup(FEAT_ALL), "set up");
    rx_post(80, 1024, VIRTQ_DESC_F_WRITE);
    uint32_t n = mk_tcp4(20000, 7000, 0x10);
    memcpy(reenter_f, pkt, n); reenter_n = n;
    uint8_t h[12]; vhdr(h, 0, 0, 0, 0, 0, 0);
    uint8_t f[60]; memset(f, 0, sizeof f); memcpy(f, GW, 6); memcpy(f + 6, ME, 6); pbe16(f + 12, 0x0800);
    uint16_t want = (uint16_t)(tx_slot % QN), u0 = used_idx(1), r0 = used_idx(0);
    ncaught = 0;
    tx(h, f, 60);
    CHECK(reenter_r == 1 && used_idx(0) - r0 > 1, "the answer took several receive buffers (%u)", (unsigned)(used_idx(0) - r0));
    CHECK(used_idx(1) == (uint16_t)(u0 + 1), "the packet handed back");
    uint32_t id = 0, len = 0;
    used_el(1, u0, &id, &len);
    CHECK(id == want, "the transmit queue hands back its own buffer (%u, not %u)", want, id);
    CHECK(!(status() & 0x40), "device not marked broken");
}

static void test_hostile(void)
{
    CHECK(drv_setup(FEAT_ALL), "set up");
    uint8_t h[12];
    uint32_t n = mk_tcp4(100, 1, 0x18);
    ncaught = 0;
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, 0, 0, 0, (uint16_t)n, 16); tx(h, pkt, n);
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, 0, 0, 0, 34, (uint16_t)(n - 35)); tx(h, pkt, n);
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, 0, 0, 0, 0xFFFF, 0xFFFF); tx(h, pkt, n);
    CHECK(ncaught == 0, "checksum offsets past the end: dropped (%d out)", ncaught);
    n = mk_tcp6(5000, 1, 0x10);
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, VNET_GSO_TCPV6, 74, 0, 54, 16); tx(h, pkt, n);
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, VNET_GSO_TCPV6, 74, 4, 54, 16); tx(h, pkt, n);
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, VNET_GSO_TCPV6, 74, 1000, 60, 16); tx(h, pkt, n);   /* TCP not where IPv6 puts it */
    vhdr(h, 0, VNET_GSO_TCPV4, 74, 1000, 0, 0); tx(h, pkt, n);                         /* IPv6 frame, IPv4 GSO */
    vhdr(h, 0, VNET_GSO_UDP, 74, 1000, 0, 0); tx(h, pkt, n);
    vhdr(h, 0, 0x55, 0, 0, 0, 0); tx(h, pkt, n);
    pkt[14 + 6] = 17; vhdr(h, 0, VNET_GSO_TCPV6, 74, 1000, 0, 0); tx(h, pkt, n);   /* next header not TCP */
    CHECK(ncaught == 0, "bad GSO packets: dropped (%d out)", ncaught);
    /* gso_size below the 64-byte floor (review D6): 9 used to be cut into
     * thousands of segments under the device lock; dropped now, as the
     * e1000e does; 64 still works */
    n = mk_tcp6(5000, 1, 0x10);
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, VNET_GSO_TCPV6, 74, 9, 54, 16); tx(h, pkt, n);
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, VNET_GSO_TCPV6, 74, 63, 54, 16); tx(h, pkt, n);
    CHECK(ncaught == 0, "gso_size 9 and 63: dropped (%d out)", ncaught);
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, VNET_GSO_TCPV6, 74, 64, 54, 16); tx(h, pkt, n);
    CHECK(ncaught == 79, "gso_size 64: 79 segments (%d out)", ncaught);
    ncaught = 0;
    /* a short packet with GSO: fewer bytes than its headers */
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, VNET_GSO_TCPV6, 74, 1000, 54, 16); tx(h, pkt, 60);
    vhdr(h, 0, VNET_GSO_TCPV4, 54, 1000, 0, 0); tx(h, pkt, 20);
    vhdr(h, 0, 0, 0, 0, 0, 0); tx(h, pkt, 5);
    CHECK(ncaught == 0, "short packets: dropped (%d out)", ncaught);
    /* oversize: a 128 KB descriptor */
    uint16_t s = (uint16_t)(tx_slot % QN);
    desc(1, s, 0x1000000, 0x20000, 0, 0); avail_add(1, s); tx_slot++; qkick(1);
    CHECK(ncaught == 0 && !(status() & 0x40), "oversize packet: dropped, device still fine");
    /* a header split over two descriptors, frame in a third */
    n = mk_tcp4(10, 1, 0x18);
    vhdr(h, 0, 0, 0, 0, 0, 0);
    g_put(0x600000, h, 5); g_put(0x600100, h + 5, 7); g_put(0x600200, pkt, n);
    s = (uint16_t)(tx_slot % QN);
    desc(1, s, 0x600000, 5, VIRTQ_DESC_F_NEXT, (uint16_t)((s + 1) % QN));
    desc(1, (uint16_t)((s + 1) % QN), 0x600100, 7, VIRTQ_DESC_F_NEXT, (uint16_t)((s + 2) % QN));
    desc(1, (uint16_t)((s + 2) % QN), 0x600200, n, 0, 0);
    avail_add(1, s); tx_slot += 3; qkick(1);
    CHECK(ncaught == 1 && caught_n[0] == n && !memcmp(caught[0], pkt, n), "header and frame over three descriptors");

    /* receive buffers the device may not write: the device needs reset */
    CHECK(drv_setup(FEAT_ALL), "set up");
    rx_post(4, 2048, 0);
    uint8_t small[60]; memset(small, 0, sizeof small);
    CHECK(vnet_receive(small, 60) == 1, "dropped");
    CHECK(used_idx(0) == 1, "read-only buffer back unused");
    /* tiny buffers: more than VNET_RX_MAXBUF needed -> dropped, buffers back */
    CHECK(drv_setup(FEAT_ALL), "set up");
    rx_post(200, 16, VIRTQ_DESC_F_WRITE);
    n = mk_tcp4(3000, 1, 0x10);   /* 192 buffers of 16 bytes */
    CHECK(vnet_receive(pkt, n) == 1, "too many buffers needed: dropped");
    CHECK(used_idx(0) == VNET_RX_MAXBUF + 1, "the buffers it took back unused (%u)", used_idx(0));
    /* a looping transmit chain */
    s = (uint16_t)(tx_slot % QN);
    desc(1, s, 0x600000, 12, VIRTQ_DESC_F_NEXT, s);
    avail_add(1, s); tx_slot++;
    ncaught = 0;
    qkick(1);
    CHECK(status() & 0x40, "looping chain: device needs reset");
    CHECK(vnet_receive(small, 60) == 1 && ncaught == 0, "and does nothing until reset");
    CHECK(drv_setup(FEAT_ALL) && !(status() & 0x40), "reset clears it");
}

/* AUD-08: one kick does at most VNET_TX_WORK_MAX bytes; the rest comes
 * from vnet_poll() (net_poll()), in order, and all of it gets done. A
 * full ring of 60 KB TSO packets used to go out in one kick (~15 MB). */
static void test_budget(void)
{
    CHECK(drv_setup(FEAT_ALL), "set up");
    uint32_t n = mk_tcp4(60000, 1, 0x18);
    uint8_t h[12];
    vhdr(h, VNET_HDR_F_NEEDS_CSUM, VNET_GSO_TCPV4, 54, 1460, 34, 16);
    g_put(TXB, h, 12); g_put(TXB + 12, pkt, n);
    uint16_t u0 = used_idx(1);
    for (uint32_t i = 0; i < QN; i++) {   /* the whole ring, one buffer for all */
        uint16_t s = (uint16_t)(tx_slot % QN);
        desc(1, s, TXB, 12 + n, 0, 0);
        avail_add(1, s);
        tx_slot++;
    }
    ncaught = 0; caught_bytes = 0;
    uint64_t pauses = vn.tx_pauses;
    qkick(1);
    uint16_t done = (uint16_t)(used_idx(1) - u0);
    CHECK(caught_bytes <= VNET_TX_WORK_MAX + n && done < QN, "one kick: at most %u bytes (%llu bytes, %u of %u packets)",
          VNET_TX_WORK_MAX + n, (unsigned long long)caught_bytes, done, QN);
    CHECK(done > 0 && vn.tx_more && vn.tx_pauses == pauses + 1, "the rest left for vnet_poll() (more %d)", vn.tx_more);
    int polls = 0, big = 0;
    while (vn.tx_more && polls < 1000) {
        uint64_t b0 = caught_bytes;
        vnet_poll();
        if (caught_bytes - b0 > VNET_TX_WORK_MAX + n) big++;
        polls++;
    }
    done = (uint16_t)(used_idx(1) - u0);
    CHECK(!vn.tx_more && done == QN && ncaught == (int)QN, "all %u packets out after %d polls (%u back, %d out)", QN, polls, done, ncaught);
    CHECK(polls >= 2 && !big, "%d polls, %d over the budget", polls, big);
    CHECK(caught_bytes == (uint64_t)QN * n, "every byte once (%llu)", (unsigned long long)caught_bytes);
    CHECK(!(status() & 0x40), "device fine");
}

/* The cable (src/net/net_link.c, 0.7.0): VIRTIO_NET_S_LINK_UP, the
 * configuration generation and interrupt; no frame either way while out. */
static void test_link(void)
{
    char msg[300];
    CHECK(drv_setup(FEAT_ALL), "set up");
    mw(0x10, 2, 2);   /* msix_config: vector 2 */
    rx_post(8, 2048, VIRTQ_DESC_F_WRITE);
    g16(qavail[0] + 4 + 2 * QN, useen[0]);
    CHECK(mr(0x1006, 2) == 1, "cable in: LINK_UP");
    uint8_t gen0 = (uint8_t)mr(0x15, 1);
    unsigned long msi0 = stub_msi_n;
    CHECK(nlink_set(0, 0, msg, sizeof msg) && strstr(msg, "virtio-net, NAT"), "pulled out: %s", msg);
    CHECK(mr(0x1006, 2) == 0, "cable out: LINK_UP clear");
    CHECK((uint8_t)mr(0x15, 1) != gen0, "configuration generation moved");
    CHECK(stub_msi_n == msi0 + 1 && stub_msi_data == 0x52, "configuration interrupt on its vector (%lu, %x)", stub_msi_n - msi0, stub_msi_data);
    uint16_t u0 = used_idx(0), t0 = used_idx(1);
    uint64_t d0 = nlink_dropped[1], o0 = nlink_dropped[0];
    uint8_t fr[60];
    memset(fr, 0, sizeof fr); memcpy(fr, ME, 6); memcpy(fr + 6, GW, 6); pbe16(fr + 12, 0x0800);
    CHECK(vnet_receive(fr, 60) == 1 && used_idx(0) == u0 && nlink_dropped[1] == d0 + 1, "cable out: nothing arrives (dropped, counted)");
    uint8_t h[12]; vhdr(h, 0, 0, 0, 0, 0, 0);
    ncaught = 0;
    tx(h, fr, 60);
    CHECK(ncaught == 0 && used_idx(1) == (uint16_t)(t0 + 1) && nlink_dropped[0] == o0 + 1,
          "cable out: the packet is handed back, nothing reaches the backend (%d)", ncaught);
    msi0 = stub_msi_n;
    CHECK(nlink_set(0, 1, msg, sizeof msg) && mr(0x1006, 2) == 1, "plugged in: LINK_UP (%s)", msg);
    CHECK(stub_msi_n >= msi0 + 1, "configuration interrupt again");
    ncaught = 0;
    tx(h, fr, 60);
    CHECK(ncaught == 1, "cable in: the packet goes (%d)", ncaught);
    CHECK(vnet_receive(fr, 60) == 1 && used_idx(0) == (uint16_t)(u0 + 1), "cable in: a frame arrives");
    useen[0] = used_idx(0);
    /* a snapshot of a pulled cable: LNK0 written only then, read back */
    CHECK(nlink_set(0, 0, msg, sizeof msg), "out for the snapshot");
    SnapBuf b = { 0 };
    snap_save_nlink(&b);
    CHECK(b.n > 0, "LNK0 written while a cable is out");
    nlink_set(0, 1, msg, sizeof msg);
    SnapBuf none = { 0 };
    snap_save_nlink(&none);
    CHECK(none.n == 0, "nothing written with every cable in (older vslops read the snapshot)");
    SnapRd r = { b.p + 12, b.n - 12, 0, 0 };   /* past the section's tag (4) and length (8) */
    CHECK(snap_load_nlink(&r, 1) && !nlink_up(0) && mr(0x1006, 2) == 0, "loaded: out again, the status field too");
    nlink_absent();
    CHECK(nlink_up(0) && mr(0x1006, 2) == 1, "a snapshot without LNK0: every cable in");
    uint8_t bad[2] = { 2, 1 };
    SnapRd rb = { bad, 2, 0, 0 };
    CHECK(!snap_load_nlink(&rb, 0), "a snapshot for two cards refused on one");
    uint8_t bad2[2] = { 1, 7 };
    SnapRd rb2 = { bad2, 2, 0, 0 };
    CHECK(!snap_load_nlink(&rb2, 0) && nlink_up(0), "a damaged state refused");
    free(b.p); free(none.p);
}

static void test_options(void)
{
    CHECK(net_option("user") && g_net && g_net_nohost && !g_net_restrict && g_net_virtio, "user: virtio-net, no host access, the defaults");
    CHECK(net_option("user,model=virtio") && g_net && g_net_virtio && g_net_nohost, "user,model=virtio");
    CHECK(net_option("user,host,model=virtio") && !g_net_nohost && g_net_virtio, "user,host,model=virtio");
    CHECK(net_option("user,restrict=internet,host") && !g_net_nohost && g_net_restrict, "user,restrict=internet,host");
    CHECK(!net_option("user,host,nohost") && !net_option("user,restrict") && !net_option("user,restrict=on") &&
          !net_option("user,hosts"), "host with nohost, other restrict values refused");
    CHECK(net_option("user,nohost,model=virtio") && g_net_nohost && g_net_virtio, "user,nohost,model=virtio");
    CHECK(net_option("user,model=virtio,nohost") && g_net_nohost && g_net_virtio, "options in either order");
    CHECK(net_option("user,model=e1000e") && !g_net_virtio, "user,model=e1000e");
    CHECK(net_option("none") && !g_net, "none");
    CHECK(!net_option("user,model=virtio2") && !net_option("user,") && !net_option("users") &&
          !net_option("user,nohost,") && !net_option("virtio") && !net_option(""), "nonsense refused");
}

int main(void)
{
    ram_size = 64u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 0;
    g_net = 1; g_net_nohost = 0; g_net_virtio = 1;   /* -net user,host: frames go to 10.0.2.2 */
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    fprintf(stderr, "-- pci\n");     test_pci();
    fprintf(stderr, "-- tx\n");      test_tx();
    fprintf(stderr, "-- rx\n");      test_rx();
    fprintf(stderr, "-- snapshot\n"); test_snap_signalled();
    fprintf(stderr, "-- reentry\n"); test_reentry();
    fprintf(stderr, "-- hostile\n"); test_hostile();
    fprintf(stderr, "-- budget\n");  test_budget();
    fprintf(stderr, "-- link\n");    test_link();
    fprintf(stderr, "-- options\n"); test_options();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
