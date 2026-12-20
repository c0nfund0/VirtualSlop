// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_virtio_rng.c - libFuzzer harness for virtio-rng (-rng:
 * src/dev/dev_virtio_rng.c on src/dev/dev_virtio.c), on the machine model
 * with no hypervisor (tests/control_stub.h; host_ns() moves 1 us a call).
 *
 * Each input starts from the device reset and set up with a fuzzed queue
 * size, then runs operations:
 *
 *   0  raw descriptor chain: u8 count (1-6), 16 bytes each, then a doorbell
 *   1  post request buffers: u8 count, u32 length, u8 flags
 *   2  BAR0 write: u16 offset, u8 size, u64 value;  3  BAR0 read
 *   4  PCI configuration write: u8 offset, u8 size, u32 value
 *   5  device reset and set-up again (u8: queue size)
 *   6  CPU 0's poll (vrng_poll)
 *   7  the random source fails or works again (u8 low bit)
 *   8  snapshot of the section, loaded back (check pass, then applied)
 *   9  an available index written straight (u16)
 *
 * What it checks beyond the sanitizers: the device never hands back more
 * bytes in one buffer than VRNG_REQ_MAX, nor than the buffer holds.
 */
#include "../control_stub.h"

#define NQ 64u
static const uint64_t DESC = 0x100000, AVAIL = 0x108000, USED = 0x10C000;
/* Request buffers stay at or above this: the descriptor, available and used
 * rings (and with a queue size up to 128, all of their entries) sit below
 * 0x110000, so a doorbell's DMA into a buffer can never rewrite them. That
 * is what makes the descriptor table stable across a doorbell, which
 * check_used() relies on when it walks the chain at a used head. */
static const uint64_t BUF_LO = 0x200000;
static uint64_t bar;
static uint16_t aidx, useen;
static uint64_t mr(uint32_t off, int sz) { return mmio_read(bar + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(bar + off, sz, v); }
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)VRNG_SLOT << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)VRNG_SLOT << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void setup(uint16_t qs)
{
    cfg_wr(4, 2, 7);
    bar = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    mw(0x14, 1, 0); mw(0x14, 1, 3);
    mw(0x08, 4, 1); mw(0x0C, 4, 1);
    mw(0x14, 1, 0x0B);
    mw(0x16, 2, 0); mw(0x18, 2, qs);
    mw(0x20, 8, DESC); mw(0x28, 8, AVAIL); mw(0x30, 8, USED);
    static uint8_t z[0x1000];
    gpa_write(AVAIL, z, 4 + 2 * NQ + 2); gpa_write(USED, z, 4 + 8 * NQ + 2);
    mw(0x1C, 2, 1);
    mw(0x14, 1, 0x0F);
    aidx = useen = 0;
}
/* the writable bytes of the chain at head, as the device read it. Buffers
 * stay at BUF_LO and above, so the descriptor table does not change between
 * the doorbell and this check. (The avail index can be forged - op 9 - so
 * the chain at head is not necessarily the one last posted with that head;
 * the device's own bound is the chain it popped, which virtq_pop() copied
 * once: w <= its wr_len.) */
static uint32_t chain_wr(uint16_t head)
{
    uint32_t total = 0;
    uint16_t i = head;
    for (int n = 0; n < (int)NQ && i < NQ; n++) {
        uint8_t d[16];
        gpa_read(DESC + 16u * i, d, 16);
        uint32_t l; uint16_t fl, nx;
        memcpy(&l, d + 8, 4); memcpy(&fl, d + 12, 2); memcpy(&nx, d + 14, 2);
        if (fl & 2) total += l;          /* VRING_DESC_F_WRITE */
        if (!(fl & 1)) break;            /* VRING_DESC_F_NEXT */
        i = nx;
    }
    return total;
}
/* the used ring: no buffer got more than the cap or than it holds */
static void check_used(void)
{
    uint16_t ui = 0;
    gpa_read(USED + 2, &ui, 2);
    for (int k = 0; useen != ui && k < (int)NQ; k++, useen++) {
        uint32_t e[2] = { 0, 0 };
        gpa_read(USED + 4 + 8u * (useen % NQ), e, 8);
        if (e[1] > VRNG_REQ_MAX) abort();
        if (e[0] < NQ && e[1] > chain_wr(e[0])) abort();
    }
}

