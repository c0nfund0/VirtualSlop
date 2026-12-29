// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_nvme.c - libFuzzer harness for the NVMe controller (-hd-bus nvme:
 * src/dev/dev_nvme.c), on the machine model with no hypervisor
 * (tests/control_stub.h) and an 8 MB disk in a memfd (real file calls:
 * hole punching included).
 *
 * Each input starts from a controller reset and set-up (admin queues, I/O
 * queue pairs 1 (64 entries) and 2 (4 entries, so its completion queue
 * fills)), then runs operations:
 *
 *   0  an NVM command: u8 queue (1 or 2), u8 opcode (Flush, Write, Read,
 *      Write Zeroes, Dataset Management or a raw byte), u8 nsid choice,
 *      u64 LBA (half the time reduced into the disk), u16 NLB, u8 PRP
 *      shape (in one page, two pages, a list at a fuzzed offset, raw
 *      u64s), u32 CDW10/11/12 extras
 *   1  an admin command: u8 opcode (one of those offered or raw), u32
 *      CDW10, CDW11, CDW12, u8 PRP shape as above
 *   2  bytes into the PRP list pages: u16 offset, u8 count, u64 each
 *   3  BAR0 write: u16 offset, u8 size, u64 value;  4  BAR0 read
 *   5  PCI configuration write: u8 offset, u8 size, u32 value
 *   6  controller reset and set-up again
 *   7  nvme_poll()
 *   8  the host drive: u8 - full on/off, a retry, resume
 *   9  a raw doorbell: u8 index, u32 value
 *  10  the snapshot section saved, u16 offset and u8 value changed in it,
 *      loaded (applied when it passes the checks), and run on
 *  11  shadow doorbells: u8 even - Doorbell Buffer Config with two good
 *      pages; odd - u8 index, u32 value written into the shadow page
 *      (no ring)
 * While shadow doorbells are on, every tail and head the harness rings is
 * written to the shadow page first, as a driver does.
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

#define DSZ (8u << 20)
static const uint64_t ASQ = 0x100000, ACQ = 0x102000, SQ1 = 0x110000, CQ1 = 0x112000, SQ2 = 0x113000, CQ2 = 0x114000;
static const uint64_t PRPL = 0x120000, DATA = 0x400000, SHB = 0x130000, EIB = 0x131000;
static const uint32_t QN[3] = { 16, 64, 4 };
static uint64_t bar;
static uint32_t tail[3];
static uint16_t cid;

