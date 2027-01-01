// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_virtio_mem.c - virtio-mem (src/dev/dev_virtio_mem.c, -mem-max)
 * driven like Linux's virtio_mem driver, with no hypervisor: a platform
 * stub keeps what is mapped in the guest and what the host has given, and
 * a block's memory is inaccessible (mprotect) whenever the device has given
 * it back, so any use of it after that ends the test.
 * Identity and configuration, plug and unplug, sizes, gpa_ptr() over
 * blocks that come and go, a DMA ring in a block that leaves, pins, a host
 * without memory, a hypervisor that refuses, slices, resets with a request
 * half done, snapshots (whole, damaged, with and without the device), the
 * SRAT, options, vm.cfg and the control command; then hostile requests, a
 * million of them random against a model. tests/test_virtio_mem.sh runs it
 * under ASan and UBSan.
 */
#include <stdint.h>
#include <sys/mman.h>
#include "control_stub.h"
#include "ctl/ctl_memory.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define MB (1ull << 20)

/* ---- the platform */
static uint8_t *h_base;
static uint64_t h_size, h_avail = 64ull << 30;
static uint8_t h_map[GPA_HOT_BLOCKS];
static int h_plug_fail = -1, h_unmap_fail, h_bad;      /* h_plug_fail: how many more plugs work, -1 all */
static uint32_t h_mapped, h_most;
static uint64_t h_released, h_slow_ns;
static uint8_t *p_reserve(uint64_t bytes, uint64_t end, uint32_t blocks, char *why, size_t n)
{
    (void)end; (void)why; (void)n;
    if (blocks > GPA_HOT_BLOCKS) h_bad++;
    h_base = mmap(NULL, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    h_size = bytes;
    return h_base == MAP_FAILED ? NULL : h_base;
}
static int p_plug(uint32_t i, uint8_t *host, uint64_t gpa, uint64_t n)
{
    stub_now += h_slow_ns;
    if (h_map[i] || host != h_base + i * n || gpa != gpa_hot.base + i * n) h_bad++;
    if (!h_plug_fail) return 0;
    if (h_plug_fail > 0) h_plug_fail--;
    if (mprotect(host, n, PROT_READ | PROT_WRITE)) abort();
    h_map[i] = 1;
    if (++h_mapped > h_most) h_most = h_mapped;
    return 1;
}
static int p_unmap(uint32_t i, uint64_t gpa, uint64_t n)
{
    (void)gpa; (void)n;
    if (h_unmap_fail) return 0;
    if (!h_map[i]) h_bad++;
    h_map[i] = 0; h_mapped--;
    return 1;
}
static void p_release(uint8_t *host, uint64_t n)
{
    stub_now += h_slow_ns;
    if (h_map[(uint64_t)(host - h_base) >> gpa_hot.shift]) h_bad++;       /* given back while the guest still had it */
    if (madvise(host, n, MADV_DONTNEED) || mprotect(host, n, PROT_NONE)) abort();
    h_released += n;
}
static uint64_t p_avail(void) { return h_avail; }
static const VmemPlat plat = { p_reserve, p_plug, p_unmap, p_release, p_avail };

/* ---- a driver */
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)VMEM_SLOT << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)VMEM_SLOT << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint64_t bar;
static uint64_t D = 0x100000, A = 0x108000, U = 0x10C000, Q = 0x200000, R = 0x210000;
static uint16_t aidx, useen;
static uint64_t mr(uint32_t off, int sz) { return mmio_read(bar + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(bar + off, sz, v); }
static uint64_t dc(uint32_t off) { return mr(0x1000 + off, 4) | mr(0x1004 + off, 4) << 32; }
#define PLUGGED dc(40)
#define ASKED   dc(48)
static void put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { fprintf(stderr, "test: bad address\n"); exit(2); } }
static uint16_t used(void) { uint16_t v = 0; gpa_read(U + 2, &v, 2); return v; }
static int drv(void)
{
    cfg_wr(4, 2, 6);
    bar = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    mw(0x14, 1, 0); mw(0x14, 1, 3);
    mw(0x08, 4, 0); mw(0x0C, 4, 2);
    mw(0x08, 4, 1); mw(0x0C, 4, 1);
    mw(0x14, 1, 0x0B);
    mw(0x16, 2, 0); mw(0x18, 2, 64);
    mw(0x20, 8, D); mw(0x28, 8, A); mw(0x30, 8, U);
    static uint8_t z[0x1000];
    put(A, z, 4 + 2 * 64 + 2); put(U, z, 4 + 8 * 64 + 2);
    mw(0x1C, 2, 1);
    aidx = useen = 0;
    mw(0x14, 1, 0x0F);
    return mr(0x14, 1) == 0x0F;
}
static void desc(uint16_t i, uint64_t a, uint32_t n, uint16_t fl, uint16_t nx)
{
    uint8_t e[16];
    memcpy(e, &a, 8); memcpy(e + 8, &n, 4); memcpy(e + 12, &fl, 2); memcpy(e + 14, &nx, 2);
    put(D + 16u * i, e, 16);
}
static void post(uint16_t type, uint64_t addr, uint16_t nb, uint32_t ql, uint32_t rl)
{
    uint8_t q[24] = { 0 }, ff[10];
    memcpy(q, &type, 2); memcpy(q + 8, &addr, 8); memcpy(q + 16, &nb, 2);
    memset(ff, 0xFF, 10);
    uint16_t s = (uint16_t)(aidx % 32);
    put(Q + 32u * s, q, 24); put(R + 32u * s, ff, 10);
    desc((uint16_t)(2 * s), Q + 32u * s, ql, 1, (uint16_t)(2 * s + 1));
    desc((uint16_t)(2 * s + 1), R + 32u * s, rl, 2, 0);
    uint16_t h = (uint16_t)(2 * s);
    put(A + 4 + 2u * (aidx % 64), &h, 2);
    aidx++;
    put(A + 2, &aidx, 2);
}
static void bell(void) { mw(0x1800, 2, 0); }
static int state;
static int result(void)   /* the next answer: its type, -1 none */
{
    if (used() == useen) return -1;
    uint8_t b[10];
    gpa_read(R + 32u * (useen % 32), b, 10);
    useen++;
    state = b[8] | b[9] << 8;
    return b[0] | b[1] << 8;
}
enum { PLUG, UNPLUG, UNPLUG_ALL, STATE };
enum { ACK, NACK, BUSY, ERROR };
static int polls;
static int req(uint16_t type, uint64_t addr, uint16_t nb)
{
    post(type, addr, nb, 24, 10);
    bell();
    for (polls = 0; used() == useen && polls < 100000; polls++) vmem_poll();
    return result();
}
static uint64_t B(uint32_t i) { return gpa_hot.base + ((uint64_t)i << gpa_hot.shift); }
static int ask(uint64_t mb) { char w[300]; return vmem_ask(mb * MB, w, sizeof w); }
static void none(void) { ask(64); CHECK(req(UNPLUG_ALL, 0, 0) == ACK && !PLUGGED && !h_mapped, "all gone"); }

