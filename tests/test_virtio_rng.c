// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_virtio_rng.c - virtio-rng (src/dev/dev_virtio_rng.c, -rng) driven
 * like Linux's virtio_rng driver, with no hypervisor: PCI identity, queue
 * set-up, buffers filled from host_random() (the stub's 0xA5 bytes), the
 * per-buffer cap, the per-doorbell budget and the rate limit continued
 * from the poll as the (stub) clock moves, a failing random source (the
 * request waits, no bytes given), a snapshot round trip and the refusals.
 * Then hostile use: read-only and empty buffers, a looping chain, a ring
 * index far ahead, more buffers than the queue holds. tests/test_virtio_rng.sh
 * runs it under ASan and UBSan.
 */
#include <stdint.h>
#include "control_stub.h"

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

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
static void g_put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g_get(uint64_t a, void *p, size_t n) { if (!gpa_read(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g16(uint64_t a, uint16_t v) { g_put(a, &v, 2); }
static uint16_t r16(uint64_t a) { uint16_t v; g_get(a, &v, 2); return v; }

#define QN 64u
static uint64_t bar;
static const uint64_t DESC = 0x100000, AVAIL = 0x108000, USED = 0x10C000, BUF = 0x200000;   /* BUF: 64 x 64 KB */
static uint16_t aidx, useen;
static uint64_t mr(uint32_t off, int sz) { return mmio_read(bar + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(bar + off, sz, v); }
static uint8_t status(void) { return (uint8_t)mr(0x14, 1); }

static void desc(uint16_t i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next)
{
    uint8_t e[16];
    memcpy(e, &addr, 8); memcpy(e + 8, &len, 4); memcpy(e + 12, &flags, 2); memcpy(e + 14, &next, 2);
    g_put(DESC + 16u * i, e, 16);
}
static void avail_add(uint16_t head)
{
    g16(AVAIL + 4 + 2u * (aidx % QN), head);
    aidx++;
    g16(AVAIL + 2, aidx);
}
static void qkick(void) { mw(0x1800, 2, 0); }
static uint16_t used_idx(void) { return r16(USED + 2); }
static void used_el(uint16_t i, uint32_t *id, uint32_t *len)
{
    uint8_t e[8];
    g_get(USED + 4 + 8u * (i % QN), e, 8);
    memcpy(id, e, 4); memcpy(len, e + 4, 4);
}
static int drv_setup(uint16_t qsize)
{
    mw(0x14, 1, 0);
    mw(0x14, 1, 1); mw(0x14, 1, 3);
    mw(0x08, 4, 1); mw(0x0C, 4, 1);   /* VERSION_1 */
    mw(0x08, 4, 0); mw(0x0C, 4, 0);
    mw(0x14, 1, 0x0B);
    if (!(status() & 8)) return 0;
    mw(0x16, 2, 0);
    mw(0x18, 2, qsize);
    mw(0x1A, 2, 0);
    mw(0x20, 8, DESC); mw(0x28, 8, AVAIL); mw(0x30, 8, USED);
    static uint8_t z[0x1000];
    g_put(AVAIL, z, 4 + 2 * QN + 2); g_put(USED, z, 4 + 8 * QN + 2);
    mw(0x1C, 2, 1);
    aidx = useen = 0;
    mw(0x14, 1, 0x0F);
    return status() == 0x0F;
}
/* n device-writable buffers of len bytes each, then one doorbell */
static void post(int n, uint32_t len)
{
    for (int k = 0; k < n; k++) {
        uint16_t i = (uint16_t)(aidx % QN);
        desc(i, BUF + 0x10000u * i, len, 2, 0);
        avail_add(i);
    }
    qkick();
}
/* Buffers handed back since the last call: count, bytes in *bytes; every
 * byte given must be the stub's 0xA5 */
static int taken(uint64_t *bytes, int *bad)
{
    int n = 0;
    *bytes = 0;
    static uint8_t b[0x10000];
    while (useen != used_idx()) {
        uint32_t id, len;
        used_el(useen++, &id, &len);
        if (len > sizeof b) { (*bad)++; continue; }
        g_get(BUF + 0x10000u * (id % QN), b, len);
        for (uint32_t k = 0; k < len; k++) if (b[k] != 0xA5) { (*bad)++; break; }
        *bytes += len;
        n++;
    }
    return n;
}
static void clear_bufs(void) { static uint8_t z[0x10000]; for (uint32_t i = 0; i < QN; i++) g_put(BUF + 0x10000u * i, z, sizeof z); }

static void test_pci(void)
{
    int s = VRNG_SLOT;
    CHECK(cfg_rd(s, 0, 2) == 0x1AF4 && cfg_rd(s, 2, 2) == 0x1044, "1AF4:1044 at 00:%02X.0 (got %04X:%04X)", s, cfg_rd(s, 0, 2), cfg_rd(s, 2, 2));
    CHECK((cfg_rd(s, 8, 4) >> 8) == 0xFF0000, "class: other (got %06X)", cfg_rd(s, 8, 4) >> 8);
    CHECK(cfg_rd(s, 8, 1) == 1, "revision 1 (modern)");
    CHECK(cfg_rd(s, 0x2C, 2) == 0x1AF4 && cfg_rd(s, 0x2E, 2) == 0x1100, "subsystem 1AF4:1100");
    CHECK(cfg_rd(s, 0x3D, 1) == 1, "interrupt pin A");
    cfg_wr(s, 4, 2, 6);
    bar = (uint64_t)(cfg_rd(s, 0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(s, 0x14, 4) << 32;
    CHECK(bar != 0, "BAR0 placed");
    mw(0x00, 4, 0);
    CHECK(mr(0x04, 4) == 0, "no device features (low)");
    mw(0x00, 4, 1);
    CHECK(mr(0x04, 4) == 1, "VERSION_1 only");
    mw(0x16, 2, 0);
    CHECK(mr(0x18, 2) == VRNG_QSIZE, "request queue size %u", VRNG_QSIZE);
    mw(0x16, 2, 1);
    CHECK(mr(0x18, 2) == 0, "no queue 1");
}

static void test_requests(void)
{
    uint64_t by; int bad = 0;
    CHECK(drv_setup(QN), "driver set-up");
    clear_bufs();
    post(4, 32);
    CHECK(taken(&by, &bad) == 4 && by == 128 && !bad, "four 32-byte requests filled (%llu bytes, %d bad)", (unsigned long long)by, bad);
    post(1, 0x10000);
    CHECK(taken(&by, &bad) == 1 && by == VRNG_REQ_MAX && !bad, "a 64 KB buffer gets %u bytes (got %llu)", VRNG_REQ_MAX, (unsigned long long)by);
    /* the per-doorbell budget and the bucket: 64 KB at most, the rest waits */
    stub_now += 2000000000ull;                       /* a full bucket */
    vrng_poll();
    post(32, VRNG_REQ_MAX);
    int n = taken(&by, &bad);
    CHECK(by <= VRNG_KICK_BYTES && n == (int)(VRNG_KICK_BYTES / VRNG_REQ_MAX) && !bad,
          "one doorbell: %d buffers, %llu bytes (at most %u)", n, (unsigned long long)by, VRNG_KICK_BYTES);
    vrng_poll();
    CHECK(taken(&by, &bad) == 0 || by < 4096, "the bucket is empty: the poll gives (almost) nothing (%llu)", (unsigned long long)by);
    char st[200]; vrng_stat(st, sizeof st);
    CHECK(strstr(st, "waiting") != NULL, "stat says requests wait: %s", st);
    /* the clock moves 50 ms: about 52 KB more, from the poll alone */
    stub_now += 50000000ull;
    vrng_poll();
    n = taken(&by, &bad);
    CHECK(by >= 48000 && by <= 56000 && !bad, "50 ms later the poll gives %llu bytes in %d buffers (about 52 KB)", (unsigned long long)by, n);
    /* one simulated second: no more than the rate plus the bucket */
    uint64_t total = 0;
    for (int k = 0; k < 100; k++) {
        stub_now += 10000000ull;                     /* 10 ms */
        post(4, VRNG_REQ_MAX);
        vrng_poll();
        taken(&by, &bad);
        total += by;
    }
    CHECK(total <= VRNG_RATE + VRNG_BURST + 2 * VRNG_REQ_MAX && total >= VRNG_RATE / 2 && !bad,
          "one second of requests: %llu bytes (rate %u/s)", (unsigned long long)total, VRNG_RATE);
    stub_now += 2000000000ull;
    for (int k = 0; k < 8; k++) { vrng_poll(); taken(&by, &bad); stub_now += 100000000ull; }
    CHECK(used_idx() == aidx, "every request answered in the end (%u of %u)", used_idx(), aidx);
}

static void test_random_fails(void)
{
    uint64_t by; int bad = 0;
    stub_now += 2000000000ull;
    stub_random_fail = 1;
    post(2, 64);
    CHECK(taken(&by, &bad) == 0 && used_idx() != aidx, "the source failed: no buffer handed back, no bytes given");
    vrng_poll();
    CHECK(taken(&by, &bad) == 0, "and not from the poll either");
    char st[200]; vrng_stat(st, sizeof st);
    CHECK(strstr(st, "failed") != NULL, "stat says so: %s", st);
    stub_random_fail = 0;
    vrng_poll();
    CHECK(taken(&by, &bad) == 2 && by == 128 && !bad, "the source back: the waiting requests are filled (%llu)", (unsigned long long)by);
}

static void test_snapshot(void)
{
    uint64_t by; int bad = 0;
    SnapBuf b = { 0 };
    snap_save_vrng(&b);
    CHECK(b.n > 16, "section written (%zu bytes)", b.n);
    SnapRd r = { b.p + 12, b.n - 12, 0, 0 };
    CHECK(snap_load_vrng(&r, 0) && !r.bad, "parses");
    mw(0x14, 1, 0);
    CHECK(status() == 0, "reset before the load");
    SnapRd r2 = { b.p + 12, b.n - 12, 0, 0 };
    CHECK(snap_load_vrng(&r2, 1), "loads");
    CHECK(status() == 0x0F, "the driver's state is back");
    post(1, 16);
    CHECK(taken(&by, &bad) == 1 && by == 16 && !bad, "and requests work after it");
    for (size_t cut = 0; cut + 12 < b.n; cut += 7) {
        SnapRd t = { b.p + 12, cut, 0, 0 };
        CHECK(!snap_load_vrng(&t, 0), "cut at %zu refused", cut);
    }
    g_rng = 0;
    SnapRd r3 = { b.p + 12, b.n - 12, 0, 0 };
    CHECK(!snap_load_vrng(&r3, 0) && strstr(snap_err, "-rng on"), "refused by a machine with -rng off: %s", snap_err);
    CHECK(snap_vrng_needed() == NULL, "a snapshot without the section suits -rng off");
    g_rng = 1;
    CHECK(snap_vrng_needed() == NULL, "and -rng on (an older vslop's: the device as at power-on)");
    uint8_t off0[1] = { 0 }, bad2[1] = { 2 };
    SnapRd r4 = { off0, 1, 0, 0 }, r5 = { bad2, 1, 0, 0 };
    CHECK(snap_load_vrng(&r4, 0) && !snap_vrng_had_state(), "a -rng off section loads with -rng on, holding no state");
    CHECK(!snap_load_vrng(&r5, 0), "a presence byte of 2: refused");
    mw(0x14, 1, 0x0F);
    snap_vrng_absent();
    CHECK(status() == 0, "snap_vrng_absent(): the device reset");
    CHECK(drv_setup(QN), "set up again");
    free(b.p);
}

static void test_hostile(void)
{
    uint64_t by; int bad = 0;
    stub_now += 2000000000ull;
    /* read-only and empty buffers: back with 0 bytes, nothing written */
    uint16_t i = (uint16_t)(aidx % QN);
    desc(i, BUF, 64, 0, 0); avail_add(i);
    i = (uint16_t)(aidx % QN);
    desc(i, BUF, 0, 2, 0); avail_add(i);
    clear_bufs();
    qkick();
    uint16_t before = useen;
    taken(&by, &bad);
    CHECK(useen == (uint16_t)(before + 2) && by == 0, "read-only and empty buffers handed back with 0 bytes");
    uint8_t z; g_get(BUF, &z, 1);
    CHECK(z == 0, "the read-only buffer was not written");
    /* a chain that loops: DEVICE_NEEDS_RESET, nothing else */
    i = (uint16_t)(aidx % QN);
    desc(i, BUF, 16, 2 | 1, i); avail_add(i);
    qkick();
    CHECK(status() & 0x40, "a looping chain: DEVICE_NEEDS_RESET");
    post(1, 16);
    CHECK(taken(&by, &bad) == 0, "no more work until the driver resets it");
    /* an available index far ahead */
    CHECK(drv_setup(QN), "set up again");
    g16(AVAIL + 2, 1000);
    qkick();
    CHECK(status() & 0x40, "an available index more than the queue ahead: DEVICE_NEEDS_RESET");
    /* a queue size that is not a power of two: refused when the queue is enabled */
    mw(0x14, 1, 0);
    mw(0x14, 1, 1); mw(0x14, 1, 3);
    mw(0x08, 4, 1); mw(0x0C, 4, 1); mw(0x14, 1, 0x0B);
    mw(0x16, 2, 0);
    mw(0x18, 2, 48);
    mw(0x20, 8, DESC); mw(0x28, 8, AVAIL); mw(0x30, 8, USED);
    mw(0x1C, 2, 1);
    CHECK(status() & 0x40, "queue size 48: DEVICE_NEEDS_RESET");
    /* the full queue, every buffer 64 KB, one doorbell: the budget holds */
    CHECK(drv_setup(QN), "set up again");
    stub_now += 2000000000ull;
    vrng_poll();
    post(QN, 0x10000);
    taken(&by, &bad);
    CHECK(by <= VRNG_KICK_BYTES && !bad, "64 buffers of 64 KB on one doorbell: %llu bytes", (unsigned long long)by);
    mw(0x14, 1, 0);
}

static void test_option(void)
{
    char a0[] = "vslop", a1[] = "-rng", a2[] = "off", a3[] = "on", a4[] = "-fda";
    char *v1[] = { a0, a1, a2, NULL }, *v2[] = { a0, a1, a3, NULL }, *v3[] = { a0, a1, a4, NULL };
    int i = 1;
    CHECK(rng_option(3, v1, &i) && i == 2 && g_rng == 0, "-rng off");
    i = 1;
    CHECK(rng_option(3, v2, &i) && i == 2 && g_rng == 1, "-rng on");
    g_rng = 0; i = 1;
    CHECK(rng_option(3, v3, &i) && i == 1 && g_rng == 1, "-rng alone (the next word is not its value)");
}

int main(void)
{
    ram_size = 64u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 0;
    CHECK(g_rng == 1, "on by default");
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    fprintf(stderr, "-- pci\n");      test_pci();
    fprintf(stderr, "-- requests\n"); test_requests();
    fprintf(stderr, "-- random\n");   test_random_fails();
    fprintf(stderr, "-- snapshot\n"); test_snapshot();
    fprintf(stderr, "-- hostile\n");  test_hostile();
    fprintf(stderr, "-- option\n");   test_option();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
