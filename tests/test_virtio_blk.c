// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_virtio_blk.c - virtio-blk (src/dev/dev_virtio_blk.c, -hd-bus virtio)
 * driven like a guest driver on the stub platform (tests/control_stub.h)
 * with a real image file whose writes fail when the test says so:
 *   - -hd-bus parsing; with virtio the disk is on neither IDE nor AHCI;
 *   - PCI identity (00:07.0, 1AF4:1042, class 0100h), features, the
 *     configuration space;
 *   - IN/OUT through the direct path (whole sectors per buffer) and the
 *     bounce path (buffers cut at odd places, header and data in one
 *     descriptor, data and status in one), checked against the file;
 *   - GET_ID, FLUSH (and without the feature: UNSUPP), DISCARD (holes in
 *     the file), WRITE_ZEROES with and without unmap;
 *   - hostile requests: sectors past the end and near 2^64, partial
 *     sectors, more than VBLK_REQ_MAX bytes (aliased buffers), bad
 *     discard lists and flags, unknown types, no header or no status byte
 *     (DEVICE_NEEDS_RESET), a looping chain, writes to a read-only disk;
 *   - the per-kick budget (the rest from vblk_poll()), EVENT_IDX;
 *   - a full host drive: the write is held, the machine pauses (`stat`),
 *     the retry and `resume` complete it with the data intact; -werror
 *     report; -disk-reserve; a device reset while held;
 *   - snapshots: refused while held, the section round-trips;
 *   - the disk made larger while the driver runs (`disk grow hd SIZE`):
 *     capacity, generation, the configuration interrupt (MSI-X and INTx),
 *     none before DRIVER_OK; the new sectors used, the old data intact.
 * tests/test_virtio_blk.sh runs it under ASan and UBSan.
 */
#define STUB_OWN_FILES
#include "control_stub.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ------------------------------------------------- files, with faults */
static int pw_all_fail;        /* every write fails ("the drive is full") */
static int pw_fail_once;       /* the next write fails */
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    int fd = open(path, (rw ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0) return 0;
    *f = fd;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return pread(f, buf, n, (off_t)off) == (ssize_t)n; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    if (pw_all_fail || pw_fail_once) { pw_fail_once = 0; stub_ioerr = HOST_IO_FULL; return 0; }
    if (pwrite(f, buf, n, (off_t)off) != (ssize_t)n) { stub_ioerr = HOST_IO_OTHER; return 0; }
    return 1;
}
void host_close(HostFile f) { close(f); }
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }

#define DSZ (128ull << 20)          /* the disk: 128 MB, sparse */
static char g_img[512];
static uint64_t alloc_of(void) { struct stat st; return stat(g_img, &st) ? 0 : (uint64_t)st.st_blocks * 512; }
static uint8_t pat(int seed, uint64_t off) { return (uint8_t)(seed * 37 + off * 13 + (off >> 9) * 7 + 1); }
static void file_read(uint64_t off, void *p, uint32_t n)
{
    int fd = open(g_img, O_RDONLY);
    if (fd < 0 || pread(fd, p, n, (off_t)off) != (ssize_t)n) die("read back");
    close(fd);
}
static int file_has(uint64_t lba, uint32_t bytes, int seed)
{
    uint8_t *b = malloc(bytes);
    file_read(lba * 512, b, bytes);
    int ok = 1;
    for (uint32_t i = 0; i < bytes; i++) if (b[i] != (seed ? pat(seed, lba * 512 + i) : 0)) { ok = 0; break; }
    free(b);
    return ok;
}