static void t_basic(void)
{
    CHECK(cfg_rd(0, 4) == 0x10581AF4 && cfg_rd(8, 4) >> 8 == 0xFF0000, "1AF4:1058 (%08X)", cfg_rd(0, 4));
    CHECK(drv(), "driver set-up");
    mw(0, 4, 0); CHECK(mr(4, 4) == 2, "UNPLUGGED_INACCESSIBLE alone (%llX)", (unsigned long long)mr(4, 4));
    CHECK(dc(0) == 2 * MB && dc(16) == 5ull << 30 && dc(24) == 256 * MB && dc(32) == 256 * MB && !PLUGGED && !ASKED,
          "configuration: %llX %llX %llX", (unsigned long long)dc(0), (unsigned long long)dc(16), (unsigned long long)dc(24));
    mw(0x1000 + 48, 4, 0x1000000); CHECK(!ASKED, "read-only");
    CHECK(req(PLUG, B(0), 1) == NACK && !h_mapped, "more than asked for: NACK");
    CHECK(req(STATE, B(0), 128) == ACK && state == 1, "absent");
    CHECK(!gpa_ptr(B(0), 1) && !gpa_ptr(B(0), 0), "not RAM");
    uint8_t g = (uint8_t)mr(0x15, 1);
    CHECK(ask(64 + 7) && ASKED == 8 * MB && (uint8_t)mr(0x15, 1) != g, "7 MB more: rounded up to 8, a new generation");
    CHECK(req(PLUG, B(3), 4) == ACK && PLUGGED == 8 * MB && h_mapped == 4, "8 MB plugged");
    CHECK(req(PLUG, B(9), 1) == NACK, "and not one block more");
    CHECK(req(STATE, B(3), 4) == ACK && state == 0, "there");
    CHECK(req(STATE, B(2), 3) == ACK && state == 2, "mixed");
    CHECK(gpa_ptr(B(3), 8 * MB) == h_base + 6 * MB && !gpa_ptr(B(3), 8 * MB + 1) && !gpa_ptr(B(3) - 1, 2) && !gpa_ptr(B(6), 4 * MB) &&
          gpa_ptr(B(6) + 2 * MB - 1, 1) && !gpa_ptr(B(7), 0), "gpa_ptr() sees whole ranges of blocks");
    CHECK(!gpa_ptr(B(3), UINT64_MAX) && !gpa_ptr(UINT64_MAX, 1) && !gpa_ptr(UINT64_MAX - 5, 20), "and nothing wraps");
    uint64_t v = 0x1122334455667788ull, w = 0;
    CHECK(gpa_write(B(4) - 4, &v, 8) && gpa_read(B(4) - 4, &w, 8) && w == v, "across two blocks");
    CHECK(req(PLUG, B(5), 1) == ERROR && req(UNPLUG, B(6), 2) == ERROR && PLUGGED == 8 * MB, "there twice, gone twice: ERROR");
    CHECK(ask(64) && !ASKED && req(UNPLUG, B(4), 2) == ACK && PLUGGED == 4 * MB && h_released == 4 * MB, "4 MB given back to the host");
    CHECK(!gpa_ptr(B(4), 1) && !gpa_read(B(4) - 4, &w, 8) && gpa_ptr(B(3), 2 * MB), "the block is not RAM any more");
    none();
    ask(128); req(PLUG, B(4), 1);
    CHECK(gpa_read(B(4), &w, 8) && !w, "back again: zeroes");
    none();
}

