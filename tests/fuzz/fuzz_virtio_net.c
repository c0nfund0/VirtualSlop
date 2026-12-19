// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_virtio_net.c - libFuzzer harness for virtio-net (-net user,model=virtio:
 * src/dev/dev_virtio_net.c on src/dev/dev_virtio.c, with the real NAT behind it),
 * on the machine model with no hypervisor (tests/control_stub.h).
 *
 * Each input starts from a device reset and set-up (every feature, or a
 * fuzzed feature set), then runs operations:
 *
 *   0  transmit a packet: the 12-byte virtio-net header from the input, then
 *      a frame - an IPv4 or IPv6 TCP template with fuzzed bytes patched in,
 *      or raw bytes - split over 1-3 descriptors at fuzzed points
 *   1  raw descriptor chain on queue 0 or 1: u8 count (1-6), 16 bytes each
 *   2  post receive buffers: u8 count, u16 size, u8 flags
 *   3  a frame from the NAT's side (vnet_receive), template or raw, with a
 *      fuzzed GSO MSS
 *   4  BAR0 write: u16 offset, u8 size, u64 value;  5  BAR0 read
 *   6  PCI configuration write: u8 offset, u8 size, u32 value
 *   7  device reset and set-up again (u32 features from the input)
 *   8  the NAT's poll (vnet_poll and net_poll)
 *   9  write the rings' event words (used_event, avail flags)
 */
#include "../control_stub.h"

static uint64_t bar;
static const uint64_t qdesc[2] = { 0x100000, 0x110000 }, qavail[2] = { 0x108000, 0x118000 }, qused[2] = { 0x10C000, 0x11C000 };
static uint16_t aidx[2];
#define QN 256u

static uint64_t mr(uint32_t off, int sz) { return mmio_read(bar + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(bar + off, sz, v); }
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | 4u << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | 4u << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}

static void setup(uint64_t feat)
{
    cfg_wr(4, 2, 7);
    bar = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    mw(0x14, 1, 0); mw(0x14, 1, 3);
    mw(0x08, 4, 0); mw(0x0C, 4, (uint32_t)feat); mw(0x08, 4, 1); mw(0x0C, 4, (uint32_t)(feat >> 32));
    mw(0x14, 1, 0x0B);
    for (int q = 0; q < 2; q++) {
        mw(0x16, 2, (uint64_t)q); mw(0x18, 2, QN); mw(0x1A, 2, (uint64_t)q);
        mw(0x20, 8, qdesc[q]); mw(0x28, 8, qavail[q]); mw(0x30, 8, qused[q]);
        static uint8_t z[0x1000];
        gpa_write(qavail[q], z, 4 + 2 * QN + 2); gpa_write(qused[q], z, 4 + 8 * QN + 2);
        mw(0x1C, 2, 1);
        aidx[q] = 0;
    }
    mw(0x14, 1, 0x0F);
}
static void post(int q, const uint64_t *a, const uint32_t *l, const uint16_t *fl, int n)
{
    uint16_t base = (uint16_t)((aidx[q] * 8u) % QN);   /* chains in different descriptor slots */
    for (int i = 0; i < n; i++) {
        uint8_t e[16];
        uint16_t f = (uint16_t)(fl[i] | (i + 1 < n ? 1 : 0)), nx = (uint16_t)((base + i + 1) % QN);
        memcpy(e, &a[i], 8); memcpy(e + 8, &l[i], 4); memcpy(e + 12, &f, 2); memcpy(e + 14, &nx, 2);
        gpa_write(qdesc[q] + 16u * ((base + (uint32_t)i) % QN), e, 16);
    }
    gpa_write(qavail[q] + 4 + 2u * (aidx[q] % QN), &base, 2);
    aidx[q]++;
    gpa_write(qavail[q] + 2, &aidx[q], 2);
    mw(0x1800 + 4u * (uint32_t)q, 2, (uint64_t)q);
}

static const uint8_t *p, *end;
static int more(size_t n) { return (size_t)(end - p) >= n; }
static uint8_t g8(void) { return more(1) ? *p++ : 0; }
static uint16_t g16(void) { uint16_t v = 0; if (more(2)) { memcpy(&v, p, 2); p += 2; } return v; }
static uint32_t g32(void) { uint32_t v = 0; if (more(4)) { memcpy(&v, p, 4); p += 4; } return v; }
static uint64_t g64(void) { uint64_t v = 0; if (more(8)) { memcpy(&v, p, 8); p += 8; } return v; }

static uint8_t frame[70000];
/* A frame: TCP over IPv4 or IPv6 (to the NAT's addresses) or raw input
 * bytes; then a few fuzzed byte patches. Returns its length. */