/* ------------------------------------------------------------ the driver */
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)VBLK_SLOT << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)VBLK_SLOT << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
#define QN 256u
static const uint64_t QD = 0x100000, QA = 0x108000, QU = 0x10C000;
#define HDR 0x200000u                /* request headers: 32 bytes each */
#define STS 0x210000u                /* status bytes */
#define BUF 0x400000u                /* data, up to 16 MB */
static uint64_t BAR;
static uint16_t aidx, useen, dslot;
static uint64_t mr(uint32_t off, int sz) { return mmio_read(BAR + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(BAR + off, sz, v); }
static uint8_t status(void) { return (uint8_t)mr(0x14, 1); }
static void g_put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g_get(uint64_t a, void *p, size_t n) { if (!gpa_read(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static uint16_t r16(uint64_t a) { uint16_t v; g_get(a, &v, 2); return v; }
static void w16(uint64_t a, uint16_t v) { g_put(a, &v, 2); }
static uint32_t dc32(int off) { return (uint32_t)mr(0x1000 + (uint32_t)off, 4); }

#define FEAT_ALL (VBLK_F_SIZE_MAX | VBLK_F_SEG_MAX | VBLK_F_BLK_SIZE | VBLK_F_TOPOLOGY | VBLK_F_FLUSH | VBLK_F_DISCARD | \
                  VBLK_F_WRITE_ZEROES | VIRTIO_F_RING_EVENT_IDX | VIRTIO_F_VERSION_1)
static int drv_setup(uint64_t feat)
{
    mw(0x14, 1, 0);
    mw(0x14, 1, 1); mw(0x14, 1, 3);
    mw(0x08, 4, 0); mw(0x0C, 4, (uint32_t)feat);
    mw(0x08, 4, 1); mw(0x0C, 4, (uint32_t)(feat >> 32));
    mw(0x14, 1, 0x0B);
    if (!(status() & 8)) return 0;
    mw(0x16, 2, 0); mw(0x18, 2, QN); mw(0x1A, 2, 0);
    mw(0x20, 8, QD); mw(0x28, 8, QA); mw(0x30, 8, QU);
    static uint8_t z[0x4000];
    g_put(QA, z, 4 + 2 * QN + 2); g_put(QU, z, 4 + 8 * QN + 2);
    mw(0x1C, 2, 1);
    aidx = useen = 0; dslot = 0;
    mw(0x14, 1, 0x0F);
    return status() == 0x0F;
}
typedef struct { uint64_t a; uint32_t l; int w; } Seg;
/* a chain from segs[], posted; returns its head */
static uint16_t post(const Seg *s, int n)
{
    uint16_t head = dslot;
    for (int i = 0; i < n; i++) {
        uint8_t e[16];
        uint16_t d = (uint16_t)((dslot + i) % QN), nx = (uint16_t)((dslot + i + 1) % QN);
        uint16_t fl = (uint16_t)((s[i].w ? VIRTQ_DESC_F_WRITE : 0) | (i + 1 < n ? VIRTQ_DESC_F_NEXT : 0));
        memcpy(e, &s[i].a, 8); memcpy(e + 8, &s[i].l, 4); memcpy(e + 12, &fl, 2); memcpy(e + 14, &nx, 2);
        g_put(QD + 16u * d, e, 16);
    }
    dslot = (uint16_t)((dslot + n) % QN);
    w16(QA + 4 + 2u * (aidx % QN), head);
    aidx++;
    w16(QA + 2, aidx);
    return head;
}
static void qkick(void) { mw(0x1800, 2, 0); }
static int nused(void) { return (uint16_t)(r16(QU + 2) - useen); }
/* the next used element: its id and length */
static int take_used(uint32_t *id, uint32_t *len)
{
    if (!nused()) return 0;
    uint8_t e[8];
    g_get(QU + 4 + 8u * (useen % QN), e, 8);
    memcpy(id, e, 4); memcpy(len, e + 4, 4);
    useen++;
    return 1;
}
static uint64_t hdr_at(int k) { return HDR + 32u * (uint32_t)(k % 512); }
static void mk_hdr(int k, uint32_t type, uint64_t sector)
{
    uint8_t h[16] = { 0 };
    memcpy(h, &type, 4); memcpy(h + 8, &sector, 8);
    g_put(hdr_at(k), h, 16);
}
static uint8_t sts(int k) { uint8_t s; g_get(STS + (uint32_t)k, &s, 1); return s; }
static int nreq;
/* One request: header, data segments (dlen[] bytes each, from BUF on, all
 * readable for OUT or writable for IN), status. Runs it (kick) and
 * returns its status byte (0xEE: not completed). */
static int req(uint32_t type, uint64_t sector, const uint32_t *dlen, int nd, int data_w, uint32_t *used_len)
{
    Seg s[64];
    int k = nreq++, n = 0;
    mk_hdr(k, type, sector);
    uint8_t ee = 0xEE;
    g_put(STS + (uint32_t)k, &ee, 1);
    s[n++] = (Seg){ hdr_at(k), 16, 0 };
    uint64_t a = BUF;
    for (int i = 0; i < nd; i++) { s[n++] = (Seg){ a, dlen[i], data_w }; a += dlen[i]; }
    s[n++] = (Seg){ STS + (uint32_t)k, 1, 1 };
    uint16_t head = post(s, n);
    qkick();
    uint32_t id, len;
    if (!take_used(&id, &len)) return 0xEE;
    if (id != head) return 0xED;
    if (used_len) *used_len = len;
    return sts(k);
}
static void fill_buf(uint64_t off_in_disk, uint32_t bytes, int seed)
{
    uint8_t *g = gpa_ptr(BUF, bytes);
    for (uint32_t i = 0; i < bytes; i++) g[i] = pat(seed, off_in_disk + i);
}
static int buf_has(uint64_t off_in_disk, uint32_t bytes, int seed)
{
    const uint8_t *g = gpa_ptr(BUF, bytes);
    for (uint32_t i = 0; i < bytes; i++) if (g[i] != (seed ? pat(seed, off_in_disk + i) : 0)) return 0;
    return 1;
}

static CtlConn conn;
static const char *ctl(const char *line)
{
    char b[256];
    snprintf(b, sizeof b, "%s\n", line);
    stub_out_n = 0; if (stub_out) stub_out[0] = 0;
    ctl_feed(&conn, (const uint8_t *)b, strlen(b));
    return stub_out ? (const char *)stub_out : "";
}
static void later(uint64_t s) { stub_now += s * 1000000000ull; }

/* ------------------------------------------------------------ the tests */
static void test_option(void)
{
    char a0[] = "vslop", a1[] = "-hd-bus", v1[] = "virtio", v2[] = "ide", v3[] = "ahci", v4[] = "sata";
    char *av[] = { a0, a1, v1 };
    int i = 1;
    CHECK(vblk_option(3, av, &i) && i == 2 && g_hd_bus == HD_BUS_VIRTIO, "-hd-bus virtio");
    av[2] = v2; i = 1; CHECK(vblk_option(3, av, &i) && g_hd_bus == HD_BUS_IDE, "-hd-bus ide");
    av[2] = v3; i = 1; CHECK(vblk_option(3, av, &i) && g_hd_bus == HD_BUS_AHCI, "-hd-bus ahci");
    av[2] = v4; i = 1; CHECK(vblk_option(3, av, &i) && g_hd_bus == HD_BUS_AHCI, "-hd-bus sata");
    i = 0; CHECK(!vblk_option(3, av, &i) && i == 0, "other options are not taken");
    g_hd_bus = -1; g_ahci = -1;
    CHECK(hd_bus() == HD_BUS_IDE, "default without -bios: IDE");
    g_ahci = 1; CHECK(hd_bus() == HD_BUS_AHCI, "-ahci: AHCI");
    g_hd_bus = HD_BUS_VIRTIO; CHECK(hd_bus() == HD_BUS_VIRTIO, "-hd-bus virtio wins over -ahci");
}

static void machine_up(void)
{
    ram_size = 32u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 1;                               /* the CD drives on AHCI; -hda on virtio */
    g_hd_bus = HD_BUS_VIRTIO;
    int fd = open(g_img, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, (off_t)DSZ)) die("disk");
    close(fd);
    if (!disk_open(&hd, g_img, 1, 512)) die("open disk");
    hd_geom(&hd);
    legacy_devices_register();
    machine_reset();
    pci_bios_place();
    cfg_wr(4, 2, 7);
    BAR = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    int at = (int)cfg_rd(0x34, 1), n = 0;   /* MSI-X on */
    while (at && n++ < 48) {
        if (cfg_rd(at, 1) == 0x11) { cfg_wr(at + 2, 2, cfg_rd(at + 2, 2) | 0x8000); break; }
        at = (int)cfg_rd(at + 1, 1);
    }
}

static void test_identity(void)
{
    CHECK(cfg_rd(0, 4) == 0x10421AF4u, "1AF4:1042 at 00:07.0 (%08X)", cfg_rd(0, 4));
    CHECK((cfg_rd(8, 4) >> 8) == 0x010000u && (cfg_rd(8, 4) & 0xFF) == 1, "class 0100h, revision 1 (%08X)", cfg_rd(8, 4));
    CHECK(cfg_rd(0x2C, 4) == 0x11001AF4u, "subsystem 1AF4:1100");
    CHECK(BAR != 0, "BAR0 placed");
    CHECK(ahci.pci && !ahci.p[0].ch.d[0].disk, "the disk is not on AHCI port 0");
    CHECK(!ata_ch[0].d[0].disk, "nor on IDE");
    mw(0x00, 4, 0); uint32_t f0 = (uint32_t)mr(0x04, 4);
    mw(0x00, 4, 1); uint32_t f1 = (uint32_t)mr(0x04, 4);
    uint64_t f = f0 | (uint64_t)f1 << 32;
    CHECK(f == FEAT_ALL, "features %llx", (unsigned long long)f);
    CHECK(dc32(0) == (uint32_t)(DSZ / 512) && dc32(4) == 0, "capacity in sectors");
    CHECK(dc32(8) == VBLK_SEG_SIZE && dc32(12) == VBLK_SEG_MAX, "size_max, seg_max");
    CHECK((uint64_t)VBLK_SEG_SIZE * VBLK_SEG_MAX <= VBLK_REQ_MAX, "the largest request a driver can build is allowed");
    CHECK(dc32(20) == 512 && (dc32(24) & 0xFF) == 3 && (dc32(24) >> 16) == 8, "blk_size 512, 4 KB physical, min_io 8");
    CHECK(dc32(36) == VBLK_DISCARD_MAX && dc32(40) == VBLK_DISCARD_SEG && dc32(44) == 8, "discard limits");
    CHECK(dc32(48) == VBLK_WZ_MAX && dc32(52) == VBLK_DISCARD_SEG && (dc32(56) & 0xFF) == 1, "write zeroes limits");
    mw(0x14, 1, 0); mw(0x14, 1, 3);
    mw(0x08, 4, 0); mw(0x0C, 4, (uint32_t)(VBLK_F_FLUSH | (1u << 12)));   /* MQ: not offered */
    mw(0x08, 4, 1); mw(0x0C, 4, 1);
    mw(0x14, 1, 0x0B);
    CHECK(!(status() & 8), "a feature not offered (MQ) is refused");
    CHECK(drv_setup(FEAT_ALL), "set up with every feature");
    for (int v = 0; v < 2; v++) {   /* MSI-X table: vector 0 the queue, 1 configuration */
        mw(0x2000 + 16u * (uint32_t)v, 4, 0xFEE00000u); mw(0x2004 + 16u * (uint32_t)v, 4, 0);
        mw(0x2008 + 16u * (uint32_t)v, 4, 0x50u + (uint32_t)v); mw(0x200C + 16u * (uint32_t)v, 4, 0);
    }
}

static void test_rw(void)
{
    uint32_t ul;
    /* direct: whole sectors per buffer */
    uint32_t d1[3] = { 4096, 512, 65536 };
    fill_buf(1000 * 512ull, 70144, 1);
    CHECK(req(VBLK_T_OUT, 1000, d1, 3, 0, &ul) == VBLK_S_OK && ul == 1, "OUT, three buffers: OK (used len %u)", ul);
    CHECK(file_has(1000, 70144, 1), "OUT: in the file");
    memset(gpa_ptr(BUF, 70144), 0, 70144);
    CHECK(req(VBLK_T_IN, 1000, d1, 3, 1, &ul) == VBLK_S_OK && ul == 70145, "IN: OK, used len data + status (%u)", ul);
    CHECK(buf_has(1000 * 512ull, 70144, 1), "IN: the data");
    /* bounce: buffers cut inside sectors */
    uint32_t d2[4] = { 100, 412 + 1024, 3, 509 };
    uint64_t before = vb.bounced;
    fill_buf(2000 * 512ull, 2048, 2);
    CHECK(req(VBLK_T_OUT, 2000, d2, 4, 0, NULL) == VBLK_S_OK && file_has(2000, 2048, 2), "OUT through the bounce buffer");
    memset(gpa_ptr(BUF, 2048), 0, 2048);
    CHECK(req(VBLK_T_IN, 2000, d2, 4, 1, NULL) == VBLK_S_OK && buf_has(2000 * 512ull, 2048, 2), "IN through the bounce buffer");
    CHECK(vb.bounced == before + 2, "both bounced");
    /* header and data in one readable descriptor; data and status in one writable one */
    int k = nreq++;
    mk_hdr(k, VBLK_T_OUT, 3000);
    uint8_t *g = gpa_ptr(BUF, 16 + 1024);
    memcpy(g, gpa_ptr(hdr_at(k), 16), 16);
    for (int i = 0; i < 1024; i++) g[16 + i] = pat(3, 3000 * 512ull + (uint64_t)i);
    Seg s1[2] = { { BUF, 16 + 1024, 0 }, { STS + (uint32_t)k, 1, 1 } };
    post(s1, 2); qkick();
    uint32_t id, len;
    CHECK(take_used(&id, &len) && sts(k) == 0 && file_has(3000, 1024, 3), "header + data in one descriptor");
    k = nreq++;
    mk_hdr(k, VBLK_T_IN, 3000);
    memset(gpa_ptr(BUF, 1025), 0xEE, 1025);
    Seg s2[2] = { { hdr_at(k), 16, 0 }, { BUF, 1025, 1 } };
    post(s2, 2); qkick();
    g = gpa_ptr(BUF, 1025);
    int ok = 1;
    for (int i = 0; i < 1024; i++) if (g[i] != pat(3, 3000 * 512ull + (uint64_t)i)) ok = 0;
    CHECK(take_used(&id, &len) && ok && g[1024] == 0 && len == 1025, "data + status in one descriptor (len %u)", len);
    /* a read of no data: just the status */
    CHECK(req(VBLK_T_IN, 5, NULL, 0, 1, &ul) == VBLK_S_OK && ul == 1, "IN of 0 bytes");
    /* the last sector, and one past it */
    uint32_t d3[1] = { 512 };
    CHECK(req(VBLK_T_IN, DSZ / 512 - 1, d3, 1, 1, NULL) == VBLK_S_OK, "the last sector");
    CHECK(req(VBLK_T_IN, DSZ / 512, d3, 1, 1, NULL) == VBLK_S_IOERR, "past the end: IOERR");
    CHECK(req(VBLK_T_OUT, DSZ / 512 - 1, (uint32_t[]){ 1024 }, 1, 0, NULL) == VBLK_S_IOERR, "over the end: IOERR");
}

static void test_cmds(void)
{
    uint32_t ul;
    /* GET_ID */
    uint32_t d20[1] = { 20 };
    memset(gpa_ptr(BUF, 20), 0xEE, 20);
    CHECK(req(VBLK_T_GET_ID, 0, d20, 1, 1, &ul) == VBLK_S_OK && ul == 21 && !memcmp(gpa_ptr(BUF, 14), "VSLOP-VD-0001\0", 14),
          "GET_ID: the serial (len %u)", ul);
    uint32_t d5[1] = { 5 };
    memset(gpa_ptr(BUF, 8), 0xEE, 8);
    CHECK(req(VBLK_T_GET_ID, 0, d5, 1, 1, &ul) == VBLK_S_OK && ul == 6 && !memcmp(gpa_ptr(BUF, 6), "VSLOP\xEE", 6), "GET_ID into 5 bytes");
    /* FLUSH */
    CHECK(req(VBLK_T_FLUSH, 0, NULL, 0, 1, &ul) == VBLK_S_OK && ul == 1, "FLUSH");
    CHECK(req(77, 0, NULL, 0, 1, NULL) == VBLK_S_UNSUPP, "an unknown type: UNSUPP");
    CHECK(req(VBLK_T_IN + 10, 0, NULL, 0, 1, NULL) == VBLK_S_UNSUPP, "GET_LIFETIME: UNSUPP");
    /* DISCARD: data there, then holes */
    uint32_t big[1] = { 4u << 20 };
    fill_buf(8ull << 20, 4u << 20, 4);
    CHECK(req(VBLK_T_OUT, (8ull << 20) / 512, big, 1, 0, NULL) == VBLK_S_OK, "4 MB written");
    uint64_t a0 = alloc_of();
    uint8_t r[16 * 3];
    memset(r, 0, sizeof r);
    uint64_t sec = (8ull << 20) / 512; uint32_t cnt = (2u << 20) / 512;
    memcpy(r, &sec, 8); memcpy(r + 8, &cnt, 4);
    sec += cnt + 1024; cnt = 1024;                    /* a second range, 512 KB further */
    memcpy(r + 16, &sec, 8); memcpy(r + 24, &cnt, 4);
    g_put(BUF, r, 32);
    CHECK(req(VBLK_T_DISCARD, 0, (uint32_t[]){ 32 }, 1, 0, NULL) == VBLK_S_OK, "DISCARD of two ranges");
    uint64_t a1 = alloc_of();
    CHECK(a0 - a1 >= (2u << 20) + (512u << 10) && file_has((8ull << 20) / 512, 2u << 20, 0), "holes in the file (%llu -> %llu)",
          (unsigned long long)a0, (unsigned long long)a1);
    CHECK(file_has((10ull << 20) / 512, 512u << 10, 4), "the data between the ranges kept");
    /* bad discard lists */
    uint32_t fl = 1; memcpy(r + 12, &fl, 4); g_put(BUF, r, 16);
    CHECK(req(VBLK_T_DISCARD, 0, (uint32_t[]){ 16 }, 1, 0, NULL) == VBLK_S_UNSUPP, "DISCARD with the unmap flag: UNSUPP");
    CHECK(req(VBLK_T_DISCARD, 0, (uint32_t[]){ 15 }, 1, 0, NULL) == VBLK_S_IOERR, "a partial range: IOERR");
    CHECK(req(VBLK_T_DISCARD, 0, NULL, 0, 0, NULL) == VBLK_S_IOERR, "no ranges: IOERR");
    CHECK(req(VBLK_T_DISCARD, 0, (uint32_t[]){ 16 * (VBLK_DISCARD_SEG + 1) }, 1, 0, NULL) == VBLK_S_IOERR, "too many ranges: IOERR");
    memset(r, 0, 16); sec = DSZ / 512 - 4; cnt = 8; memcpy(r, &sec, 8); memcpy(r + 8, &cnt, 4); g_put(BUF, r, 16);
    CHECK(req(VBLK_T_DISCARD, 0, (uint32_t[]){ 16 }, 1, 0, NULL) == VBLK_S_IOERR, "a range over the end: IOERR");
    memset(r, 0, 16); sec = ~0ull - 3; cnt = 8; memcpy(r, &sec, 8); memcpy(r + 8, &cnt, 4); g_put(BUF, r, 16);
    CHECK(req(VBLK_T_DISCARD, 0, (uint32_t[]){ 16 }, 1, 0, NULL) == VBLK_S_IOERR, "a range near 2^64: IOERR");
    memset(r, 0, 16); sec = 0; cnt = VBLK_DISCARD_MAX + 1; memcpy(r, &sec, 8); memcpy(r + 8, &cnt, 4); g_put(BUF, r, 16);
    CHECK(req(VBLK_T_DISCARD, 0, (uint32_t[]){ 16 }, 1, 0, NULL) == VBLK_S_IOERR, "a range over max_discard_sectors: IOERR");
    /* WRITE_ZEROES: written zeros, and punched with unmap */
    fill_buf(20ull << 20, 1u << 20, 5);
    CHECK(req(VBLK_T_OUT, (20ull << 20) / 512, (uint32_t[]){ 1u << 20 }, 1, 0, NULL) == VBLK_S_OK, "1 MB written");
    for (int unmap = 0; unmap < 2; unmap++) {
        memset(r, 0, 16); sec = (20ull << 20) / 512 + (uint64_t)unmap * 1024; cnt = 1024; fl = (uint32_t)unmap;
        memcpy(r, &sec, 8); memcpy(r + 8, &cnt, 4); memcpy(r + 12, &fl, 4); g_put(BUF, r, 16);
        a0 = alloc_of();
        CHECK(req(VBLK_T_WRITE_ZEROES, 0, (uint32_t[]){ 16 }, 1, 0, NULL) == VBLK_S_OK && file_has(sec, 512u << 10, 0),
              "WRITE_ZEROES (unmap %d): zeros", unmap);
        if (unmap) CHECK(alloc_of() < a0, "WRITE_ZEROES with unmap: a hole");
    }
    fl = 2; memcpy(r + 12, &fl, 4); g_put(BUF, r, 16);
    CHECK(req(VBLK_T_WRITE_ZEROES, 0, (uint32_t[]){ 16 }, 1, 0, NULL) == VBLK_S_UNSUPP, "WRITE_ZEROES with an unknown flag");
    memset(r, 0, 16); cnt = VBLK_WZ_MAX + 1; memcpy(r + 8, &cnt, 4); g_put(BUF, r, 16);
    CHECK(req(VBLK_T_WRITE_ZEROES, 0, (uint32_t[]){ 16 }, 1, 0, NULL) == VBLK_S_IOERR, "WRITE_ZEROES over its maximum");
    /* without the features negotiated */
    CHECK(drv_setup(VIRTIO_F_VERSION_1), "set up with no features");
    CHECK(req(VBLK_T_FLUSH, 0, NULL, 0, 1, NULL) == VBLK_S_UNSUPP, "FLUSH not negotiated: UNSUPP");
    memset(r, 0, 16); cnt = 8; memcpy(r + 8, &cnt, 4); g_put(BUF, r, 16);
    CHECK(req(VBLK_T_DISCARD, 0, (uint32_t[]){ 16 }, 1, 0, NULL) == VBLK_S_UNSUPP, "DISCARD not negotiated: UNSUPP");
    CHECK(req(VBLK_T_IN, 0, (uint32_t[]){ 512 }, 1, 1, NULL) == VBLK_S_OK, "IN still works");
    CHECK(drv_setup(FEAT_ALL), "set up again");
}

static void test_hostile(void)
{
    CHECK(req(VBLK_T_IN, 0, (uint32_t[]){ 100 }, 1, 1, NULL) == VBLK_S_IOERR, "a partial sector: IOERR");
    CHECK(req(VBLK_T_OUT, 0, (uint32_t[]){ 513 }, 1, 0, NULL) == VBLK_S_IOERR, "a partial sector written: IOERR");
    CHECK(req(VBLK_T_IN, ~0ull, (uint32_t[]){ 512 }, 1, 1, NULL) == VBLK_S_IOERR, "sector 2^64-1: IOERR");
    CHECK(req(VBLK_T_IN, ~0ull - 7, (uint32_t[]){ 4096 }, 1, 1, NULL) == VBLK_S_IOERR, "sector + count wrapping: IOERR");
    /* more than VBLK_REQ_MAX, through aliased 4 MB buffers */
    uint32_t al[17];
    Seg s[20];
    int k = nreq++, n = 0;
    mk_hdr(k, VBLK_T_IN, 0);
    s[n++] = (Seg){ hdr_at(k), 16, 0 };
    for (int i = 0; i < 17; i++) { al[i] = 4u << 20; s[n++] = (Seg){ BUF, al[i], 1 }; }
    s[n++] = (Seg){ STS + (uint32_t)k, 1, 1 };
    post(s, n); qkick();
    uint32_t id, len;
    CHECK(take_used(&id, &len) && sts(k) == VBLK_S_IOERR, "68 MB in one request: IOERR");
    /* read-only disk */
    hd.ro = 1;
    CHECK(req(VBLK_T_OUT, 0, (uint32_t[]){ 512 }, 1, 0, NULL) == VBLK_S_IOERR, "OUT to a read-only disk: IOERR");
    hd.ro = 0;
    /* no status byte, no header: the device needs a reset */
    k = nreq++;
    mk_hdr(k, VBLK_T_IN, 0);
    Seg b1[1] = { { hdr_at(k), 16, 0 } };
    post(b1, 1); qkick();
    CHECK((status() & 0x40) && !nused(), "no writable byte: DEVICE_NEEDS_RESET, nothing used");
    CHECK(req(VBLK_T_IN, 0, (uint32_t[]){ 512 }, 1, 1, NULL) == 0xEE, "and nothing more runs");
    CHECK(drv_setup(FEAT_ALL), "reset clears it");
    Seg b2[2] = { { hdr_at(0), 8, 0 }, { STS, 1, 1 } };
    post(b2, 2); qkick();
    CHECK((status() & 0x40), "an 8-byte header: DEVICE_NEEDS_RESET");
    CHECK(drv_setup(FEAT_ALL), "reset");
    /* a looping chain */
    uint8_t e[16]; uint64_t a = hdr_at(0); uint32_t l = 16; uint16_t f = VIRTQ_DESC_F_NEXT, nx = 0;
    memcpy(e, &a, 8); memcpy(e + 8, &l, 4); memcpy(e + 12, &f, 2); memcpy(e + 14, &nx, 2);
    g_put(QD, e, 16);
    w16(QA + 4, 0); aidx++; w16(QA + 2, aidx);
    qkick();
    CHECK((status() & 0x40), "a looping chain: DEVICE_NEEDS_RESET");
    CHECK(drv_setup(FEAT_ALL), "reset");
    /* a buffer outside RAM */
    k = nreq++;
    mk_hdr(k, VBLK_T_IN, 0);
    Seg b3[3] = { { hdr_at(k), 16, 0 }, { ram_size - 256, 512, 1 }, { STS, 1, 1 } };
    post(b3, 3); qkick();
    CHECK((status() & 0x40), "a buffer past the end of RAM: DEVICE_NEEDS_RESET");
    CHECK(drv_setup(FEAT_ALL), "reset");
}

static void test_budget(void)
{
    /* 12 reads of 4 MB (48 MB) in one kick: VBLK_KICK_BYTES worth now, the rest from the poll */
    uint16_t heads[12];
    for (int i = 0; i < 12; i++) {
        int k = nreq++;
        mk_hdr(k, VBLK_T_IN, (uint64_t)i * 8192);
        Seg s[3] = { { hdr_at(k), 16, 0 }, { BUF, 4u << 20, 1 }, { STS + (uint32_t)k, 1, 1 } };
        heads[i] = post(s, 3);
    }
    (void)heads;
    unsigned m0 = stub_msi_n;
    qkick();
    int first = nused();
    CHECK(first == (int)(VBLK_KICK_BYTES / (4u << 20)) && vb.more, "one kick: %d requests, the rest left (%d)", first, vb.more);
    CHECK(stub_msi_n == m0 + 1, "one interrupt for the batch (%u)", stub_msi_n - m0);
    const char *why;
    CHECK(vblk_busy(&why), "a snapshot waits");
    vblk_poll();
    CHECK(nused() == 12 && !vb.more, "the poll finished them (%d)", nused());
    uint32_t id, len;
    while (take_used(&id, &len)) {}
    /* EVENT_IDX: used_event far ahead: no interrupt */
    w16(QA + 4 + 2 * QN, (uint16_t)(r16(QU + 2) + 100));
    m0 = stub_msi_n;
    CHECK(req(VBLK_T_IN, 0, (uint32_t[]){ 512 }, 1, 1, NULL) == VBLK_S_OK && stub_msi_n == m0, "used_event ahead: no interrupt");
    w16(QA + 4 + 2 * QN, r16(QU + 2));
    CHECK(req(VBLK_T_IN, 0, (uint32_t[]){ 512 }, 1, 1, NULL) == VBLK_S_OK && stub_msi_n == m0 + 1, "used_event reached: an interrupt");
}

static void test_full(void)
{
    ctl_make_token();
    ctl_conn_init(&conn, stub_send, 0);
    ctl(ctl_cfg.token);
    g_disk_reserve = 0;
    uint64_t lba = 40000;
    uint32_t d[2] = { 8192, 8192 };
    /* the drive is full: held, paused, said so */
    fill_buf(lba * 512, 16384, 6);
    pw_all_fail = 1;
    CHECK(req(VBLK_T_OUT, lba, d, 2, 0, NULL) == 0xEE, "full: not completed");
    CHECK(vb.held && disk_hold == DG_FULL, "held, the machine pausing");
    CHECK(ctl_park_step(0, 0) == 1, "CPU 0 parks");
    const char *st = ctl("stat");
    CHECK(strstr(st, "paused 1") && strstr(st, "disk: PAUSED: host disk full writing"), "stat: %.200s", st);
    const char *why;
    CHECK(vblk_busy(&why) && !snap_dev_check(), "no snapshot while held");
    /* more requests meanwhile wait behind it */
    CHECK(req(VBLK_T_IN, 0, (uint32_t[]){ 512 }, 1, 1, NULL) == 0xEE, "a read behind the held write waits");
    later(6); disk_guard_park();
    CHECK(vb.held && disk_hold == DG_FULL && !nused(), "retried while full: still held");
    pw_all_fail = 0;
    later(6); disk_guard_park();
    CHECK(!vb.held && !disk_hold && nused() == 2 && file_has(lba, 16384, 6), "space again: written, both done (%d)", nused());
    uint32_t id, len;
    while (take_used(&id, &len)) {}
    CHECK(sts(nreq - 2) == VBLK_S_OK && sts(nreq - 1) == VBLK_S_OK, "status OK for both");
    ctl_park_step(0, 0);
    /* resume by hand */
    fill_buf(lba * 512, 16384, 7);
    pw_fail_once = 1;
    req(VBLK_T_OUT, lba, d, 2, 0, NULL);
    CHECK(vb.held && disk_hold, "one failed write: held");
    CHECK(strstr(ctl("resume"), "OK resuming"), "resume");
    disk_guard_park();
    CHECK(!vb.held && !disk_hold && take_used(&id, &len) && sts(nreq - 1) == 0 && file_has(lba, 16384, 7), "resume: written");
    ctl_park_step(0, 0);
    /* -werror report: IOERR, no pause */
    g_werror_stop = 0; pw_all_fail = 1;
    CHECK(req(VBLK_T_OUT, lba, d, 2, 0, NULL) == VBLK_S_IOERR && !disk_hold, "-werror report: IOERR");
    g_werror_stop = 1; pw_all_fail = 0;
    /* write zeroes held the same way */
    uint8_t r[16] = { 0 }; uint64_t sec = lba; uint32_t cnt = 32;
    memcpy(r, &sec, 8); memcpy(r + 8, &cnt, 4); g_put(BUF, r, 16);
    pw_all_fail = 1;
    CHECK(req(VBLK_T_WRITE_ZEROES, 0, (uint32_t[]){ 16 }, 1, 0, NULL) == 0xEE && vb.held, "WRITE_ZEROES held");
    pw_all_fail = 0;
    later(6); disk_guard_park();
    CHECK(!vb.held && take_used(&id, &len) && sts(nreq - 1) == 0 && file_has(lba, 16384, 0), "WRITE_ZEROES done on the retry");
    ctl_park_step(0, 0);
    /* below the reserve */
    g_disk_reserve = 2048ull << 20; stub_free = 1000ull << 20; hd.fs_at = 0;
    fill_buf(lba * 512, 16384, 8);
    req(VBLK_T_OUT, lba, d, 2, 0, NULL);
    CHECK(vb.held && disk_hold == DG_SPACE && file_has(lba, 16384, 0), "below the reserve: held, nothing written");
    stub_free = 3000ull << 20;
    later(3); disk_guard_park();
    CHECK(!vb.held && !disk_hold && take_used(&id, &len) && file_has(lba, 16384, 8), "space back: resumed by itself");
    ctl_park_step(0, 0);
    stub_free = UINT64_MAX; g_disk_reserve = 0;
    /* the driver resets the device while a write is held */
    pw_all_fail = 1;
    req(VBLK_T_OUT, lba, d, 2, 0, NULL);
    CHECK(vb.held, "held again");
    pw_all_fail = 0;
    CHECK(drv_setup(FEAT_ALL) && !vb.held, "a device reset drops the held request");
    later(6); disk_guard_park();
    CHECK(!disk_hold && !nused(), "the hold ends, nothing completed into the new queue");
    ctl_park_step(0, 0);
}

static void test_snapshot(void)
{
    const char *why;
    CHECK(!vblk_busy(&why) && snap_dev_check(), "idle: a snapshot may be taken");
    SnapBuf b = { 0 };
    snap_save_vblk(&b);
    CHECK(b.n > 16, "section written (%zu bytes)", b.n);
    SnapRd r = { b.p + 12, b.n - 12, 0, 0 };   /* past tag + length */
    uint16_t qsize = vb.v.q[0].size, la = vb.v.q[0].last_avail;
    CHECK(snap_load_vblk(&r, 0) && !r.bad, "checks");
    r.i = 0;
    vb.v.q[0].last_avail = 7;
    CHECK(snap_load_vblk(&r, 1) && vb.v.q[0].last_avail == la && vb.v.q[0].size == qsize, "applies");
    /* another disk size */
    uint64_t was = hd.nsec;
    hd.nsec++;
    r.i = 0;
    CHECK(!snap_load_vblk(&r, 0), "another disk size refused");
    hd.nsec = was;
    /* a snapshot of a machine without the device */
    uint8_t none[1] = { 0 };
    SnapRd r0 = { none, 1, 0, 0 };
    CHECK(!snap_load_vblk(&r0, 0), "taken without -hd-bus virtio: refused here");
    free(b.p);
    CHECK(req(VBLK_T_IN, 0, (uint32_t[]){ 512 }, 1, 1, NULL) == VBLK_S_OK, "still works");
}

static void test_grow(void)
{
    const uint64_t MBs = 2048;
    uint32_t d1[1] = { 512 };
    CHECK(drv_setup(FEAT_ALL), "set up");
    mw(0x2010, 4, 0xFEE00000u); mw(0x2014, 4, 0); mw(0x2018, 4, 0x77); mw(0x201C, 4, 0);
    mw(0x10, 2, 1);                           /* configuration changes on MSI-X vector 1 */
    uint64_t cap = dc32(0) | (uint64_t)dc32(4) << 32;
    CHECK(cap == 128 * MBs, "128 MB before");
    CHECK(req(VBLK_T_IN, 128 * MBs, d1, 1, 1, NULL) == VBLK_S_IOERR, "past the end: IOERR");
    const char *r = ctl("disk list");
    CHECK(strstr(r, "\nhd virtio 128 grow disk.raw\n"), "disk list: %s", r);
    LOCK(); disk_hold = DG_FULL; UNLOCK();
    CHECK(strstr(r = ctl("disk grow hd 192"), "ERR disk grow: the machine is held"), "held: %s", r);
    LOCK(); disk_hold = DG_RUN; UNLOCK();
    uint8_t gen = (uint8_t)mr(0x15, 1);
    (void)mr(0x800, 1);
    CHECK(!strncmp(r = ctl("disk grow hd 128M"), "OK", 2) && mr(0x15, 1) == gen, "the same size: nothing changes: %s", r);
    unsigned irq0 = stub_msi_n;
    r = ctl("disk grow virtio0 192");
    CHECK(!strncmp(r, "OK disk: virtio0 disk.raw is 192 MB (was 128 MB); the guest is told: ", 69), "grown: %s", r);
    cap = dc32(0) | (uint64_t)dc32(4) << 32;
    CHECK(cap == 192 * MBs && mr(0x15, 1) == (uint8_t)(gen + 1), "capacity and generation");
    CHECK(stub_msi_n == irq0 + 1 && stub_msi_data == 0x77 && !mr(0x800, 1), "one MSI-X message, the configuration vector (%u, %X)", stub_msi_n - irq0, stub_msi_data);
    CHECK(req(VBLK_T_IN, 128 * MBs, d1, 1, 1, NULL) == VBLK_S_OK && req(VBLK_T_OUT, 192 * MBs - 1, d1, 1, 0, NULL) == VBLK_S_OK, "the new sectors");
    CHECK(req(VBLK_T_IN, 192 * MBs, d1, 1, 1, NULL) == VBLK_S_IOERR, "past the new end: IOERR");
    /* before DRIVER_OK: the size, no interrupt */
    mw(0x14, 1, 0); mw(0x14, 1, 1); mw(0x14, 1, 3);
    (void)mr(0x800, 1);
    CHECK(strstr(r = ctl("disk grow hd 200"), "the guest runs no driver") && mr(0x800, 1) == 0 && dc32(0) == 200 * MBs, "no driver yet: %s", r);
    LOCK(); machine_reset(); UNLOCK();
    pci_bios_place();
    cfg_wr(4, 2, 7);
    BAR = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    CHECK(drv_setup(FEAT_ALL) && dc32(0) == 200 * MBs, "a machine reset keeps the size");
    CHECK(!strncmp(r = ctl("disk grow hd 208"), "OK", 2) && vb.v.pci->irq_level && mr(0x800, 1) == 2 && mr(0x800, 1) == 0 && !vb.v.pci->irq_level,
          "MSI-X off: INTx and the ISR's configuration bit, cleared by the read: %s", r);
    /* above 2^32 sectors: both halves (a sparse image) */
    r = ctl("disk grow hd 3T");
    CHECK(!strncmp(r, "OK", 2) && dc32(0) == 0x80000000u && dc32(4) == 1, "3 TB: %08X %08X %s", dc32(4), dc32(0), r);
}

/* -virtio-blk-empty (a separate run: devices register once per process):
 * the hard disk stays on AHCI port 0, and 00:07.0 is a virtio-blk device
 * with an empty read-only disk, for Windows to install viostor on */
static int test_empty(void)
{
    ram_size = 32u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 1; g_hd_bus = -1;
    char a0[] = "vslop", a1[] = "-virtio-blk-empty";
    char *av[] = { a0, a1 };
    int i = 1;
    CHECK(vblk_option(2, av, &i) && i == 1 && g_vblk_empty == 1, "-virtio-blk-empty");
    int fd = open(g_img, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, (off_t)DSZ)) die("disk");
    close(fd);
    if (!disk_open(&hd, g_img, 1, 512)) die("open disk");
    hd_geom(&hd);
    legacy_devices_register();
    machine_reset();
    pci_bios_place();
    CHECK(hd_bus() == HD_BUS_AHCI && ahci.pci && ahci.p[0].ch.d[0].disk == &hd, "the hard disk stays on AHCI port 0");
    CHECK(cfg_rd(0, 4) == 0x10421AF4u && cfg_rd(0x2C, 4) == 0x11001AF4u, "1AF4:1042 (subsystem 1AF4:1100) at 00:07.0");
    CHECK(vb.disk && vb.disk != &hd, "not the hard disk behind it");
    cfg_wr(4, 2, 7);
    BAR = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    mw(0x00, 4, 0); uint32_t f0 = (uint32_t)mr(0x04, 4);
    mw(0x00, 4, 1); uint32_t f1 = (uint32_t)mr(0x04, 4);
    uint64_t f = f0 | (uint64_t)f1 << 32;
    CHECK((f & VBLK_F_RO) && !(f & (VBLK_F_DISCARD | VBLK_F_WRITE_ZEROES)), "read-only, no discard (%llx)", (unsigned long long)f);
    CHECK(dc32(0) == 0 && dc32(4) == 0, "capacity 0");
    CHECK(drv_setup((f & ~(uint64_t)VIRTIO_F_RING_EVENT_IDX) | VIRTIO_F_VERSION_1), "a driver sets it up");
    uint32_t d1[1] = { 512 }, d20[1] = { 20 }, ul;
    CHECK(req(VBLK_T_IN, 0, d1, 1, 1, NULL) == VBLK_S_IOERR, "a read: IOERR");
    CHECK(req(VBLK_T_OUT, 0, d1, 1, 0, NULL) == VBLK_S_IOERR, "a write: IOERR");
    CHECK(req(VBLK_T_IN, 0, NULL, 0, 1, &ul) == VBLK_S_OK, "IN of 0 bytes: OK");
    CHECK(req(VBLK_T_FLUSH, 0, NULL, 0, 1, NULL) == VBLK_S_OK, "FLUSH: OK");
    CHECK(req(VBLK_T_GET_ID, 0, d20, 1, 1, NULL) == VBLK_S_OK, "GET_ID: OK");
    CHECK(file_has(0, 4096, 0), "the hard disk's image untouched");
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[2], "empty")) {
        snprintf(g_img, sizeof g_img, "%s/disk.raw", argv[1]);
        return test_empty();
    }
    if (argc != 2) { fprintf(stderr, "usage: test_virtio_blk DIR [empty]\n"); return 2; }
    snprintf(g_img, sizeof g_img, "%s/disk.raw", argv[1]);
    fprintf(stderr, "-- option\n");   test_option();
    machine_up();
    fprintf(stderr, "-- identity\n"); test_identity();
    fprintf(stderr, "-- rw\n");       test_rw();
    fprintf(stderr, "-- commands\n"); test_cmds();
    fprintf(stderr, "-- hostile\n");  test_hostile();
    fprintf(stderr, "-- budget\n");   test_budget();
    fprintf(stderr, "-- full\n");     test_full();
    fprintf(stderr, "-- snapshot\n"); test_snapshot();
    fprintf(stderr, "-- grow\n");     test_grow();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
