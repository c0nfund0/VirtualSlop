// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * fuzz_virtio_input.c - libFuzzer harness for virtio-input (-virtio-input:
 * src/dev/dev_virtio_input.c on src/dev/dev_virtio.c) and the input routing
 * (src/core/input.c), on the machine model with no hypervisor
 * (tests/control_stub.h).
 *
 * Each input starts from both devices reset and set up with a fuzzed queue
 * size, then runs operations (first byte's low bit picks the keyboard or
 * the tablet where it matters):
 *
 *   0  raw descriptor chain on queue 0 or 1: u8 count (1-6), 16 bytes each
 *   1  post event buffers: u8 count, u16 length, u8 flags
 *   2  host key: scan code, ext, down;  3  BIOS key word (u16)
 *   4  tablet event: u16 x, u16 y, u8 buttons, i8 wheel
 *   5  BAR0 write: u16 offset, u8 size, u64 value;  6  BAR0 read
 *   7  PCI configuration write: u8 offset, u8 size, u32 value
 *   8  device reset and set-up again (u16 queue size)
 *   9  CPU 0's poll (vin_poll)
 *  10  snapshot of the section, loaded back (check pass, then applied)
 *  11  configuration select/subsel, the whole answer read
 */
#include "../control_stub.h"

#define NQ 64u
typedef struct { int slot; uint64_t bar; uint64_t desc[2], avail[2], used[2]; uint16_t aidx[2]; } FDev;
static FDev fdv[2] = {
    { 0x10, 0, { 0x100000, 0x110000 }, { 0x108000, 0x118000 }, { 0x10C000, 0x11C000 }, { 0, 0 } },
    { 0x11, 0, { 0x200000, 0x210000 }, { 0x208000, 0x218000 }, { 0x20C000, 0x21C000 }, { 0, 0 } },
};
static uint64_t mr(FDev *d, uint32_t off, int sz) { return mmio_read(d->bar + off, sz); }
static void mw(FDev *d, uint32_t off, int sz, uint64_t v) { mmio_write(d->bar + off, sz, v); }
static void cfg_wr(int slot, int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint32_t cfg_rd(int slot, int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void setup(FDev *d, uint16_t qs)
{
    cfg_wr(d->slot, 4, 2, 7);
    d->bar = (uint64_t)(cfg_rd(d->slot, 0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(d->slot, 0x14, 4) << 32;
    mw(d, 0x14, 1, 0); mw(d, 0x14, 1, 3);
    mw(d, 0x08, 4, 1); mw(d, 0x0C, 4, 1);
    mw(d, 0x14, 1, 0x0B);
    for (int q = 0; q < 2; q++) {
        mw(d, 0x16, 2, (uint64_t)q); mw(d, 0x18, 2, qs); mw(d, 0x1A, 2, (uint64_t)q);
        mw(d, 0x20, 8, d->desc[q]); mw(d, 0x28, 8, d->avail[q]); mw(d, 0x30, 8, d->used[q]);
        static uint8_t z[0x1000];
        gpa_write(d->avail[q], z, 4 + 2 * NQ + 2); gpa_write(d->used[q], z, 4 + 8 * NQ + 2);
        mw(d, 0x1C, 2, 1);
        d->aidx[q] = 0;
    }
    mw(d, 0x14, 1, 0x0F);
}
static void post(FDev *d, int q, const uint64_t *a, const uint32_t *l, const uint16_t *fl, int n)
{
    uint16_t base = (uint16_t)((d->aidx[q] * 8u) % NQ);
    for (int i = 0; i < n; i++) {
        uint8_t e[16];
        uint16_t f = (uint16_t)(fl[i] | (i + 1 < n ? 1 : 0)), nx = (uint16_t)((base + i + 1) % NQ);
        memcpy(e, &a[i], 8); memcpy(e + 8, &l[i], 4); memcpy(e + 12, &f, 2); memcpy(e + 14, &nx, 2);
        gpa_write(d->desc[q] + 16u * ((base + (uint32_t)i) % NQ), e, 16);
    }
    gpa_write(d->avail[q] + 4 + 2u * (d->aidx[q] % NQ), &base, 2);
    d->aidx[q]++;
    gpa_write(d->avail[q] + 2, &d->aidx[q], 2);
    mw(d, 0x1800 + 4u * (uint32_t)q, 2, (uint64_t)q);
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
        g_vinput = 1;
        legacy_devices_register();
        pci_reset();
        pci_bios_place();
        inited = 1;
    }
    p = data; end = data + size;
    uint16_t qs = (uint16_t)(1u << (g8() % 8));   /* 1..128: 128 is over the maximum */
    for (int i = 0; i < 2; i++) setup(&fdv[i], qs > NQ ? (uint16_t)NQ : qs);
    for (int ops = 0; ops < 256 && more(1); ops++) {
        uint8_t op = g8();
        FDev *d = &fdv[op >> 7];
        switch (op & 0x7F) {
        case 0: {
            int q = g8() & 1, n = 1 + g8() % 6;
            uint64_t a[6]; uint32_t l[6]; uint16_t fl[6];
            for (int i = 0; i < n; i++) {
                a[i] = g64() % (ram_size + 0x1000);
                l[i] = g32() % 0x2000;
                fl[i] = g16() & 7;
            }
            post(d, q, a, l, fl, n);
            break; }
        case 1: {
            int n = 1 + g8() % 16;
            uint32_t len = g16() % 64;
            uint16_t fl = g8() & 2;
            for (int i = 0; i < n; i++) {
                uint64_t a = 0x400000 + (uint64_t)(d->aidx[0] % NQ) * 64;
                post(d, 0, &a, &len, &fl, 1);
            }
            break; }
        case 2: { uint8_t sc = g8(), ext = g8(), dn = g8(); input_kbd_scan(sc, ext & 1, dn & 1); if (!(dn & 1)) input_kbd_release(sc, ext & 1); break; }
        case 3: { uint16_t k = g16(); if (!input_kbd_take(k)) input_kbd_keyword(k); break; }
        case 4: { int x = (int16_t)g16(), y = (int16_t)g16(), b = g8(), w = (int8_t)g8(); input_tablet_event(x * 2, y * 2, b, w); break; }
        case 5: { uint16_t off = g16() & 0x3FFF; uint8_t sz = (uint8_t)(1u << (g8() & 3)); mw(d, off, sz, g64()); break; }
        case 6: { uint16_t off = g16() & 0x3FFF; uint8_t sz = (uint8_t)(1u << (g8() & 3)); (void)mr(d, off, sz); break; }
        case 7: { uint8_t off = g8(); uint8_t sz = (uint8_t)(1u << (g8() % 3)); cfg_wr(d->slot, off, sz, g32()); break; }
        case 8: { uint16_t s = (uint16_t)(1u << (g8() % 7)); setup(d, s); break; }
        case 9: vin_poll(); break;
        case 10: {
            SnapBuf b = { 0 };
            snap_save_vin(&b);
            if (b.n > 12) {
                SnapRd r = { b.p + 12, b.n - 12, 0, 0 };
                if (snap_load_vin(&r, 0)) { SnapRd r2 = { b.p + 12, b.n - 12, 0, 0 }; snap_load_vin(&r2, 1); }
            }
            free(b.p);
            break; }
        case 11: {
            mw(d, 0x1000, 1, g8()); mw(d, 0x1001, 1, g8());
            uint8_t sz = (uint8_t)mr(d, 0x1002, 1);
            /* the answer never exceeds u[128] - checked only while BAR0 is
             * still where set-up put it, not 0 (unassigned) and memory decoding is on (op 7 may
             * move or close it; reads then hit nothing and return all ones) */
            uint64_t now = (uint64_t)(cfg_rd(d->slot, 0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(d->slot, 0x14, 4) << 32;
            if (sz > 128 && now && now == d->bar && (cfg_rd(d->slot, 4, 2) & 2)) abort();
            for (uint32_t i = 0; i < 136; i++) (void)mr(d, 0x1000 + i, 1);
            break; }
        default: break;
        }
    }
    vin_poll();
    pci_reset();          /* BARs and command registers back for the next input (op 7 moves them) */
    pci_bios_place();
    return 0;
}