static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(bar + off, sz, v); }
static uint64_t mr(uint32_t off, int sz) { return mmio_read(bar + off, sz); }
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)NVME_SLOT << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)NVME_SLOT << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void put32(uint8_t *c, int dw, uint32_t v) { memcpy(c + 4 * dw, &v, 4); }
static void submit(int q, uint8_t *c)
{
    uint64_t base = q == 0 ? ASQ : q == 1 ? SQ1 : SQ2;
    cid++;
    memcpy(c + 2, &cid, 2);
    gpa_write(base + 64u * tail[q], c, 64);
    tail[q] = (tail[q] + 1) % QN[q];
    if (nv.dbs) gpa_write(nv.dbs + 8u * (uint32_t)q, &tail[q], 4);
    mw(0x1000 + 8u * (uint32_t)q, 4, tail[q]);
}
/* consume every completion: the CQ head doorbells at the device's tails */
static void reap_all(void)
{
    for (int q = 0; q < 3; q++)
        if (nv.cq[q].on) {
            uint32_t t = nv.cq[q].tail;
            if (nv.dbs) gpa_write(nv.dbs + 8u * (uint32_t)q + 4, &t, 4);
            mw(0x1000 + 8u * (uint32_t)q + 4, 4, t);
        }
}
static void setup(void)
{
    cfg_wr(4, 2, 6);
    bar = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    static uint8_t z[0x8000];
    gpa_write(ACQ, z, 0x1000); gpa_write(CQ1, z, 0x1000); gpa_write(CQ2, z, 0x1000);
    memset(tail, 0, sizeof tail);
    mw(0x14, 4, 0);
    mw(0x24, 4, (QN[0] - 1) | (QN[0] - 1) << 16);
    mw(0x28, 8, ASQ); mw(0x30, 8, ACQ);
    mw(0x14, 4, 1u | 6u << 16 | 4u << 20);
    uint8_t c[64];
    const uint64_t cqb[2] = { CQ1, CQ2 }, sqb[2] = { SQ1, SQ2 };
    for (int q = 1; q <= 2; q++) {
        memset(c, 0, 64); c[0] = 0x05; memcpy(c + 24, &cqb[q - 1], 8);
        put32(c, 10, (uint32_t)q | (QN[q] - 1) << 16); put32(c, 11, 3u | (uint32_t)q << 16);
        submit(0, c);
        memset(c, 0, 64); c[0] = 0x01; memcpy(c + 24, &sqb[q - 1], 8);
        put32(c, 10, (uint32_t)q | (QN[q] - 1) << 16); put32(c, 11, 1u | (uint32_t)q << 16);
        submit(0, c);
    }
    reap_all();
    int at = (int)cfg_rd(0x34, 1), n = 0;   /* MSI-X on, vectors unmasked */
    while (at && n++ < 48) {
        if (cfg_rd(at, 1) == 0x11) { cfg_wr(at + 2, 2, cfg_rd(at + 2, 2) | 0x8000); break; }
        at = (int)cfg_rd(at + 1, 1);
    }
    for (int v = 0; v < NVME_NVEC; v++) mw(0x2000 + 16u * (uint32_t)v + 12, 4, 0);
}

static const uint8_t *p, *end;
static int more(size_t n) { return (size_t)(end - p) >= n; }
static uint8_t g8(void) { return more(1) ? *p++ : 0; }
static uint16_t g16(void) { uint16_t v = 0; if (more(2)) { memcpy(&v, p, 2); p += 2; } return v; }
static uint32_t g32(void) { uint32_t v = 0; if (more(4)) { memcpy(&v, p, 4); p += 4; } return v; }
static uint64_t g64(void) { uint64_t v = 0; if (more(8)) { memcpy(&v, p, 8); p += 8; } return v; }

/* PRP1 and PRP2 in a shape the input picks */
static void prps(uint8_t *c, uint32_t bytes)
{
    uint8_t s = g8();
    uint64_t p1 = DATA + (uint64_t)(s >> 4) * 4, p2 = 0;
    switch (s & 3) {
    case 0: break;                                              /* one page */
    case 1: p2 = DATA + 0x10000; break;                         /* two pages */
    case 2: {                                                   /* a list, entries filled in */
        uint64_t at = PRPL + (g16() & 0x1FF8u);
        for (uint32_t i = 0; i < (bytes >> 12) + 1 && i < 600; i++) {
            uint64_t e = DATA + 4096ull * (i + 1);
            gpa_write(at + 8u * i, &e, 8);
        }
        p2 = at;
        break; }
    default: p1 = g64(); p2 = g64(); break;                     /* anything */
    }
    memcpy(c + 24, &p1, 8); memcpy(c + 32, &p2, 8);
}