static void t_errors(void)
{
    ask(320);
    CHECK(req(PLUG, B(0) + 4096, 1) == ERROR && req(PLUG, B(0) - 2 * MB, 1) == ERROR && req(PLUG, 0, 1) == ERROR &&
          req(PLUG, B(128), 1) == ERROR && req(PLUG, B(127), 2) == ERROR && req(PLUG, B(0), 0) == ERROR && req(PLUG, B(0), 65535) == ERROR &&
          req(UNPLUG, UINT64_MAX & ~(2 * MB - 1), 1) == ERROR && req(STATE, B(100), 29) == ERROR && req(4, B(0), 1) == ERROR && req(65535, 0, 0) == ERROR,
          "addresses and counts outside the region, no such request");
    CHECK(!h_mapped, "nothing was mapped for them");
    CHECK(req(PLUG, B(0), 128) == ACK && PLUGGED == 256 * MB, "all of it");
    none();
    post(PLUG, B(0), 1, 23, 10); bell(); CHECK(mr(0x14, 1) & 0x40, "a short request: NEEDS_RESET"); drv();
    post(PLUG, B(0), 1, 24, 9); bell(); CHECK(mr(0x14, 1) & 0x40, "no room for the answer: NEEDS_RESET"); drv();
    /* the host has none: nothing changes, the size goes back */
    char why[300];
    h_avail = 300 * MB;
    CHECK(!vmem_ask(192 * MB, why, sizeof why) && strstr(why, "300 MB") && !ASKED, "growing refused... %s", why);
    ask(64); h_avail = 64ull << 30; ask(96); req(PLUG, B(0), 16);
    ask(160); h_avail = 100 * MB;
    CHECK(req(PLUG, B(16), 1) == BUSY && ASKED == 32 * MB && PLUGGED == 32 * MB, "no memory when the guest takes it: BUSY, 96 MB again");
    /* less than all of it: what fits, in steps of 128 MB */
    none(); h_avail = 64ull << 30; ask(320); h_avail = (256 + 200) * MB;
    CHECK(req(PLUG, B(0), 1) == BUSY && ASKED == 128 * MB && !PLUGGED, "200 MB for 256: BUSY, 128 MB offered (%llu)", (unsigned long long)(ASKED / MB));
    { VmemInfo p; vmem_info(&p); CHECK(p.refused, "the smaller offer is said"); }
    CHECK(req(PLUG, B(0), 64) == ACK && PLUGGED == 128 * MB, "and taken");
    none(); h_avail = 64ull << 30; ask(96); req(PLUG, B(0), 16);
    h_avail = 0; CHECK(!vmem_ask(160 * MB, why, sizeof why) && strstr(why, "does not say"), "a host that does not say: %s", why);
    h_avail = 64ull << 30; ask(160); h_plug_fail = 3;
    CHECK(req(PLUG, B(16), 8) == BUSY && PLUGGED == 32 * MB && h_mapped == 16 && ASKED == 32 * MB && !gpa_ptr(B(16), 1), "the fourth block refused: the first three go again");
    VmemInfo i; vmem_info(&i); CHECK(i.refused, "and it is said");
    h_plug_fail = -1; ask(64); h_unmap_fail = 1;
    CHECK(req(UNPLUG, B(0), 2) == ERROR && PLUGGED == 32 * MB && gpa_ptr(B(0), 4 * MB) && h_released && h_mapped == 16, "a mapping the hypervisor keeps: the blocks stay");
    h_unmap_fail = 0;
    /* a pointer someone keeps */
    gpa_pin(B(2) - 1, 2, 1);
    CHECK(req(UNPLUG, B(1), 1) == BUSY && req(UNPLUG, B(0), 3) == BUSY && req(UNPLUG_ALL, 0, 0) == BUSY && req(UNPLUG, B(3), 1) == ACK, "pinned blocks: BUSY");
    gpa_pin(B(2) - 1, 2, -1); gpa_pin(B(2) - 1, 2, -1); gpa_pin(0, 100, -1);
    CHECK(req(UNPLUG, B(1), 2) == ACK, "and not when it is dropped");
    none();
}