static uint32_t mk_frame(void)
{
    uint8_t kind = g8();
    uint32_t n = g16();
    if (kind % 3 == 2) {
        n %= 2048;
        for (uint32_t i = 0; i < n; i++) frame[i] = g8();
        return n;
    }
    int v6 = kind % 3 == 1;
    uint32_t hl = v6 ? 74 : 54;
    n = hl + (n % 65400);
    memset(frame, 0, n);
    static const uint8_t gw[6] = { 0x52, 0x55, 0x0A, 0x00, 0x02, 0x02 }, me[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    memcpy(frame, gw, 6); memcpy(frame + 6, me, 6);
    uint8_t *ip = frame + 14, *t = ip + (v6 ? 40 : 20);
    if (v6) { frame[12] = 0x86; frame[13] = 0xDD; ip[0] = 0x60; ip[4] = (uint8_t)((n - 54) >> 8); ip[5] = (uint8_t)(n - 54); ip[6] = 6; }
    else {
        frame[12] = 0x08; ip[0] = 0x45; ip[2] = (uint8_t)((n - 14) >> 8); ip[3] = (uint8_t)(n - 14); ip[8] = 64; ip[9] = 6;
        ip[12] = 10; ip[15] = 15; ip[16] = 10; ip[19] = 2;
    }
    t[12] = 0x50; t[13] = 0x18;
    for (int k = g8() & 7; k > 0; k--) { uint16_t at = g16(); frame[at % n] = g8(); }
    return n;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    const uint64_t ALL = VNET_F_CSUM | VNET_F_GUEST_CSUM | VNET_F_MAC | VNET_F_GUEST_TSO4 | VNET_F_HOST_TSO4 |
                         VNET_F_HOST_TSO6 | VNET_F_MRG_RXBUF | VNET_F_STATUS | VIRTIO_F_RING_EVENT_IDX | VIRTIO_F_VERSION_1;
    if (!inited) {
        ram_size = 32u << 20; ram_high = 0;
        ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
        g_ahci = 0;
        g_net = 1; g_net_virtio = 1;
        legacy_devices_register();
        pci_reset();
        pci_bios_place();
        inited = 1;
    }
    setup(ALL);
    p = data; end = data + size;
    for (int ops = 0; more(1) && ops < 100; ops++) {
        switch (g8() % 10) {
        case 0: {
            uint8_t h[12];
            for (int i = 0; i < 12; i++) h[i] = g8();
            uint32_t n = mk_frame(), s1 = g16(), s2 = g16();
            s1 = n ? s1 % (n + 1) : 0; s2 = n ? s2 % (n + 1) : 0;
            if (s1 > s2) { uint32_t t = s1; s1 = s2; s2 = t; }
            gpa_write(0x400000, h, 12);
            gpa_write(0x400100, frame, s1);
            gpa_write(0x500000, frame + s1, s2 - s1);
            gpa_write(0x600000, frame + s2, n - s2);
            uint64_t a[4] = { 0x400000, 0x400100, 0x500000, 0x600000 };
            uint32_t l[4] = { 12, s1, s2 - s1, n - s2 };
            uint16_t f[4] = { 0, 0, 0, 0 };
            post(1, a, l, f, 4);
            break; }
        case 1: {
            int q = g8() & 1, n = 1 + g8() % 6;
            uint64_t a[6]; uint32_t l[6]; uint16_t f[6];
            for (int i = 0; i < n; i++) { a[i] = g64() & 0x3FFFFFF; l[i] = g32() & 0x1FFFF; f[i] = g16() & 0xFE; }
            post(q, a, l, f, n);
            break; }
        case 2: {
            int n = 1 + g8() % 32;
            uint32_t sz = g16() % 9000;
            uint16_t fl = (g8() & 1) ? 0 : 2;
            for (int i = 0; i < n; i++) {
                uint64_t a = 0x800000 + (uint64_t)(aidx[0] % QN) * 9000;
                post(0, &a, &sz, &fl, 1);
            }
            break; }
        case 3: {
            uint16_t mss = g16();
            uint32_t n = mk_frame();
            vnet_rx_gso = (uint16_t)(mss % 3 ? mss : 0);
            (void)vnet_receive(frame, n);
            vnet_rx_gso = 0;
            break; }
        case 4: { uint16_t o = g16() & 0x3FFF; uint8_t s = (uint8_t)(1 << (g8() & 3)); mw(o, s, g64()); break; }
        case 5: { uint16_t o = g16() & 0x3FFF; (void)mr(o, 1 << (g8() & 3)); break; }
        case 6: { uint8_t o = g8(); uint8_t s = (uint8_t)(1 << (g8() % 3)); cfg_wr(o, s, g32()); break; }
        case 7: { uint32_t m = g32(); setup((m & 1) ? ALL : (ALL & ((uint64_t)m | 0xFFFFFFFF00000000ull))); break; }
        case 8: vnet_poll(); net_poll(); break;
        default: {
            int q = g8() & 1;
            uint16_t v = g16();
            if (g8() & 1) gpa_write(qavail[q] + 4 + 2 * QN, &v, 2); else gpa_write(qavail[q], &v, 2);
            break; }
        }
    }
    pci_reset();
    pci_bios_place();
    return 0;
}
