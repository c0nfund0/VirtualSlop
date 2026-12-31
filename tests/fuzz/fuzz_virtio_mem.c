// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_virtio_mem.c - libFuzzer harness for virtio-mem (-mem-max:
 * src/dev/dev_virtio_mem.c on src/dev/dev_virtio.c), on the machine model
 * with no hypervisor (tests/control_stub.h).
 *
 * Each input starts from an empty region and a device set up, then runs
 * operations: 0-2 a request (type, block and count mostly near the region),
 * 3 a raw request and lengths, 4 BAR0 write, 5 BAR0 read, 6 PCI
 * configuration write, 7 reset and set-up, 8 the poll, 9 a new size asked
 * for, 10 the host refuses blocks or not, 11 a pin taken or dropped,
 * 12 a snapshot of the machine's section, loaded back, 13 vslop reading and
 * writing through gpa_ptr() at a fuzzed address, 14 the ring moved into the
 * region.
 *
 * What it checks beyond the sanitizers: a block's memory is inaccessible
 * (mprotect) unless the platform was asked for it; gpa_ptr() gives a block
 * exactly when it is mapped and never while it leaves; the guest never has
 * more than the largest size asked for.
 */
#include <stdint.h>
#include <sys/mman.h>
#include "../control_stub.h"
#include "dev/dev_virtio_mem.h"