static void t_slices(void)
{
    ask(320); CHECK(req(PLUG, B(0), 128) == ACK && polls < 5, "quick: at once");
    ask(64); h_slow_ns = 400000;
    post(UNPLUG, B(0), 64, 24, 10); bell();
    CHECK(used() == useen && h_mapped > 100 && h_mapped < 128, "a slow host: the doorbell comes back in the middle (%u mapped)", h_mapped);
    CHECK(!gpa_ptr(B(63), 1) && gpa_ptr(B(64), 1), "but none of the blocks is RAM for vslop already");
    char why[300];
    CHECK(vmem_ask(100 * MB, why, sizeof why), "a size asked for meanwhile");
    ask(64);
    vmem_settle();
    CHECK(result() == ACK && h_mapped == 64, "settled: finished and answered");
    /* the driver resets in the middle: the work ends, no answer into its new ring */
    post(UNPLUG, B(64), 32, 24, 10); bell();
    drv();
    for (int k = 0; k < 1000; k++) vmem_poll();
    CHECK(!used() && h_mapped == 32 && PLUGGED == 64 * MB, "a driver reset: blocks gone, no answer (%u)", h_mapped);
    ask(320); post(PLUG, B(0), 64, 24, 10); bell();
    drv();
    for (int k = 0; k < 1000; k++) vmem_poll();
    CHECK(!used() && PLUGGED == (uint64_t)h_mapped * 2 * MB && h_mapped < 96, "the same while plugging: what is there is counted");
    post(PLUG, B(0), 64, 24, 10); post(UNPLUG_ALL, 0, 0, 24, 10); bell();
    for (int k = 0; k < 1000; k++) vmem_poll();
    CHECK(result() == ERROR && result() == ACK && !h_mapped, "two in the ring");
    h_slow_ns = 0;
    /* the queue itself in a block that leaves */
    ask(320); req(PLUG, B(0), 4);
    uint64_t d0 = D, a0 = A, u0 = U, q0 = Q, r0 = R;
    D = B(0); A = B(0) + 0x8000; U = B(1); Q = B(2); R = B(3);
    CHECK(drv(), "a ring in the memory added");
    CHECK(req(STATE, B(0), 1) == ACK && !state, "works");
    post(UNPLUG_ALL, 0, 0, 24, 10); bell();
    for (int k = 0; k < 100; k++) vmem_poll();
    CHECK(!h_mapped && !gpa_ptr(U, 1), "it takes its own ring away: gone, and vslop is not hurt");
    bell(); CHECK(mr(0x14, 1) & 0x40, "the next doorbell: NEEDS_RESET");
    D = d0; A = a0; U = u0; Q = q0; R = r0;
    CHECK(drv(), "again");
}