static void post(const uint64_t *a, const uint32_t *l, const uint16_t *fl, int n)
{
    uint16_t base = (uint16_t)((aidx * 8u) % NQ);
    for (int i = 0; i < n; i++) {
        uint8_t e[16];
        uint16_t f = (uint16_t)(fl[i] | (i + 1 < n ? 1 : 0)), nx = (uint16_t)((base + i + 1) % NQ);
        memcpy(e, &a[i], 8); memcpy(e + 8, &l[i], 4); memcpy(e + 12, &f, 2); memcpy(e + 14, &nx, 2);
        gpa_write(DESC + 16u * ((base + (uint32_t)i) % NQ), e, 16);
    }
    gpa_write(AVAIL + 4 + 2u * (aidx % NQ), &base, 2);
    aidx++;
    gpa_write(AVAIL + 2, &aidx, 2);
    mw(0x1800, 2, 0);
    check_used();   /* now: the descriptor table is as the device read it */
}
static const uint8_t *p, *end;
static int more(size_t n) { return (size_t)(end - p) >= n; }
static uint8_t g8(void) { return more(1) ? *p++ : 0; }
static uint16_t g16(void) { uint16_t v = 0; if (more(2)) { memcpy(&v, p, 2); p += 2; } return v; }
static uint32_t g32(void) { uint32_t v = 0; if (more(4)) { memcpy(&v, p, 4); p += 4; } return v; }
static uint64_t g64(void) { uint64_t v = 0; if (more(8)) { memcpy(&v, p, 8); p += 8; } return v; }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    if (!inited) {
        ram_size = 32u << 20; ram_high = 0;
        ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
        g_ahci = 0;
        legacy_devices_register();
        pci_reset();
        pci_bios_place();
        inited = 1;
    }
    p = data; end = data + size;
    stub_random_fail = 0;
    uint16_t qs = (uint16_t)(1u << (g8() % 8));   /* 1..128: 128 is over the maximum */
    setup(qs);
    for (int ops = 0; ops < 256 && more(1); ops++) {
        uint8_t op = g8();
        switch (op % 10) {
        case 0: {
            int n = 1 + g8() % 6;
            uint64_t a[6]; uint32_t l[6]; uint16_t fl[6];
            for (int i = 0; i < n; i++) {
                a[i] = BUF_LO + g64() % (ram_size + 0x1000 - BUF_LO);   /* off the rings, see BUF_LO */
                l[i] = g32() % 0x20000;
                fl[i] = g16() & 7;
            }
            post(a, l, fl, n);
            break; }
        case 1: {
            int n = 1 + g8() % 16;
            uint32_t len = g32() % 0x20000;
            uint16_t fl = g8() & 2;
            for (int i = 0; i < n; i++) {
                uint64_t a = 0x400000 + (uint64_t)(aidx % NQ) * 0x20000;
                post(&a, &len, &fl, 1);
            }
            break; }
        case 2: { uint16_t off = g16() & 0x3FFF; uint8_t sz = (uint8_t)(1u << (g8() & 3)); mw(off, sz, g64()); break; }
        case 3: { uint16_t off = g16() & 0x3FFF; uint8_t sz = (uint8_t)(1u << (g8() & 3)); (void)mr(off, sz); break; }
        case 4: { uint8_t off = g8(); uint8_t sz = (uint8_t)(1u << (g8() % 3)); cfg_wr(off, sz, g32()); break; }
        case 5: setup((uint16_t)(1u << (g8() % 7))); break;
        case 6: vrng_poll(); break;
        case 7: stub_random_fail = g8() & 1; break;
        case 8: {
            SnapBuf b = { 0 };
            snap_save_vrng(&b);
            if (b.n > 12) {
                SnapRd r = { b.p + 12, b.n - 12, 0, 0 };
                if (snap_load_vrng(&r, 0)) { SnapRd r2 = { b.p + 12, b.n - 12, 0, 0 }; snap_load_vrng(&r2, 1); }
            }
            free(b.p);
            break; }
        case 9: { uint16_t v = g16(); gpa_write(AVAIL + 2, &v, 2); mw(0x1800, 2, 0); break; }
        default: break;
        }
        check_used();
    }
    stub_random_fail = 0;
    vrng_poll();
    check_used();
    pci_reset();          /* BARs and command registers back for the next input (op 4 moves them) */
    pci_bios_place();
    return 0;
}