#define BAD() (fprintf(stderr, "fuzz_virtio_mem.c:%d: broken\n", __LINE__), abort())
#define NB 64u
static uint8_t *h_base, h_map[GPA_HOT_BLOCKS];
static int h_refuse;
static uint32_t h_n, h_cap;   /* mapped; the most there may be */
static uint8_t *p_reserve(uint64_t b, uint64_t e, uint32_t k, char *w, size_t n)
{
    (void)e; (void)k; (void)w; (void)n;
    h_base = mmap(NULL, b, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return h_base == MAP_FAILED ? NULL : h_base;
}
static int p_plug(uint32_t i, uint8_t *h, uint64_t gpa, uint64_t n)
{
    if (h_map[i] || h != h_base + i * n || gpa != gpa_hot.base + i * n) BAD();
    if (h_refuse) return 0;
    if (mprotect(h, n, PROT_READ | PROT_WRITE)) BAD();
    h_map[i] = 1;
    if (++h_n > h_cap) BAD();
    return 1;
}
static int p_unmap(uint32_t i, uint64_t gpa, uint64_t n)
{
    if (!h_map[i] || gpa_ptr(gpa, n)) BAD();
    h_map[i] = 0; h_n--;
    return 1;
}
static void p_release(uint8_t *h, uint64_t n)
{
    if (h_map[(uint64_t)(h - h_base) >> gpa_hot.shift]) BAD();
    if (madvise(h, n, MADV_DONTNEED) || mprotect(h, n, PROT_NONE)) BAD();
}
static uint64_t p_avail(void) { return 64ull << 30; }
static const VmemPlat plat = { p_reserve, p_plug, p_unmap, p_release, p_avail };

static uint64_t bar, ring;
static uint16_t aidx;
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(bar + off, sz, v); }
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)VMEM_SLOT << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)VMEM_SLOT << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void setup(void)
{
    static uint8_t z[0x1000];
    cfg_wr(4, 2, 7);
    bar = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    mw(0x14, 1, 0); mw(0x14, 1, 3);
    mw(0x08, 4, 0); mw(0x0C, 4, 2);
    mw(0x08, 4, 1); mw(0x0C, 4, 1);
    mw(0x14, 1, 0x0B);
    mw(0x16, 2, 0); mw(0x18, 2, 64);
    mw(0x20, 8, ring); mw(0x28, 8, ring + 0x1000); mw(0x30, 8, ring + 0x2000);
    gpa_write(ring + 0x1000, z, 0x1000); gpa_write(ring + 0x2000, z, 0x1000);
    mw(0x1C, 2, 1);
    mw(0x14, 1, 0x0F);
    aidx = 0;
}
static void post(const uint8_t *q, uint32_t ql, uint32_t rl)
{
    uint64_t qa = 0x200000 + (aidx % 32) * 64u;
    uint8_t e[16];
    uint16_t h = (uint16_t)(aidx % 32 * 2), f = 1, nx = (uint16_t)(h + 1);
    gpa_write(qa, q, 24);
    memcpy(e, &qa, 8); memcpy(e + 8, &ql, 4); memcpy(e + 12, &f, 2); memcpy(e + 14, &nx, 2);
    gpa_write(ring + 16u * h, e, 16);
    qa += 32; f = 2; nx = 0;
    memcpy(e, &qa, 8); memcpy(e + 8, &rl, 4); memcpy(e + 12, &f, 2); memcpy(e + 14, &nx, 2);
    gpa_write(ring + 16u * (h + 1u), e, 16);
    gpa_write(ring + 0x1004 + 2u * (aidx % 64), &h, 2);
    aidx++;
    gpa_write(ring + 0x1002, &aidx, 2);
    mw(0x1800, 2, 0);
}
static void check(void)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < NB; i++) {
        uint8_t *p = gpa_ptr(gpa_hot.base + ((uint64_t)i << gpa_hot.shift), 1);
        if (p && !h_map[i]) BAD();
        n += h_map[i];
    }
    if (n != h_n) BAD();
}
static const uint8_t *p, *end;
static uint8_t g8(void) { return p < end ? *p++ : 0; }
static uint64_t gn(int n) { uint64_t v = 0; for (int i = 0; i < n; i++) v |= (uint64_t)g8() << (8 * i); return v; }

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    char why[300];
    if (!inited) {
        ram_size = 32u << 20; ram_high = 0;
        ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
        g_ahci = 0;
        vmem_plat = &plat;
        g_mem_max = ram_size + ((uint64_t)NB << 21);
        h_cap = NB;
        vmem_options();
        legacy_devices_register();
        if (gpa_hot.nblk != NB) BAD();
        inited = 1;
    }
    p = data; end = data + size;
    h_refuse = 0;
    memset(gpa_hot.pin, 0, sizeof gpa_hot.pin);
    pci_reset(); pci_bios_place();
    check();
    if (h_n) BAD();   /* a machine reset leaves no block */
    ring = 0x100000;
    vmem_ask(ram_size + ((uint64_t)(g8() % (NB + 1)) << 21), why, sizeof why);
    setup();
    int pins = 0;
    for (int ops = 0; ops < 256 && p < end; ops++) {
        uint8_t q[24] = { 0 }, op = g8() % 15;
        switch (op) {
        case 0: case 1: case 2: {
            uint64_t a = gpa_hot.base + ((uint64_t)(g8() % (NB + 2)) << gpa_hot.shift);
            uint8_t n = g8();
            q[0] = op < 2 ? op : g8() % 5;
            memcpy(q + 8, &a, 8);
            q[16] = n & 0x80 ? n & 0x7F : n % 5;
            post(q, 24, 10);
            break; }
        case 3: for (int i = 0; i < 24; i++) q[i] = g8(); { uint32_t a = g8() & 31, b = g8() & 15; post(q, a, b); } break;
        case 4: { uint32_t off = (uint32_t)gn(2) & 0x3FFF; mw(off, 1 << (g8() & 3), gn(8)); break; }
        case 5: { uint32_t off = (uint32_t)gn(2) & 0x3FFF; (void)mmio_read(bar + off, 1 << (g8() & 3)); break; }
        case 6: { uint8_t off = g8(); int sz = 1 << (g8() % 3); cfg_wr(off, sz, (uint32_t)gn(4)); break; }
        case 7: setup(); break;
        case 8: vmem_poll(); break;
        case 9: vmem_ask(ram_size + ((uint64_t)(g8() % (NB + 1)) << 21), why, sizeof why); break;
        case 10: h_refuse = g8() & 1; break;
        case 11: { uint64_t a = gpa_hot.base + ((uint64_t)(g8() % NB) << 21); if (pins < 8 && gpa_ptr(a, 1)) { gpa_pin(a, 1, 1); pins++; } else gpa_pin(a, 1, -1); break; }
        case 12: {
            SnapBuf b = { 0 };
            vmem_settle();
            snap_save_vmem(&b);
            if (b.n > 12) {
                if (p < end) b.p[12 + g8() % (b.n - 12)] ^= g8();
                SnapRd r = { b.p + 12, b.n - 12, 0, 0 };
                (void)snap_load_vmem(&r, 0);   /* checked only: without HRM0 its blocks do not match unless there are none */
            }
            free(b.p);
            break; }
        case 13: {
            uint64_t a = gpa_hot.base + gn(4) % (gpa_hot.size + 0x1000), n = gn(3);
            uint8_t *x = gpa_ptr(a, n);
            if (x && n) { x[0] ^= 1; x[n - 1] ^= 1; }
            break; }
        case 14: ring = g8() & 1 ? gpa_hot.base + ((uint64_t)(g8() % NB) << 21) : 0x100000; setup(); break;
        }
        check();
    }
    h_refuse = 0;
    memset(gpa_hot.pin, 0, sizeof gpa_hot.pin);
    vmem_settle();
    check();
    return 0;
}