static void t_reset(void)
{
    ask(128); req(PLUG, B(5), 32);
    h_slow_ns = 400000; ask(64); post(UNPLUG, B(5), 30, 24, 10); bell();
    ask(128);
    h_mapped = 0; memset(h_map, 0, sizeof h_map);          /* the VM is destroyed first */
    int bad = h_bad;
    pci_reset(); pci_bios_place();
    h_bad = bad; h_mapped = 0; h_slow_ns = 0;             /* (the stub's unmap does not know there is no VM) */
    CHECK(!gpa_ptr(B(5), 1) && !gpa_ptr(B(36), 1), "a machine reset: no block is left");
    CHECK(drv() && !PLUGGED && ASKED == 64 * MB, "and the size asked for is still 128 MB");
}

static SnapBuf snap(void) { SnapBuf b = { 0 }; if (!snap_build(&b)) { fprintf(stderr, "snap_build: %s\n", snap_err); exit(2); } return b; }
static size_t find(const SnapBuf *b, uint32_t tag)   /* where the section starts, 0 none */
{
    for (size_t at = 20; at < b->n; ) {
        uint32_t t;
        uint64_t l;
        memcpy(&t, b->p + at, 4); memcpy(&l, b->p + at + 4, 8);
        if (t == tag) return at;
        at += 12 + (size_t)l;
    }
    return 0;
}
static void t_snapshot(void)
{
    none();
    ask(96);
    SnapBuf empty = snap();
    CHECK(find(&empty, SNAP_T_VMEM) && !find(&empty, SNAP_T_HRAM), "nothing added: no HRM0");
    req(PLUG, B(7), 3); req(PLUG, B(20), 2);
    memset(gpa_ptr(B(8), 100), 0x5A, 100); memset(gpa_ptr(B(21), 2 * MB), 0xC3, 2 * MB);
    SnapBuf b = snap();
    size_t hr = find(&b, SNAP_T_HRAM);
    CHECK(hr == 32 + ram_size && b.n > empty.n + 10 * MB, "HRM0 right after RAM0");
    CHECK(snap_apply(empty.p, empty.n) && !h_mapped && !PLUGGED && ASKED == 32 * MB, "the one before: no blocks (%s)", snap_err);
    ask(64);
    CHECK(req(STATE, B(0), 128) == ACK, "its driver works");
    ask(96); req(PLUG, B(8), 2); req(PLUG, B(40), 1);
    CHECK(snap_apply(b.p, b.n), "the other: %s", snap_err);
    CHECK(h_mapped == 5 && PLUGGED == 10 * MB && ASKED == 32 * MB && !gpa_ptr(B(40), 1) && gpa_ptr(B(7), 6 * MB) && gpa_ptr(B(20), 4 * MB), "exactly its blocks");
    uint8_t *x = gpa_ptr(B(21), 2 * MB);
    CHECK(gpa_ptr(B(8), 100)[99] == 0x5A && !gpa_ptr(B(8), 101)[100] && x[0] == 0xC3 && x[2 * MB - 1] == 0xC3, "with their contents");
    /* through a file, in pieces */
    ask(64); req(UNPLUG_ALL, 0, 0);
    /* damaged: refused, nothing changes */
    CHECK(req(STATE, B(0), 128) == ACK, "driver");
    h_avail = 100 * MB;
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "host has") && !h_mapped, "a host without the memory: %s", snap_err);
    h_avail = 64ull << 30;
    size_t vm0 = find(&b, SNAP_T_VMEM);
    static const struct { int hram; size_t off; uint8_t x; const char *what; } dmg[] = {
        { 1, 0, 1, "another base" }, { 1, 9, 1, "another size" }, { 1, 16, 1, "another block size" }, { 1, 20, 1, "another count" },
        { 1, 24, 1, "a block more in HRM0" }, { 0, 24, 1, "a block more in VMM0" }, { 0, 40, 1, "a size asked for that is no block" },
        { 0, 47, 0x80, "a size asked for beyond the region" }, { 1, (size_t)-1, 1, "HRM0's length" } };
    for (unsigned k = 0; k < sizeof dmg / sizeof dmg[0]; k++) {
        uint8_t *p = b.p + (dmg[k].hram ? hr : vm0) + 12 + dmg[k].off;
        if (dmg[k].off == (size_t)-1) p = b.p + hr + 4;
        *p ^= dmg[k].x;
        CHECK(!snap_apply(b.p, b.n) && !h_mapped, "%s: refused", dmg[k].what);
        *p ^= dmg[k].x;
    }
    /* HRM0 anywhere else, or twice */
    { uint32_t t = SNAP_T_HRAM, o; memcpy(&o, b.p + vm0, 4); memcpy(b.p + vm0, &t, 4); CHECK(!snap_apply(b.p, b.n), "HRM0 twice"); memcpy(b.p + vm0, &o, 4); }
    /* a VM without the device: said how to start it */
    GpaHot keep = gpa_hot; memset(&gpa_hot, 0, sizeof gpa_hot);
    CHECK(!snap_apply(b.p, b.n) && strstr(snap_err, "-mem-max"), "without -mem-max: %s", snap_err);
    SnapBuf none0 = { 0 }; snap_save_vmem(&none0); CHECK(!none0.n, "and its own snapshots have no section");
    gpa_hot = keep;
    CHECK(snap_apply(b.p, b.n) && h_mapped == 5, "whole again: %s", snap_err);
    /* a snapshot taken without it: the device as at power-on */
    snap_vmem_absent();
    CHECK(!h_mapped && !(mr(0x14, 1) & 4), "absent: reset, no blocks");
    drv();
    free(b.p); free(empty.p);
    /* the renderer's pins and virtio-nvme's rings ask gpa_snap_ok() */
    vmem_snap_begin(); gpa_hot.snap[3] = 1;
    CHECK(gpa_snap_ok(B(3), 2 * MB) && !gpa_snap_ok(B(3), 2 * MB + 1) && !gpa_ptr(B(3), 1) && gpa_snap_ok(0, 1), "addresses against the snapshot's blocks");
    vmem_snap_end(); CHECK(!gpa_snap_ok(B(3), 1), "only while it is loaded");
}

