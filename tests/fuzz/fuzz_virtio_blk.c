// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * fuzz_virtio_blk.c - libFuzzer harness for virtio-blk (-hd-bus virtio:
 * src/dev/dev_virtio_blk.c on src/dev/dev_virtio.c), on the machine model
 * with no hypervisor (tests/control_stub.h) and an 8 MB disk in a memfd
 * (real file calls: hole punching included).
 *
 * Each input starts from a device reset and set-up (every feature), then
 * runs operations:
 *
 *   0  a request: u8 type (IN, OUT, FLUSH, GET_ID, DISCARD, WRITE_ZEROES or
 *      a raw u32), u64 sector (half the time reduced into the disk), 1-6
 *      data segments of fuzzed lengths (whole sectors more often than
 *      not), header and data in one descriptor or not
 *   1  raw descriptor chain: u8 count (1-6), 16 bytes each
 *   2  discard/write-zeroes ranges into the data buffer: u8 count, 16 bytes each
 *   3  BAR0 write: u16 offset, u8 size, u64 value;  4  BAR0 read
 *   5  PCI configuration write: u8 offset, u8 size, u32 value
 *   6  device reset and set-up again (u32 features from the input)
 *   7  vblk_poll()
 *   8  the host drive: u8 - full on/off, a retry, resume
 *   9  write the ring's event words (used_event, avail flags)
 */
#define STUB_OWN_FILES
#include "../control_stub.h"
#include <sys/mman.h>
#include <unistd.h>
#include <sys/stat.h>

static int pw_full;
int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; *ro = 0; return 0; }
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return pread(f, buf, n, (off_t)off) == (ssize_t)n; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    if (pw_full) { stub_ioerr = HOST_IO_FULL; return 0; }
    return pwrite(f, buf, n, (off_t)off) == (ssize_t)n;
}
void host_close(HostFile f) { (void)f; }
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }

#define QN 256u
#define DSZ (8u << 20)
static const uint64_t QD = 0x100000, QA = 0x108000, QU = 0x10C000, HDRS = 0x200000, BUF = 0x400000;
static uint64_t bar;
static uint16_t aidx, dslot;