static void snap_mutate(void)
{
    SnapBuf b = { 0 };
    uint16_t at = g16();
    uint8_t v = g8();
    snap_save_nvme(&b);
    if (b.n > 12) {
        b.p[12 + at % (b.n - 12)] = v;
        SnapRd r = { b.p + 12, b.n - 12, 0, 0 };
        if (snap_load_nvme(&r, 0)) { r.i = 0; snap_load_nvme(&r, 1); }
    }
    free(b.p);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static int inited;
    if (!inited) {
        ram_size = 32u << 20; ram_high = 0;
        ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
        int fd = memfd_create("nvme", 0);
        if (fd < 0 || ftruncate(fd, DSZ)) abort();
        memset(&hd, 0, sizeof hd);
        hd.h = fd; hd.nsec = DSZ / 512; hd.ssz = 512; hd.present = 1;
        hd.path = (char *)"(fuzz disk)";
        hd_geom(&hd);
        g_ahci = 0; g_hd_bus = HD_BUS_NVME;
        g_disk_reserve = 0;
        legacy_devices_register();
        pci_reset();
        pci_bios_place();
        inited = 1;
    }
    pw_full = 0;
    if (disk_hold) { disk_guard_resume(); disk_guard_park(); }
    setup();
    p = data; end = data + size;
    for (int ops = 0; more(1) && ops < 100; ops++) {
        uint8_t c[64];
        memset(c, 0, 64);
        switch (g8() % 12) {
        case 0: {
            static const uint8_t opcs[5] = { 0x00, 0x01, 0x02, 0x08, 0x09 };
            int q = 1 + (g8() & 1);
            uint8_t o = g8(), ns = g8();
            c[0] = o < 240 ? opcs[o % 5] : o;
            uint32_t nsid = ns < 200 ? 1 : ns < 230 ? 0xFFFFFFFFu : ns;
            memcpy(c + 4, &nsid, 4);
            uint64_t lba = g64();
            if (g8() & 1) lba %= DSZ / 512;
            uint16_t nlb = g16();
            if (nlb > 4096 && (nlb & 1)) nlb &= 0x7FF;
            memcpy(c + 40, &lba, 8);
            put32(c, 12, nlb | (g32() & 0xFFFF0000u));
            if (c[0] == 0x09) { put32(c, 10, g8()); put32(c, 11, g32()); }
            prps(c, ((uint32_t)nlb + 1) * 512);
            submit(q, c);
            break; }
        case 1: {
            static const uint8_t opcs[11] = { 0x00, 0x01, 0x02, 0x04, 0x05, 0x06, 0x08, 0x09, 0x0A, 0x0C, 0x7C };
            uint8_t o = g8();
            c[0] = o < 240 ? opcs[o % 11] : o;
            uint32_t nsid = g8() & 3;
            memcpy(c + 4, &nsid, 4);
            put32(c, 10, g32()); put32(c, 11, g32()); put32(c, 12, g32());
            prps(c, 4096);
            submit(0, c);
            break; }
        case 2: {
            uint16_t off = g16() & 0x3FF8;
            int n = g8() % 16;
            for (int i = 0; i < n; i++) { uint64_t e = g64(); gpa_write(PRPL + off + 8u * (uint32_t)i, &e, 8); }
            break; }
        case 3: { uint16_t o = g16() & 0x3FFF; uint8_t s = (uint8_t)(1 << (g8() & 3)); mw(o, s, g64()); break; }
        case 4: { uint16_t o = g16() & 0x3FFF; (void)mr(o, 1 << (g8() & 3)); break; }
        case 5: { uint8_t o = g8(); uint8_t s = (uint8_t)(1 << (g8() % 3)); cfg_wr(o, s, g32()); break; }
        case 6: setup(); break;
        case 7: nvme_poll(); break;
        case 8: {
            uint8_t x = g8() % 4;
            if (x == 0) pw_full = 1;
            else if (x == 1) pw_full = 0;
            else if (x == 2) disk_guard_park();
            else disk_guard_resume(), disk_guard_park();
            break; }
        case 9: { uint8_t i = g8() % 16; mw(0x1000 + 4u * i, 4, g32()); break; }
        case 10: snap_mutate(); break;
        default: {
            uint8_t x = g8();
            if (!(x & 1)) { c[0] = 0x7C; memcpy(c + 24, &SHB, 8); memcpy(c + 32, &EIB, 8); submit(0, c); break; }
            uint8_t i = g8() % 16;
            uint32_t v = g32();
            gpa_write((nv.dbs ? nv.dbs : SHB) + 4u * i, &v, 4);
            break; }
        }
        reap_all();
    }
    pw_full = 0;
    if (disk_hold) { disk_guard_resume(); disk_guard_park(); }
    pci_reset();
    pci_bios_place();
    return 0;
}