static uint32_t rs = 12345;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs; }
static void t_random(void)
{
    none();
    static uint8_t m[128];
    uint32_t cnt = 0, asked = 0;
    for (int k = 0; k < 300000; k++) {
        if (rnd() % 16 == 0) { asked = rnd() % 129; ask(64 + 2 * asked); }
        uint16_t t = (uint16_t)(rnd() % 64 ? rnd() % 2 : rnd() % 5), n = (uint16_t)(rnd() % 8 ? 1 + rnd() % 6 : rnd() % 200);
        uint32_t i = rnd() % 131, on = 0;
        uint64_t a = B(i) + (rnd() % 64 ? 0 : rnd());
        int in = !((a - gpa_hot.base) & (2 * MB - 1)) && n && (i = (uint32_t)((a - gpa_hot.base) / (2 * MB))) < 128 && n <= 128 - i, want;
        for (uint32_t j = 0; in && j < n; j++) on += m[i + j];
        if (t == UNPLUG_ALL) { want = ACK; memset(m, 0, sizeof m); cnt = 0; }
        else if (t > 3 || !in) want = ERROR;
        else if (t == STATE) want = ACK;
        else if (t == PLUG) {
            want = on ? ERROR : cnt + n > asked ? NACK : ACK;
            if (want == ACK) { memset(m + i, 1, n); cnt += n; }
        } else { want = on == n ? ACK : ERROR; if (want == ACK) { memset(m + i, 0, n); cnt -= n; } }
        int r = req(t, a, n);
        if (r != want || cnt != h_mapped || PLUGGED != cnt * 2 * MB) { CHECK(0, "round %d: request %u at block %u x %u: %d, expected %d (%u mapped, model %u)", k, t, i, n, r, want, h_mapped, cnt); return; }
        uint32_t c = rnd() % 128;
        if ((gpa_ptr(B(c) + rnd() % (2 * MB), 1) != NULL) != m[c] || h_map[c] != m[c]) { CHECK(0, "round %d: block %u", k, c); return; }
    }
    CHECK(h_most <= 128, "never more than the maximum");
    none();
}