static uint64_t mr(uint32_t off, int sz) { return mmio_read(bar + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(bar + off, sz, v); }
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)VBLK_SLOT << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)VBLK_SLOT << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void setup(uint64_t feat)
{
    cfg_wr(4, 2, 7);
    bar = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    mw(0x14, 1, 0); mw(0x14, 1, 3);
    mw(0x08, 4, 0); mw(0x0C, 4, (uint32_t)feat); mw(0x08, 4, 1); mw(0x0C, 4, (uint32_t)(feat >> 32));
    mw(0x14, 1, 0x0B);
    mw(0x16, 2, 0); mw(0x18, 2, QN); mw(0x1A, 2, 0);
    mw(0x20, 8, QD); mw(0x28, 8, QA); mw(0x30, 8, QU);
    static uint8_t z[0x1000];
    gpa_write(QA, z, 4 + 2 * QN + 2); gpa_write(QU, z, 4 + 8 * QN + 2);
    mw(0x1C, 2, 1);
    aidx = 0; dslot = 0;
    mw(0x14, 1, 0x0F);
}
static void post(const uint64_t *a, const uint32_t *l, const uint16_t *fl, int n)
{
    uint16_t head = dslot;
    for (int i = 0; i < n; i++) {
        uint8_t e[16];
        uint16_t d = (uint16_t)((dslot + i) % QN), f = (uint16_t)(fl[i] | (i + 1 < n ? 1 : 0)), nx = (uint16_t)((dslot + i + 1) % QN);
        memcpy(e, &a[i], 8); memcpy(e + 8, &l[i], 4); memcpy(e + 12, &f, 2); memcpy(e + 14, &nx, 2);
        gpa_write(QD + 16u * d, e, 16);
    }
    dslot = (uint16_t)((dslot + n) % QN);
    gpa_write(QA + 4 + 2u * (aidx % QN), &head, 2);
    aidx++;
    gpa_write(QA + 2, &aidx, 2);
    mw(0x1800, 2, 0);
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
    const uint64_t ALL = VBLK_F_SIZE_MAX | VBLK_F_SEG_MAX | VBLK_F_BLK_SIZE | VBLK_F_TOPOLOGY | VBLK_F_FLUSH |
                         VBLK_F_DISCARD | VBLK_F_WRITE_ZEROES | VIRTIO_F_RING_EVENT_IDX | VIRTIO_F_VERSION_1;
    if (!inited) {
        ram_size = 32u << 20; ram_high = 0;
        ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
        int fd = memfd_create("vblk", 0);
        if (fd < 0 || ftruncate(fd, DSZ)) abort();
        memset(&hd, 0, sizeof hd);
        hd.h = fd; hd.nsec = DSZ / 512; hd.ssz = 512; hd.present = 1;
        hd.path = (char *)"(fuzz disk)";
        hd_geom(&hd);
        g_ahci = 0; g_hd_bus = HD_BUS_VIRTIO;
        g_disk_reserve = 0;
        legacy_devices_register();
        pci_reset();
        pci_bios_place();
        inited = 1;
    }
    pw_full = 0;
    if (disk_hold) { disk_guard_resume(); disk_guard_park(); }
    setup(ALL);
    p = data; end = data + size;
    for (int ops = 0; more(1) && ops < 100; ops++) {
        switch (g8() % 10) {
        case 0: {
            static const uint32_t types[6] = { 0, 1, 4, 8, 11, 13 };
            uint8_t t = g8();
            uint32_t type = t < 240 ? types[t % 6] : g32();
            uint64_t sec = g64();
            if (g8() & 1) sec %= DSZ / 512;
            uint8_t h[16] = { 0 };
            memcpy(h, &type, 4); memcpy(h + 8, &sec, 8);
            int nd = g8() % 7, w = type == 0 || type == 8, joined = g8() & 1, n = 0;
            uint64_t a[10]; uint32_t l[10]; uint16_t f[10];
            uint64_t at = BUF;
            if (joined) gpa_write(BUF, h, 16); else gpa_write(HDRS, h, 16);
            a[n] = joined ? BUF : HDRS; l[n] = 16; f[n] = 0;
            if (joined) { at += 16; }
            n++;
            for (int i = 0; i < nd; i++) {
                uint32_t len = g16();
                len = (g8() & 3) ? (len % 64 + 1) * 512 : len % 70000;
                if (joined && i == 0 && !w) { l[0] += len; at += len; continue; }
                a[n] = at; l[n] = len; f[n] = (uint16_t)(w ? 2 : 0); at += len; n++;
            }
            a[n] = HDRS + 0x100; l[n] = 1 + (g8() & 1) * 31; f[n] = 2; n++;
            post(a, l, f, n);
            break; }
        case 1: {
            int n = 1 + g8() % 6;
            uint64_t a[6]; uint32_t l[6]; uint16_t f[6];
            for (int i = 0; i < n; i++) { a[i] = g64() & 0x3FFFFFF; l[i] = g32() & 0x1FFFF; f[i] = g16() & 0xFE; }
            post(a, l, f, n);
            break; }
        case 2: {
            int n = g8() % 70;
            for (int i = 0; i < n; i++) {
                uint8_t r[16];
                uint64_t sec = g64(); uint32_t cnt = g32(), fl = g8() & 3;
                if (g8() & 1) { sec %= DSZ / 512; cnt %= 4096; }
                memcpy(r, &sec, 8); memcpy(r + 8, &cnt, 4); memcpy(r + 12, &fl, 4);
                gpa_write(BUF + 16u + 16u * (uint32_t)i, r, 16);
            }
            break; }
        case 3: { uint16_t o = g16() & 0x3FFF; uint8_t s = (uint8_t)(1 << (g8() & 3)); mw(o, s, g64()); break; }
        case 4: { uint16_t o = g16() & 0x3FFF; (void)mr(o, 1 << (g8() & 3)); break; }
        case 5: { uint8_t o = g8(); uint8_t s = (uint8_t)(1 << (g8() % 3)); cfg_wr(o, s, g32()); break; }
        case 6: { uint32_t m = g32(); setup((m & 1) ? ALL : (ALL & ((uint64_t)m | 0xFFFFFFFF00000000ull))); break; }
        case 7: vblk_poll(); break;
        case 8: {
            uint8_t x = g8() % 4;
            if (x == 0) pw_full = 1;
            else if (x == 1) pw_full = 0;
            else if (x == 2) disk_guard_park();
            else disk_guard_resume(), disk_guard_park();
            break; }
        default: {
            uint16_t v = g16();
            if (g8() & 1) gpa_write(QA + 4 + 2 * QN, &v, 2); else gpa_write(QA, &v, 2);
            break; }
        }
    }
    pw_full = 0;
    if (disk_hold) { disk_guard_resume(); disk_guard_park(); }
    pci_reset();
    pci_bios_place();
    return 0;
}