static void t_srat(void)
{
    g_apic = 1; acpi_build();
    const uint8_t *s = NULL;
    for (uint32_t i = 0; i + 36 < acpi_next; i += 4) if (!memcmp(acpi_buf + i, "SRAT", 4)) s = acpi_buf + i;
    CHECK(s != NULL, "an SRAT");
    if (!s) return;
    uint32_t n; memcpy(&n, s + 4, 4);
    int cpus = 0, mems = 0, hot = 0;
    for (uint32_t i = 48; i < n; i += s[i + 1]) {
        if (s[i] == 0) cpus++;
        if (s[i] != 1) continue;
        uint64_t b, l; uint32_t f;
        memcpy(&b, s + i + 8, 8); memcpy(&l, s + i + 16, 8); memcpy(&f, s + i + 28, 4);
        mems++;
        if (f == 3) hot += b == gpa_hot.base && l == gpa_hot.size;
        else CHECK(f == 1 && !b && l == ram_size, "the RAM");
    }
    CHECK(cpus == g_ncpu && mems == 2 && hot == 1, "every CPU, the RAM and the region");
    uint64_t z = gpa_hot.size; gpa_hot.size = 0; acpi_build(); s = NULL;
    for (uint32_t i = 0; i + 36 < acpi_next; i += 4) if (!memcmp(acpi_buf + i, "SRAT", 4)) s = acpi_buf + i;
    CHECK(!s, "none without -mem-max"); gpa_hot.size = z;
}

static void opt(uint64_t max, uint64_t now, uint64_t wmax, uint64_t wnow)
{
    g_mem_max = max * MB; g_mem_now = now * MB; vmem_options();
    CHECK(g_mem_max == wmax * MB && g_mem_now == wnow * MB, "-mem-max %llu -mem-now %llu: %llu %llu", (unsigned long long)max, (unsigned long long)now,
          (unsigned long long)(g_mem_max >> 20), (unsigned long long)(g_mem_now >> 20));
}
static void t_options(void)
{
    uint64_t m = g_mem_max, n = g_mem_now;
    opt(0, 0, 0, 0); opt(0, 100, 0, 0); opt(64, 0, 0, 0); opt(191, 100, 0, 0); opt(192, 0, 192, 0); opt(400, 100, 320, 100);
    opt(320, 32, 320, 64); opt(320, 999, 320, 320); opt(64 + 2048 + 128, 0, 64 + 2048 + 128, 0); opt(16777216, 0, 64 + 16777216 - 16384, 0);
    g_mem_max = m; g_mem_now = n;
    char o[200];
    static const struct { const char *in, *out; } c[] = {
        { "m = 64\nmem-now = 5\n# mem-now = 7\nusb\n", "m = 64\nmem-now = 96\n# mem-now = 7\nusb\n" },
        { "m = 64\r\n-MEM-NOW 5\r\nusb\r\n", "m = 64\r\nmem-now = 96\r\nusb\r\n" },
        { "mem-now = 5\nmem-now = 6", "mem-now = 96\n" },
        { "\xEF\xBB\xBFmem-now = 5\n", "\xEF\xBB\xBFmem-now = 96\n" },
        { "m = 64", "m = 64\nmem-now = 96\n" }, { "", "mem-now = 96\n" } };
    for (unsigned k = 0; k < sizeof c / sizeof c[0]; k++) {
        size_t l = 0;
        CHECK(cfg_key_edit(c[k].in, strlen(c[k].in), "mem-now", "96", o, sizeof o, &l) && l == strlen(c[k].out) && !memcmp(o, c[k].out, l), "vm.cfg %u: %.*s", k, (int)l, o);
    }
    size_t l;
    CHECK(!cfg_key_edit("m = 64\n", 7, "mem-now", "96", o, 19, &l) && !cfg_key_edit("m \x01\n", 4, "mem-now", "96", o, sizeof o, &l), "no room, damaged: 0");
}

static const char *ctl(const char *cmd)
{
    static char m[1200];
    if (!cmd) ctl_memory_line(m, sizeof m);
    else ctl_memory_set(cmd, m, sizeof m);
    return m;
}
static void t_control(void)
{
    none();
    CHECK(!strcmp(ctl(NULL), "start=64 now=64 asked=64 max=320 step=2 driver=running"), "%s", ctl(NULL));
    CHECK(strstr(ctl("63"), "memory set: 64 MB is what the VM starts with"), "%s", ctl("63"));
    CHECK(strstr(ctl("321"), "the maximum is 320 MB"), "%s", ctl("321"));
    CHECK(strstr(ctl("x"), "SIZE is") && strstr(ctl("-5"), "SIZE is") && strstr(ctl("99999999999999999999"), "SIZE is"), "no numbers");
    CHECK(!strcmp(ctl("127"), "memory: 128 MB asked for (was 64 MB), 64 MB now; the guest changes it as it can"), "%s", ctl("127"));
    req(PLUG, B(0), 8);
    CHECK(!strcmp(ctl(NULL), "start=64 now=80 asked=128 max=320 step=2 driver=running"), "%s", ctl(NULL));
    h_avail = 1; CHECK(strstr(ctl("320"), "the host has 0 MB of memory free") && ASKED == 64 * MB, "%s", ctl("320")); h_avail = 64ull << 30;
    mw(0x14, 1, 0);
    CHECK(strstr(ctl(NULL), "now=80 asked=128 max=320 step=2 driver=none fixed: no driver"), "%s", ctl(NULL));
    CHECK(strstr(ctl("64"), "it changes when one does"), "%s", ctl("64"));
    uint64_t z = gpa_hot.size; gpa_hot.size = 0;
    CHECK(!strcmp(ctl(NULL), "start=64 now=64 asked=64 max=64 step=0 driver=none fixed: the VM was started without a maximum (-mem-max; Settings, System)"), "%s", ctl(NULL));
    CHECK(strstr(ctl("100"), "without a maximum"), "%s", ctl("100"));
    gpa_hot.size = z;
}

int main(void)
{
    ram_size = 64u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 0;
    vmem_plat = &plat;
    g_mem_max = 320 * MB;
    vmem_options();
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    static void (*const t[])(void) = { t_basic, t_errors, t_slices, t_reset, t_snapshot, t_random, t_srat, t_options, t_control };
    for (unsigned k = 0; k < sizeof t / sizeof t[0]; k++) { int b = fails; t[k](); if (fails != b) fprintf(stderr, "  (part %u)\n", k); }
    CHECK(!h_bad, "the platform was asked for %d things it should not be", h_bad);
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
