// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_nvme.c - the NVMe controller (src/dev/dev_nvme.c, -hd-bus nvme)
 * driven through its registers like a guest driver, on the stub platform
 * (tests/control_stub.h), with a real image file whose writes fail when
 * the test says so:
 *   - -hd-bus nvme and -drive bus=nvme parsing; the disk on no other
 *     controller;
 *   - PCI identity (00:10.0, 1B36:0010, class 010802h; with -virtio-input
 *     its keyboard at 00:19.0, a second function at one address refused),
 *     MSI-X and PCI
 *     Express capabilities, CAP/VS, enabling with bad set-ups (CFS);
 *   - Identify (controller, namespace, lists, descriptors), Get Log Page,
 *     Set/Get Features (Number of Queues granted and fixed once queues
 *     exist), Asynchronous Event Requests and their limit, Abort;
 *   - queue creation and deletion, with every invalid parameter refused;
 *   - Read and Write through PRP1, PRP2 and PRP lists, page offsets that
 *     need the bounce buffer, checked against the file;
 *   - Flush, Write Zeroes (with and without deallocate), Dataset
 *     Management deallocate (holes in the file);
 *   - hostile commands: LBAs past the end and near 2^64, more than MDTS,
 *     PRP entries not page-aligned or outside RAM, bad namespaces, fused
 *     commands and SGLs, unknown opcodes, bad doorbell values, a full
 *     completion queue;
 *   - MSI-X per completion queue, INTx with INTMS/INTMC;
 *   - the per-doorbell budget (the rest from nvme_poll());
 *   - a full host drive: the write is held, the machine pauses, the retry
 *     and `resume` complete it with the data intact; -werror report; a
 *     controller reset while held;
 *   - snapshots: refused while held; the section round-trips; truncated,
 *     newer-layout and inconsistent sections are refused and change
 *     nothing;
 *   - shutdown (CC.SHN) and controller reset;
 *   - shadow doorbells (Doorbell Buffer Config) driven as Linux's nvme
 *     does: bad pages refused, the shadows' start values, an SQ ring per
 *     command and no CQ head ring with MSI-X, a batch found without a
 *     ring, a full CQ continued by the head's ring, a shadow value past
 *     the queue, INTx, snapshots (layout 2, hostile pages), reset; with
 *     a fake hypervisor that refuses doorbells (they exit as before);
 *   - doorbell events on a fake hypervisor that takes them: the I/O
 *     queues' 8 registers armed only while shadow doorbells are on and
 *     the BAR decoded, commands and a full CQ run from events with no
 *     exit, a command left unrung before a snapshot run after the load,
 *     a controller reset disarms; a doorbell thread racing the vCPU's
 *     register writes and BAR moves (for TSan).
 * tests/test_nvme.sh runs it under ASan and UBSan, and under TSan.
 */
#include <pthread.h>
/* a real, recursive device lock: the doorbell thread test needs one */
static pthread_mutex_t g_mtx;
#define STUB_OWN_LOCK
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
#define STUB_OWN_FILES
#include "control_stub.h"
#include "core/doorbell.h"
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ---- the fake hypervisor's doorbells (core/doorbell.h): which slot is
 * matched where; fk_ok = 0 refuses every one, as a platform without them */
static uint64_t fk_at[DOORBELL_MAX];
static int fk_ok, fk_bad;
static int fk_create(int slot) { (void)slot; return 1; }
static int fk_arm(int slot, uint64_t gpa)
{
    if (!fk_ok) return 0;
    if (fk_at[slot]) fk_bad++;
    fk_at[slot] = gpa;
    return 1;
}
static void fk_disarm(int slot, uint64_t gpa) { if (fk_at[slot] != gpa) fk_bad++; fk_at[slot] = 0; }
static int fk_pend(int slot) { (void)slot; return 0; }
static void fk_wake(void) { }
static const DoorbellPlat fk = { fk_create, fk_arm, fk_disarm, fk_pend, fk_wake };
static int fk_slot_at(uint64_t a) { for (int i = 0; i < DOORBELL_MAX; i++) if (fk_at[i] == a) return i; return -1; }
static int fk_armed(void) { int n = 0; for (int i = 0; i < DOORBELL_MAX; i++) n += fk_at[i] != 0; return n; }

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
static void file_fill(uint64_t lba, uint32_t bytes, int seed)
{
    uint8_t *b = malloc(bytes);
    for (uint32_t i = 0; i < bytes; i++) b[i] = pat(seed, lba * 512 + i);
    int fd = open(g_img, O_RDWR);
    if (fd < 0 || pwrite(fd, b, bytes, (off_t)(lba * 512)) != (ssize_t)bytes || fsync(fd)) die("fill");
    close(fd);
    free(b);
}

/* ------------------------------------------------------------ the driver */
static uint32_t cfg_rd_at(int slot, int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static uint32_t cfg_rd(int off, int sz) { return cfg_rd_at(NVME_SLOT, off, sz); }
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)NVME_SLOT << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint64_t BAR;
static uint64_t mr(uint32_t off, int sz) { return mmio_read(BAR + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(BAR + off, sz, v); }
static void g_put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g_get(uint64_t a, void *p, size_t n) { if (!gpa_read(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void p64(uint64_t a, uint64_t v) { g_put(a, &v, 8); }

#define ASQ  0x100000u               /* admin queues: 64 entries */
#define ACQ  0x102000u
#define AQN  64u
#define IOSQ 0x110000u               /* I/O queue 1: 256 entries */
#define IOCQ 0x118000u
#define IOQN 256u
#define PRPL 0x120000u               /* PRP lists, 4 pages */
#define IDB  0x130000u               /* Identify, logs, range lists */
#define BUF  0x400000u               /* data, up to 16 MB */
#define TAIL_SMALLQ 0x140000u        /* a small queue pair (QID 2) */

typedef struct { uint64_t base; uint32_t n, tail, head; int phase; } DQ;
static DQ dsq[NVME_NQ], dcq[NVME_NQ];
static uint16_t cid_next = 1;
typedef struct { uint32_t dw0; uint16_t sqhd, sqid, cid; int st; int dnr; } Cqe;

static void cmd_init(uint8_t *c, uint8_t opc, uint32_t nsid)
{
    memset(c, 0, 64);
    c[0] = opc;
    uint16_t cid = cid_next++;
    memcpy(c + 2, &cid, 2);
    memcpy(c + 4, &nsid, 4);
}
static void cdw(uint8_t *c, int n, uint32_t v) { memcpy(c + 4 * n, &v, 4); }
static void cprp(uint8_t *c, uint64_t p1, uint64_t p2) { memcpy(c + 24, &p1, 8); memcpy(c + 32, &p2, 8); }
static void post_only(int q, const uint8_t *c)
{
    g_put(dsq[q].base + (uint64_t)dsq[q].tail * 64, c, 64);
    dsq[q].tail = (dsq[q].tail + 1) % dsq[q].n;
}
static void ring(int q) { mw(0x1000 + 8u * (uint32_t)q, 4, dsq[q].tail); }
static int reap(int q, Cqe *e)
{
    uint8_t b[16];
    g_get(dcq[q].base + (uint64_t)dcq[q].head * 16, b, 16);
    uint32_t d3;
    memcpy(&d3, b + 12, 4);
    if ((int)(d3 >> 16 & 1) != dcq[q].phase) return 0;
    memcpy(&e->dw0, b, 4);
    uint32_t d2; memcpy(&d2, b + 8, 4);
    e->sqhd = (uint16_t)d2; e->sqid = (uint16_t)(d2 >> 16); e->cid = (uint16_t)d3;
    e->st = (int)(d3 >> 17 & 0x7FF); e->dnr = (int)(d3 >> 31);
    if (++dcq[q].head == dcq[q].n) { dcq[q].head = 0; dcq[q].phase ^= 1; }
    mw(0x1000 + 8u * (uint32_t)q + 4, 4, dcq[q].head);
    return 1;
}
/* one command on queue sq (completions on cq); its status, -1 = none */
static int run_cmd(int sq, int cq, const uint8_t *c, uint32_t *dw0)
{
    post_only(sq, c);
    ring(sq);
    Cqe e;
    if (!reap(cq, &e)) return -1;
    uint16_t cid; memcpy(&cid, c + 2, 2);
    if (e.cid != cid) return -2;
    if (e.sqid != sq || e.sqhd != dsq[sq].tail) return -3;
    if (e.st && !e.dnr) return -4;
    if (dw0) *dw0 = e.dw0;
    return e.st;
}
static int admin(const uint8_t *c, uint32_t *dw0) { return run_cmd(0, 0, c, dw0); }
static int nv_ready_t(void) { return (mr(0x1C, 4) & 3) == 1; }
#define ST_BAD_NS_T 0x0B
static int ctrl_enable(uint32_t aqa, uint64_t asq, uint64_t acq, uint32_t cc_extra)
{
    mw(0x14, 4, 0);
    mw(0x24, 4, aqa); mw(0x28, 8, asq); mw(0x30, 8, acq);
    mw(0x14, 4, 1u | 6u << 16 | 4u << 20 | cc_extra);
    return (int)mr(0x1C, 4);
}
static void drv_reset_state(void)
{
    memset(dsq, 0, sizeof dsq); memset(dcq, 0, sizeof dcq);
    dsq[0] = (DQ){ ASQ, AQN, 0, 0, 1 };
    dcq[0] = (DQ){ ACQ, AQN, 0, 0, 1 };
}
static int drv_up(void)
{
    static uint8_t z[0x8000];
    g_put(ACQ, z, AQN * 16);
    drv_reset_state();
    return ctrl_enable((AQN - 1) | (AQN - 1) << 16, ASQ, ACQ, 0) == 1;
}
static int create_cq(int qid, uint64_t base, uint32_t n, int ien, uint32_t iv, uint32_t extra)
{
    uint8_t c[64];
    static uint8_t z[0x4000];
    if (gpa_ptr(base, 16)) g_put(base, z, n * 16 < sizeof z ? n * 16 : sizeof z);
    cmd_init(c, 0x05, 0);
    cprp(c, base, 0);
    cdw(c, 10, (uint32_t)qid | (n - 1) << 16);
    cdw(c, 11, (extra ? extra : 1u) | (ien ? 2u : 0) | iv << 16);
    int st = admin(c, NULL);
    if (!st) dcq[qid] = (DQ){ base, n, 0, 0, 1 };
    return st;
}
static int create_sq(int qid, uint64_t base, uint32_t n, int cqid)
{
    uint8_t c[64];
    cmd_init(c, 0x01, 0);
    cprp(c, base, 0);
    cdw(c, 10, (uint32_t)qid | (n - 1) << 16);
    cdw(c, 11, 1u | (uint32_t)cqid << 16);
    int st = admin(c, NULL);
    if (!st) dsq[qid] = (DQ){ base, n, 0, 0, 1 };
    return st;
}
static int del_q(int opc, int qid)
{
    uint8_t c[64];
    cmd_init(c, (uint8_t)opc, 0);
    cdw(c, 10, (uint32_t)qid);
    return admin(c, NULL);
}
/* Read/Write of nlb blocks at slba with explicit PRPs on I/O queue 1 */
static int io(uint8_t opc, uint64_t slba, uint32_t nlb, uint64_t p1, uint64_t p2, uint32_t c12x)
{
    uint8_t c[64];
    cmd_init(c, opc, 1);
    cprp(c, p1, p2);
    cdw(c, 10, (uint32_t)slba); cdw(c, 11, (uint32_t)(slba >> 32));
    cdw(c, 12, (nlb - 1) | c12x);
    return run_cmd(1, 1, c, NULL);
}
/* PRPs for bytes at guest address a (dword-aligned): PRP2 a page or a list at PRPL */
static void make_prps(uint64_t a, uint64_t bytes, uint64_t *p1, uint64_t *p2)
{
    *p1 = a;
    uint64_t first = 4096 - (a & 4095);
    if (bytes <= first) { *p2 = 0; return; }
    uint64_t rest = bytes - first, pg = (a & ~4095ull) + 4096;
    if (rest <= 4096) { *p2 = pg; return; }
    uint64_t n = (rest + 4095) / 4096;
    for (uint64_t i = 0; i < n; i++) p64(PRPL + 8 * i, pg + 4096 * i);
    *p2 = PRPL;
}
static int rw(int wr, uint64_t slba, uint32_t nlb, uint64_t a)
{
    uint64_t p1, p2;
    make_prps(a, (uint64_t)nlb * 512, &p1, &p2);
    return io(wr ? 0x01 : 0x02, slba, nlb, p1, p2, 0);
}
static void fill_ram(uint64_t a, uint64_t lba, uint32_t bytes, int seed)
{
    uint8_t *g = gpa_ptr(a, bytes);
    for (uint32_t i = 0; i < bytes; i++) g[i] = pat(seed, lba * 512 + i);
}
static int ram_has(uint64_t a, uint64_t lba, uint32_t bytes, int seed)
{
    const uint8_t *g = gpa_ptr(a, bytes);
    for (uint32_t i = 0; i < bytes; i++) if (g[i] != (seed ? pat(seed, lba * 512 + i) : 0)) return 0;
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
    char a0[] = "vslop", a1[] = "-hd-bus", v1[] = "nvme";
    char *av[] = { a0, a1, v1 };
    int i = 1;
    CHECK(vblk_option(3, av, &i) && i == 2 && g_hd_bus == HD_BUS_NVME, "-hd-bus nvme");
    g_ahci = 1;
    CHECK(hd_bus() == HD_BUS_NVME, "-hd-bus nvme wins over -ahci");
    char err[200];
    CHECK(!drive_parse("x.iso,bus=nvme,media=cdrom", err, sizeof err) && strstr(err, "NVMe is for disks"), "a CD on NVMe refused: %s", err);
    CHECK(!drive_parse("x.img,bus=nvmx", err, sizeof err) && strstr(err, "nvme"), "bad bus names nvme: %s", err);
}

static void machine_up(void)
{
    ram_size = 32u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 1;                               /* the CD drives on AHCI; -hda on NVMe */
    g_hd_bus = HD_BUS_NVME;
    g_vinput = 1;                             /* its keyboard was at 00:10.0 too until 0.6.1 */
    int fd = open(g_img, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)DSZ)) die("disk");
    close(fd);
    if (!disk_open(&hd, g_img, 1, 512)) die("open disk");
    hd_geom(&hd);
    legacy_devices_register();
    machine_reset();
    pci_bios_place();
    cfg_wr(4, 2, 6);                          /* memory decoding, bus mastering */
    BAR = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
}
static int msix_cap(void)
{
    int at = (int)cfg_rd(0x34, 1), n = 0;
    while (at && n++ < 48) {
        if (cfg_rd(at, 1) == 0x11) return at;
        at = (int)cfg_rd(at + 1, 1);
    }
    return 0;
}
static void msix_on(int on)
{
    int at = msix_cap();
    cfg_wr(at + 2, 2, on ? (cfg_rd(at + 2, 2) | 0x8000) : (cfg_rd(at + 2, 2) & 0x7FFF));
    for (int v = 0; v < NVME_NVEC; v++) { mw(0x2000 + 16u * (uint32_t)v, 4, 0xFEE00000u); mw(0x2000 + 16u * (uint32_t)v + 8, 4, 0x40u + (uint32_t)v); mw(0x2000 + 16u * (uint32_t)v + 12, 4, 0); }
}

static void test_identity(void)
{
    CHECK(cfg_rd(0, 4) == 0x00101B36u, "1B36:0010 at 00:10.0 (%08X)", cfg_rd(0, 4));
    CHECK(cfg_rd(8, 4) >> 8 == 0x010802u, "class 010802h (%08X)", cfg_rd(8, 4));
    CHECK(cfg_rd(0x2C, 4) == 0x11001AF4u, "subsystem 1AF4:1100");
    CHECK((cfg_rd(0x10, 4) & 6) == 4 && BAR, "BAR0 64-bit memory, placed");
    CHECK(cfg_rd(0x3D, 1) == 1, "interrupt pin A");
    int at = msix_cap();
    CHECK(at && (cfg_rd(at + 2, 2) & 0x7FF) == NVME_NVEC - 1 && cfg_rd(at + 4, 4) == 0x2000u && cfg_rd(at + 8, 4) == 0x3000u,
          "MSI-X: %d vectors, table and PBA in BAR0", NVME_NVEC);
    int p = (int)cfg_rd(0x34, 1), pcie = 0;
    for (int n = 0; p && n < 48; n++, p = (int)cfg_rd(p + 1, 1)) if (cfg_rd(p, 1) == 0x10) pcie = p;
    CHECK(pcie && (cfg_rd(pcie + 2, 2) & 0xF) == 2 && (cfg_rd(pcie + 2, 2) >> 4 & 0xF) == 0, "PCI Express capability v2, endpoint");
    /* -virtio-input beside NVMe: the keyboard moves from 00:10.0 (NVMe's) to
     * 00:19.0, the tablet stays at 00:11.0; no other device sits on 19h */
    CHECK(cfg_rd_at(VIN_SLOT_KBD_NVME, 0, 4) == 0x10521AF4u, "virtio keyboard at 00:19.0 (%08X)", cfg_rd_at(VIN_SLOT_KBD_NVME, 0, 4));
    CHECK(cfg_rd_at(0x11, 0, 4) == 0x10521AF4u, "virtio tablet at 00:11.0 (%08X)", cfg_rd_at(0x11, 0, 4));
    {
        int n10 = 0;
        for (int i = 0; i < pci_nfns; i++) n10 += pci_fns[i].dev == NVME_SLOT;
        CHECK(n10 == 1, "one function at 00:10.x (%d)", n10);
    }
    {   /* a second function at a taken address is refused (die()), never hidden */
        fflush(NULL);
        pid_t pid = fork();
        if (pid == 0) {
            int nul = open("/dev/null", O_WRONLY);
            if (nul >= 0) dup2(nul, 2);
            pci_fn_new(NVME_SLOT, 0, 0x1AF4, 0x1052, 0x09800001u, 0x00);
            _exit(0);
        }
        int st = 0;
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && !(WIFEXITED(st) && WEXITSTATUS(st) == 0),
              "pci_fn_new() at a taken address dies (status %x)", st);
    }
    CHECK(ahci.pci && !ahci.p[0].ch.d[0].disk, "the disk is not on AHCI port 0");
    CHECK(!ata_ch[0].d[0].disk && !vb.v.pci, "nor on IDE or virtio-blk");
    uint64_t cap = mr(0x00, 8);
    CHECK((cap & 0xFFFF) == NVME_QSIZE_MAX - 1 && (cap >> 16 & 1) && (cap >> 24 & 0xFF) && (cap >> 37 & 1) &&
          !(cap >> 48 & 0xF) && !(cap >> 32 & 0xF), "CAP %016llx: MQES, CQR, TO, NVM, 4 KB pages, stride 4", (unsigned long long)cap);
    CHECK(mr(0x00, 4) == (uint32_t)cap && mr(0x04, 4) == (cap >> 32), "CAP in two dwords");
    CHECK(mr(0x08, 4) == 0x00010400u, "VS 1.4");
    CHECK(mr(0x1C, 4) == 0, "not ready before enabling");
}

static void test_enable(void)
{
    /* unusable set-ups: controller fatal status, nothing runs */
    CHECK(ctrl_enable(63 | 63 << 16, ASQ, ACQ, 1u << 7) == 2, "MPS 8 KB: CFS");
    CHECK(ctrl_enable(0 | 63 << 16, ASQ, ACQ, 0) == 2, "an admin SQ of one entry: CFS");
    CHECK(ctrl_enable(63 | 63 << 16, 0, ACQ, 0) == 2, "no ASQ: CFS");
    CHECK(ctrl_enable(63 | 63 << 16, ASQ, 0x7FFF000ull << 12, 0) == 2, "ACQ outside RAM: CFS");
    CHECK(ctrl_enable(63 | 63 << 16, ASQ, ACQ, 1u << 4) == 2, "another command set: CFS");
    mw(0x28, 4, ASQ | 0x123);
    CHECK((mr(0x28, 4) & 0xFFF) == 0, "ASQ's low 12 bits read as zero");
    mw(0x14, 4, 0);
    CHECK(mr(0x1C, 4) == 0, "a reset clears CFS");
    CHECK(drv_up(), "enabled: ready");
    mw(0x24, 4, 1);
    CHECK(mr(0x24, 4) == ((AQN - 1) | (AQN - 1) << 16), "AQA fixed while enabled");
}

static void test_admin(void)
{
    uint8_t c[64], b[4096];
    uint32_t dw0;
    /* Identify controller */
    cmd_init(c, 0x06, 0); cprp(c, IDB, 0); cdw(c, 10, 1);
    CHECK(admin(c, NULL) == 0, "Identify controller");
    g_get(IDB, b, 4096);
    CHECK(b[0] == 0x36 && b[1] == 0x1B && !memcmp(b + 4, "VSLOP-NV-0001", 13) && !memcmp(b + 24, "VirtualSlop NVMe Disk", 21),
          "VID, SN, MN");
    CHECK(b[77] == NVME_MDTS && b[512] == 0x66 && b[513] == 0x44 && b[516] == 1 && b[520] == 0x0C && b[525] == 1,
          "MDTS, SQES, CQES, NN, ONCS (DSM, Write Zeroes), VWC");
    CHECK(b[80] == 0 && b[81] == 4 && b[82] == 1 && b[259] == NVME_AER_MAX - 1 && !memcmp(b + 768, "nqn.", 4), "VER, AERL, SUBNQN");
    /* Identify namespace */
    cmd_init(c, 0x06, 1); cprp(c, IDB, 0); cdw(c, 10, 0);
    CHECK(admin(c, NULL) == 0, "Identify namespace 1");
    g_get(IDB, b, 4096);
    uint64_t nsze; memcpy(&nsze, b, 8);
    CHECK(nsze == DSZ / 512 && b[25] == 0 && b[26] == 0 && b[130] == 9, "NSZE %llu, one 512-byte format", (unsigned long long)nsze);
    CHECK(!memcmp(b + 104, "VSLOP-NVME", 10), "NGUID");
    cmd_init(c, 0x06, 2); cprp(c, IDB, 0);
    CHECK(admin(c, NULL) == ST_BAD_NS_T, "namespace 2: invalid");
    cmd_init(c, 0x06, 0); cprp(c, IDB, 0);
    CHECK(admin(c, NULL) == ST_BAD_NS_T, "namespace 0: invalid");
    /* lists */
    cmd_init(c, 0x06, 0); cprp(c, IDB, 0); cdw(c, 10, 2);
    CHECK(admin(c, NULL) == 0 && gpa_ptr(IDB, 8)[0] == 1 && !gpa_ptr(IDB, 8)[4], "active namespaces: 1");
    cmd_init(c, 0x06, 1); cprp(c, IDB, 0); cdw(c, 10, 2);
    CHECK(admin(c, NULL) == 0 && !gpa_ptr(IDB, 8)[0], "active namespaces after 1: none");
    cmd_init(c, 0x06, 1); cprp(c, IDB, 0); cdw(c, 10, 3);
    CHECK(admin(c, NULL) == 0 && gpa_ptr(IDB, 4)[0] == 2 && gpa_ptr(IDB, 4)[1] == 16, "descriptors: NGUID");
    cmd_init(c, 0x06, 0); cprp(c, IDB, 0); cdw(c, 10, 0x10);
    CHECK(admin(c, NULL) == 2, "CNS 10h: invalid field");
    /* Identify into two pages: PRP1 at an offset, PRP2 the next page */
    memset(gpa_ptr(IDB, 8192), 0, 8192);
    cmd_init(c, 0x06, 0); cprp(c, IDB + 4096 - 512, IDB + 8192); cdw(c, 10, 1);
    CHECK(admin(c, NULL) == 0 && gpa_ptr(IDB + 4096 - 512, 1)[0] == 0x36 && gpa_ptr(IDB + 8192 + 256, 1)[0] == 'n',
          "Identify across two pages");
    cmd_init(c, 0x06, 0); cprp(c, IDB + 4096 - 512, IDB + 8192 + 8); cdw(c, 10, 1);
    CHECK(admin(c, NULL) == 0x13, "PRP2 not page-aligned: PRP offset invalid");
    cmd_init(c, 0x06, 0); cprp(c, IDB + 2, 0); cdw(c, 10, 1);
    CHECK(admin(c, NULL) == 0x13, "PRP1 not dword-aligned: PRP offset invalid");
    cmd_init(c, 0x06, 0); cprp(c, 0x7FFFF000ull, 0); cdw(c, 10, 1);
    CHECK(admin(c, NULL) == 4, "outside RAM: data transfer error");
    /* logs */
    cmd_init(c, 0x02, 0xFFFFFFFFu); cprp(c, IDB, 0); cdw(c, 10, 2u | 127u << 16);
    CHECK(admin(c, NULL) == 0 && gpa_ptr(IDB, 4)[3] == 100, "SMART log: available spare 100%%");
    cmd_init(c, 0x02, 0xFFFFFFFFu); cprp(c, IDB, 0); cdw(c, 10, 3u | 127u << 16);
    CHECK(admin(c, NULL) == 0 && gpa_ptr(IDB, 4)[0] == 1, "firmware slot log");
    cmd_init(c, 0x02, 0xFFFFFFFFu); cprp(c, IDB, 0); cdw(c, 10, 1u | 15u << 16);
    CHECK(admin(c, NULL) == 0, "error log");
    cmd_init(c, 0x02, 0xFFFFFFFFu); cprp(c, IDB, 0); cdw(c, 10, 0x80u | 127u << 16);
    CHECK(admin(c, NULL) == 0x109, "unknown log: invalid log page");
    cmd_init(c, 0x02, 0xFFFFFFFFu); cprp(c, IDB, 0); cdw(c, 10, 2u | 0xFFFFu << 16); cdw(c, 11, 0xFFFF);
    CHECK(admin(c, NULL) == 2, "a 16 GB log read: invalid field");
    cmd_init(c, 0x02, 0xFFFFFFFFu); cprp(c, IDB, 0); cdw(c, 10, 2u | 3u << 16); cdw(c, 12, 4096);
    CHECK(admin(c, NULL) == 2, "an offset past the log: invalid field");
    /* features */
    cmd_init(c, 0x0A, 0); cdw(c, 10, 6);
    CHECK(admin(c, &dw0) == 0 && dw0 == 1, "volatile write cache on");
    cmd_init(c, 0x09, 0); cdw(c, 10, 7); cdw(c, 11, 15u | 15u << 16);
    CHECK(admin(c, &dw0) == 0 && dw0 == (NVME_IOQ_MAX - 1u) * 0x10001u, "16 queues asked, %d granted (%08X)", NVME_IOQ_MAX, dw0);
    cmd_init(c, 0x0A, 0); cdw(c, 10, 7);
    CHECK(admin(c, &dw0) == 0 && dw0 == (NVME_IOQ_MAX - 1u) * 0x10001u, "Get Number of Queues");
    cmd_init(c, 0x09, 0); cdw(c, 10, 7); cdw(c, 11, 0xFFFF);
    CHECK(admin(c, NULL) == 2, "65536 queues: invalid field");
    cmd_init(c, 0x09, 0); cdw(c, 10, 4); cdw(c, 11, 300);
    CHECK(admin(c, NULL) == 0, "temperature threshold set");
    cmd_init(c, 0x0A, 0); cdw(c, 10, 4);
    CHECK(admin(c, &dw0) == 0 && dw0 == 300, "temperature threshold read back (%u)", dw0);
    cmd_init(c, 0x09, 0); cdw(c, 10, 4); cdw(c, 11, 300u | 3u << 16);
    CHECK(admin(c, NULL) == 2, "a temperature sensor that is not there: invalid field");
    cmd_init(c, 0x09, 0); cdw(c, 10, 6u | 1u << 31); cdw(c, 11, 1);
    CHECK(admin(c, NULL) == 0x10D, "save: not saveable");
    cmd_init(c, 0x0A, 0); cdw(c, 10, 0x80);
    CHECK(admin(c, NULL) == 2, "unknown feature: invalid field");
    cmd_init(c, 0x0A, 0); cdw(c, 10, 6u | 3u << 8);
    CHECK(admin(c, &dw0) == 0 && dw0 == 2, "supported capabilities: changeable");
    cmd_init(c, 0x09, 0); cdw(c, 10, 9); cdw(c, 11, 99);
    CHECK(admin(c, NULL) == 2, "vector 99's configuration: invalid field");
    cmd_init(c, 0x09, 0); cdw(c, 10, 2); cdw(c, 11, 3);
    CHECK(admin(c, NULL) == 2, "power state 3: invalid field");
    /* other */
    cmd_init(c, 0x08, 0); cdw(c, 10, 0x10000);
    CHECK(admin(c, &dw0) == 0 && dw0 == 1, "Abort: not aborted");
    cmd_init(c, 0x80, 0);
    CHECK(admin(c, NULL) == 1, "unknown admin opcode");
    cmd_init(c, 0x06, 0); cdw(c, 10, 1); cprp(c, IDB, 0); c[1] = 0x40;
    CHECK(admin(c, NULL) == 2, "SGLs: invalid field");
    cmd_init(c, 0x06, 0); cdw(c, 10, 1); cprp(c, IDB, 0); c[1] = 0x01;
    CHECK(admin(c, NULL) == 2, "fused: invalid field");
    /* Asynchronous Event Requests: kept; past the limit refused */
    for (int i = 0; i < NVME_AER_MAX; i++) { cmd_init(c, 0x0C, 0); post_only(0, c); }
    ring(0);
    Cqe e;
    CHECK(!reap(0, &e) && nv.naer == NVME_AER_MAX, "AERs outstanding (%d)", nv.naer);
    cmd_init(c, 0x0C, 0);
    post_only(0, c); ring(0);
    CHECK(reap(0, &e) && e.st == 0x105, "one AER too many: limit exceeded (%03X)", e.st);
}

static void test_queues(void)
{
    CHECK(create_cq(0, IOCQ, IOQN, 1, 1, 0) == 0x101, "CQ 0: invalid queue id");
    CHECK(create_cq(NVME_IOQ_MAX + 1, IOCQ, IOQN, 1, 1, 0) == 0x101, "CQ past the granted count: invalid queue id");
    CHECK(create_cq(1, IOCQ, 1, 1, 1, 0) == 0x102, "CQ of 1 entry: invalid size");
    CHECK(create_cq(1, IOCQ, NVME_QSIZE_MAX + 1, 1, 1, 0) == 0x102, "CQ past MQES: invalid size");
    CHECK(create_cq(1, IOCQ, IOQN, 1, NVME_NVEC, 0) == 0x108, "vector %d: invalid interrupt vector", NVME_NVEC);
    CHECK(create_cq(1, IOCQ + 8, IOQN, 1, 1, 0) == 0x13, "unaligned CQ: PRP offset invalid");
    CHECK(create_cq(1, 0x7FFF000ull << 12, IOQN, 1, 1, 0) == 2, "CQ outside RAM: invalid field");
    CHECK(create_cq(1, IOCQ, IOQN, 1, 1, 2) == 2, "not contiguous: invalid field");
    CHECK(create_sq(1, IOSQ, IOQN, 1) == 0x100, "SQ on a CQ that is not there: completion queue invalid");
    CHECK(create_cq(1, IOCQ, IOQN, 1, 1, 0) == 0, "CQ 1");
    CHECK(create_cq(1, IOCQ, IOQN, 1, 1, 0) == 0x101, "CQ 1 again: invalid queue id");
    CHECK(create_sq(1, IOSQ, IOQN, 0) == 0x100, "SQ on the admin CQ: completion queue invalid");
    CHECK(create_sq(1, IOSQ, NVME_QSIZE_MAX + 1, 1) == 0x102, "SQ past MQES: invalid size");
    CHECK(create_sq(1, IOSQ, IOQN, 1) == 0, "SQ 1");
    uint8_t c[64];
    cmd_init(c, 0x09, 0); cdw(c, 10, 7); cdw(c, 11, 0);
    CHECK(admin(c, NULL) == 0x0C, "Number of Queues once queues exist: command sequence error");
    CHECK(del_q(0x04, 1) == 0x10C, "a CQ an SQ still uses: invalid queue deletion");
    CHECK(del_q(0x00, 3) == 0x101, "deleting an SQ that is not there");
    /* a second pair, QID 2, a CQ of 2 entries (room for one completion) */
    CHECK(create_cq(2, TAIL_SMALLQ, 2, 1, 2, 0) == 0 && create_sq(2, TAIL_SMALLQ + 0x1000, 4, 2) == 0, "queue pair 2");
    cmd_init(c, 0x00, 1); post_only(2, c);
    cmd_init(c, 0x00, 1); post_only(2, c);
    ring(2);
    Cqe e;
    CHECK(nv.cq[2].tail == 1 && nv.sq[2].head == 1, "a full CQ: one completion, the second command waits (head %u)", nv.sq[2].head);
    CHECK(reap(2, &e) && e.st == 0 && nv.sq[2].head == 2, "the CQ head doorbell makes room: the waiting command runs");
    CHECK(reap(2, &e) && e.st == 0, "its completion");
    CHECK(del_q(0x00, 2) == 0 && del_q(0x04, 2) == 0, "pair 2 deleted");
    dsq[2].n = 0;
    /* bad doorbells: ignored */
    mw(0x1000 + 8u * 1, 4, IOQN);                    /* tail = size */
    mw(0x1000 + 8u * 1 + 4, 4, 0xFFFFFFFFu);         /* CQ head far out */
    mw(0x1000 + 8u * 3, 4, 1);                       /* SQ 3: not there */
    mw(0x1000 + 8u * 40, 4, 1);                      /* past every queue */
    CHECK(nv.sq[1].tail == 0 && nv.cq[1].head == 0 && !nv.sq[3].on && nv_ready_t(), "bad doorbells ignored");
}

static void test_rw(void)
{
    struct { uint64_t lba; uint32_t nlb; uint64_t at; } t[] = {
        { 0, 8, BUF },                       /* PRP1 only, a page */
        { 100, 16, BUF },                    /* PRP1 + PRP2 */
        { 1000, 128, BUF },                  /* a PRP list (64 KB) */
        { 5000, 2048, BUF },                 /* MDTS: 1 MB, 256 pages */
        { 9000, 7, BUF + 0x200 },            /* an offset of whole sectors: direct */
        { 9100, 9, BUF + 0x204 },            /* an offset inside a sector: bounced */
        { 9300, 2047, BUF + 0x804 },         /* bounced, nearly 1 MB, 257 pages */
        { DSZ / 512 - 8, 8, BUF },           /* the last blocks */
    };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
        uint32_t bytes = t[i].nlb * 512;
        fill_ram(t[i].at, t[i].lba, bytes, 3 + (int)i);
        CHECK(rw(1, t[i].lba, t[i].nlb, t[i].at) == 0 && file_has(t[i].lba, bytes, 3 + (int)i), "write %zu: %u blocks at %llu", i,
              t[i].nlb, (unsigned long long)t[i].lba);
        memset(gpa_ptr(t[i].at, bytes), 0, bytes);
        CHECK(rw(0, t[i].lba, t[i].nlb, t[i].at) == 0 && ram_has(t[i].at, t[i].lba, bytes, 3 + (int)i), "read %zu back", i);
    }
    CHECK(!nv.bounced, "contiguous pages are merged: no bounce (%llu)", (unsigned long long)nv.bounced);
    /* pages apart, the first starting inside a sector: through the bounce buffer */
    {
        uint64_t lba = 9500, a = BUF + 0x204, b2 = BUF + 0x10000;
        uint32_t first = 4096 - 0x204;
        uint8_t *g1 = gpa_ptr(a, first), *g2 = gpa_ptr(b2, 4096 - first);
        for (uint32_t i = 0; i < 4096; i++) *(i < first ? &g1[i] : &g2[i - first]) = pat(14, lba * 512 + i);
        CHECK(io(0x01, lba, 8, a, b2, 0) == 0 && file_has(lba, 4096, 14) && nv.bounced == 1, "bounced write");
        memset(g1, 0, first); memset(g2, 0, 4096 - first);
        CHECK(io(0x02, lba, 8, a, b2, 0) == 0 && nv.bounced == 2, "bounced read");
        int ok = 1;
        for (uint32_t i = 0; i < 4096; i++) if ((i < first ? g1[i] : g2[i - first]) != pat(14, lba * 512 + i)) ok = 0;
        CHECK(ok, "the bounced read's data");
    }
    /* a chained PRP list: the list starts 8 bytes before a page's end */
    {
        uint64_t lba = 20000;
        uint32_t nlb = 64, bytes = nlb * 512;   /* 8 pages: PRP1 + 7 entries */
        fill_ram(BUF, lba, bytes, 21);
        uint64_t l0 = PRPL + 4096 - 8, l1 = PRPL + 8192;
        p64(l0, l1);                                       /* the only entry: the next list */
        for (int k = 0; k < 7; k++) p64(l1 + 8u * (uint32_t)k, BUF + 4096u * (uint32_t)(k + 1));
        CHECK(io(0x01, lba, nlb, BUF, l0, 0) == 0 && file_has(lba, bytes, 21), "a chained PRP list");
        p64(l0, l1 + 8);
        CHECK(io(0x01, lba, nlb, BUF, l0, 0) == 0x13, "a chained list not at a page start: PRP offset invalid");
    }
    /* FUA */
    unsigned f0 = stub_flushes;
    fill_ram(BUF, 30000, 4096, 22);
    uint64_t p1, p2;
    make_prps(BUF, 4096, &p1, &p2);
    CHECK(io(0x01, 30000, 8, p1, p2, 1u << 30) == 0 && stub_flushes == f0 + 1 && file_has(30000, 4096, 22), "FUA write: flushed");
}

static void test_cmds(void)
{
    uint8_t c[64];
    unsigned f0 = stub_flushes;
    cmd_init(c, 0x00, 1);
    CHECK(run_cmd(1, 1, c, NULL) == 0 && stub_flushes == f0 + 1, "Flush");
    cmd_init(c, 0x00, 0xFFFFFFFFu);
    CHECK(run_cmd(1, 1, c, NULL) == 0, "Flush of every namespace");
    /* Write Zeroes: written, and deallocated (a hole) */
    file_fill(40000, 65536, 5);
    CHECK(io(0x08, 40000, 64, 0, 0, 0) == 0 && file_has(40000, 32768, 0) && file_has(40064, 32768, 5), "Write Zeroes");
    uint64_t a0 = alloc_of();
    CHECK(io(0x08, 40064, 64, 0, 0, 1u << 25) == 0 && file_has(40064, 32768, 0) && alloc_of() < a0, "Write Zeroes, deallocate: a hole");
    CHECK(io(0x08, DSZ / 512 - 1, 2, 0, 0, 0) == 0x80, "Write Zeroes past the end: LBA out of range");
    /* Dataset Management */
    file_fill(50000, 1u << 20, 6);
    a0 = alloc_of();
    uint8_t r[48] = { 0 };
    uint32_t n0 = 1024, n1 = 1024; uint64_t s0 = 50000, s1 = 50000 + 1024;
    memcpy(r + 4, &n0, 4); memcpy(r + 8, &s0, 8); memcpy(r + 20, &n1, 4); memcpy(r + 24, &s1, 8);   /* range 2: 0 blocks */
    g_put(IDB, r, sizeof r);
    cmd_init(c, 0x09, 1); cprp(c, IDB, 0); cdw(c, 10, 2); cdw(c, 11, 4);
    CHECK(run_cmd(1, 1, c, NULL) == 0 && alloc_of() + (1u << 20) - (64u << 10) <= a0, "deallocate: 1 MB back to the host");
    CHECK(file_has(50000, 1u << 20, 0), "deallocated blocks read zeros (raw image)");
    file_fill(50000, 4096, 7);
    uint64_t far = DSZ / 512 - 4; n1 = 8;
    memcpy(r + 20, &n1, 4); memcpy(r + 24, &far, 8);
    g_put(IDB, r, sizeof r);
    cmd_init(c, 0x09, 1); cprp(c, IDB, 0); cdw(c, 10, 1); cdw(c, 11, 4);
    CHECK(run_cmd(1, 1, c, NULL) == 0x80 && file_has(50000, 4096, 7), "a range past the end: refused, none applied");
    far = UINT64_MAX - 2;
    memcpy(r + 24, &far, 8); g_put(IDB, r, sizeof r);
    cmd_init(c, 0x09, 1); cprp(c, IDB, 0); cdw(c, 10, 1); cdw(c, 11, 4);
    CHECK(run_cmd(1, 1, c, NULL) == 0x80, "a range near 2^64: refused");
    cmd_init(c, 0x09, 1); cprp(c, IDB, 0); cdw(c, 10, 1); cdw(c, 11, 1);
    CHECK(run_cmd(1, 1, c, NULL) == 0 && file_has(50000, 4096, 7), "hints only: nothing done");
    cmd_init(c, 0x09, 1); cprp(c, 0x7FFFF000ull, 0); cdw(c, 10, 255); cdw(c, 11, 4);
    CHECK(run_cmd(1, 1, c, NULL) == 4, "a range list outside RAM: data transfer error");
}

static void test_hostile(void)
{
    uint64_t p1, p2;
    make_prps(BUF, 4096, &p1, &p2);
    CHECK(io(0x02, DSZ / 512 - 4, 8, p1, p2, 0) == 0x80, "past the end: LBA out of range");
    CHECK(io(0x02, UINT64_MAX - 3, 8, p1, p2, 0) == 0x80, "an LBA near 2^64: LBA out of range");
    CHECK(io(0x02, 0, 2049, BUF, PRPL, 0) == 2, "past MDTS: invalid field");
    CHECK(io(0x02, 0, 65535 + 1, BUF, PRPL, 0) == 2, "NLB 65536 (32 MB): invalid field");
    make_prps(BUF, 65536, &p1, &p2);
    p64(PRPL + 8, BUF + 0x2010);
    CHECK(io(0x02, 0, 128, p1, p2, 0) == 0x13, "a list entry not page-aligned: PRP offset invalid");
    p64(PRPL + 8, 0x7FFF0000ull);
    CHECK(io(0x02, 0, 128, p1, p2, 0) == 4, "a page outside RAM: data transfer error");
    p64(PRPL + 8, (uint64_t)ram_size - 4096);
    CHECK(io(0x02, 0, 128, p1, p2, 0) == 0, "the last page of RAM: fine");
    CHECK(io(0x02, 0, 128, p1, 0x7FFFF000ull, 0) == 4, "a list outside RAM: data transfer error");
    CHECK(io(0x02, 0, 128, p1, PRPL + 4, 0) == 0x13, "a list not 8-byte aligned: PRP offset invalid");
    CHECK(io(0x02, 0, 8, BUF + 1, 0, 0) == 0x13, "PRP1 not dword-aligned");
    CHECK(io(0x02, 0, 16, BUF, BUF + 0x1100, 0) == 0x13, "PRP2 page not page-aligned");
    CHECK(io(0x02, 0, 8, UINT64_MAX - 0xFFF, 0, 0) == 4, "PRP1 near 2^64: data transfer error");
    uint8_t c[64];
    cmd_init(c, 0x02, 2); cprp(c, BUF, 0);
    CHECK(run_cmd(1, 1, c, NULL) == 0x0B, "namespace 2: invalid namespace");
    cmd_init(c, 0x02, 0xFFFFFFFFu); cprp(c, BUF, 0);
    CHECK(run_cmd(1, 1, c, NULL) == 0x0B, "a read of every namespace: invalid namespace");
    cmd_init(c, 0x7F, 1);
    CHECK(run_cmd(1, 1, c, NULL) == 1, "unknown I/O opcode");
    cmd_init(c, 0x02, 1); cprp(c, BUF, 0); c[1] = 0x80;
    CHECK(run_cmd(1, 1, c, NULL) == 2, "SGLs: invalid field");
    cmd_init(c, 0x05, 1);
    CHECK(run_cmd(1, 1, c, NULL) == 1, "Compare (not offered): invalid opcode");
    CHECK(nv_ready_t(), "still running");
}

static void test_irq(void)
{
    uint8_t c[64];
    msix_on(1);
    unsigned m0 = stub_msi_n;
    cmd_init(c, 0x00, 1);
    CHECK(run_cmd(1, 1, c, NULL) == 0 && stub_msi_n == m0 + 1 && stub_msi_data == 0x41, "MSI-X: queue 1's vector 1 (%u, %X)",
          stub_msi_n - m0, stub_msi_data);
    cmd_init(c, 0x0A, 0); cdw(c, 10, 6);
    CHECK(admin(c, NULL) == 0 && stub_msi_n == m0 + 2 && stub_msi_data == 0x40, "the admin queue's vector 0");
    mw(0x2000 + 16 + 12, 4, 1);                       /* vector 1 masked */
    cmd_init(c, 0x00, 1);
    CHECK(run_cmd(1, 1, c, NULL) == 0 && stub_msi_n == m0 + 2, "masked: pending");
    mw(0x2000 + 16 + 12, 4, 0);
    CHECK(stub_msi_n == m0 + 3 && stub_msi_data == 0x41, "unmasked: sent");
    msix_on(0);
    /* INTx: the line follows unconsumed completions, INTMS masks it */
    cmd_init(c, 0x00, 1);
    post_only(1, c); ring(1);
    CHECK(nv.pci->irq_level == 1, "INTx: up with a completion waiting");
    mw(0x0C, 4, 1);
    CHECK(nv.pci->irq_level == 0 && mr(0x0C, 4) == 1, "INTMS: masked");
    mw(0x10, 4, 1);
    CHECK(nv.pci->irq_level == 1 && mr(0x10, 4) == 0, "INTMC: unmasked");
    Cqe e;
    CHECK(reap(1, &e) && e.st == 0 && nv.pci->irq_level == 0, "consumed: down");
    msix_on(1);
}

static void test_budget(void)
{
    /* 40 reads of 1 MB in one doorbell: 32 MB now, the rest from the poll */
    uint64_t p1, p2;
    make_prps(BUF, 1u << 20, &p1, &p2);
    for (int i = 0; i < 40; i++) {
        uint8_t c[64];
        cmd_init(c, 0x02, 1); cprp(c, p1, p2); cdw(c, 12, 2047);
        post_only(1, c);
    }
    uint32_t h0 = nv.sq[1].head;
    ring(1);
    uint32_t done = (nv.sq[1].head + IOQN - h0) % IOQN;
    const char *why;
    CHECK(done == 32 && nv.more && nvme_busy(&why), "one doorbell: %u of 40 (32 MB), the rest waits", done);
    nvme_poll();
    int n = 0;
    Cqe e;
    while (reap(1, &e)) n += e.st == 0;
    CHECK(n == 40 && !nv.more && !nvme_busy(&why), "the poll: all 40 (%d)", n);
}

static void test_full(void)
{
    ctl_make_token();
    ctl_conn_init(&conn, stub_send, 0);
    ctl(ctl_cfg.token);
    g_disk_reserve = 0;
    uint64_t lba = 60000;
    Cqe e;
    uint8_t c[64];
    uint64_t p1, p2;
    make_prps(BUF, 65536, &p1, &p2);
    /* the drive is full: held, paused, said so */
    fill_ram(BUF, lba, 65536, 8);
    pw_all_fail = 1;
    CHECK(io(0x01, lba, 128, p1, p2, 0) == -1, "full: not completed");
    CHECK(nv.held && disk_hold == DG_FULL, "held, the machine pausing");
    CHECK(ctl_park_step(0, 0) == 1, "CPU 0 parks");
    const char *st = ctl("stat");
    CHECK(strstr(st, "paused 1") && strstr(st, "disk: PAUSED: host disk full writing"), "stat: %.200s", st);
    const char *why;
    CHECK(nvme_busy(&why) && !snap_dev_check(), "no snapshot while held");
    /* a command behind it waits */
    cmd_init(c, 0x00, 1); post_only(1, c); ring(1);
    CHECK(!reap(1, &e), "a flush behind the held write waits");
    later(6); disk_guard_park();
    CHECK(nv.held && disk_hold == DG_FULL && !reap(1, &e), "retried while full: still held");
    pw_all_fail = 0;
    later(6); disk_guard_park();
    CHECK(!nv.held && !disk_hold && file_has(lba, 65536, 8), "space again: written");
    int got = 0;
    while (reap(1, &e)) got += e.st == 0;
    CHECK(got == 2, "both completed without an error (%d)", got);
    ctl_park_step(0, 0);
    /* resume by hand */
    fill_ram(BUF, lba, 65536, 9);
    pw_fail_once = 1;
    CHECK(io(0x01, lba, 128, p1, p2, 0) == -1 && nv.held && disk_hold, "one failed write: held");
    CHECK(strstr(ctl("resume"), "OK resuming"), "resume");
    disk_guard_park();
    CHECK(!nv.held && !disk_hold && reap(1, &e) && e.st == 0 && file_has(lba, 65536, 9), "resume: written");
    ctl_park_step(0, 0);
    /* a held flush */
    stub_flush_fail = 1;
    cmd_init(c, 0x00, 1);
    CHECK(run_cmd(1, 1, c, NULL) == -1 && nv.held, "a flush the host refuses: held");
    stub_flush_fail = 0;
    later(6); disk_guard_park();
    CHECK(!nv.held && reap(1, &e) && e.st == 0, "the flush done on the retry");
    ctl_park_step(0, 0);
    /* -werror report: a write fault, no pause */
    g_werror_stop = 0; pw_all_fail = 1;
    CHECK(io(0x01, lba, 128, p1, p2, 0) == 0x280 && !disk_hold, "-werror report: write fault");
    g_werror_stop = 1; pw_all_fail = 0;
    /* Write Zeroes held the same way */
    pw_all_fail = 1;
    CHECK(io(0x08, lba, 64, 0, 0, 0) == -1 && nv.held, "Write Zeroes held");
    pw_all_fail = 0;
    later(6); disk_guard_park();
    CHECK(!nv.held && reap(1, &e) && e.st == 0 && file_has(lba, 32768, 0), "Write Zeroes done on the retry");
    ctl_park_step(0, 0);
    /* below the reserve */
    g_disk_reserve = 2048ull << 20; stub_free = 1000ull << 20; hd.fs_at = 0;
    fill_ram(BUF, lba, 65536, 10);
    io(0x01, lba, 128, p1, p2, 0);
    CHECK(nv.held && disk_hold == DG_SPACE && file_has(lba, 32768, 0), "below the reserve: held, nothing written");
    stub_free = 3000ull << 20;
    later(3); disk_guard_park();
    CHECK(!nv.held && !disk_hold && reap(1, &e) && file_has(lba, 65536, 10), "space back: resumed by itself");
    ctl_park_step(0, 0);
    stub_free = UINT64_MAX; g_disk_reserve = 0;
    /* while a write is held the admin queue waits too; a controller reset drops the write */
    pw_all_fail = 1;
    fill_ram(BUF, lba, 65536, 11);
    io(0x01, lba, 128, p1, p2, 0);
    CHECK(nv.held, "held again");
    cmd_init(c, 0x00, 0); cdw(c, 10, 1);
    CHECK(admin(c, NULL) == -1 && nv.sq[1].on, "Delete SQ waits behind the held write");
    pw_all_fail = 0;
    mw(0x14, 4, 0);
    CHECK(!nv.held && !mr(0x1C, 4) && !nv.sq[1].on, "a controller reset drops it and the queues");
    later(6); disk_guard_park();
    CHECK(!disk_hold && file_has(lba, 65536, 10), "nothing written after the reset");
    ctl_park_step(0, 0);
}

/* the section's body (past tag and length) */
static SnapBuf save_body(void) { SnapBuf b = { 0 }; snap_save_nvme(&b); return b; }
static void test_snapshot(void)
{
    const char *why;
    CHECK(drv_up(), "up again");
    uint8_t c[64];
    cmd_init(c, 0x09, 0); cdw(c, 10, 7); cdw(c, 11, 1u | 1u << 16);
    CHECK(admin(c, NULL) == 0, "two queues");
    CHECK(create_cq(1, IOCQ, IOQN, 1, 1, 0) == 0 && create_sq(1, IOSQ, IOQN, 1) == 0, "queue pair 1");
    cmd_init(c, 0x0C, 0); post_only(0, c); ring(0);
    for (int i = 0; i < 5; i++) { fill_ram(BUF, 70000, 4096, 12); CHECK(rw(1, 70000, 8, BUF) == 0, "a write"); }
    CHECK(!nvme_busy(&why) && snap_dev_check(), "idle: a snapshot may be taken");
    SnapBuf b = save_body();
    CHECK(b.n > 40, "section written (%zu bytes)", b.n);
    SnapRd r = { b.p + 12, b.n - 12, 0, 0 };
    struct nvme_state before = nv;
    CHECK(snap_load_nvme(&r, 0) && !r.bad, "checks");
    nv.sq[1].head = nv.sq[1].tail = 3; nv.cq[1].tail = 9; nv.naer = 0; nv.f_tmp_over = 1;
    r.i = 0;
    CHECK(snap_load_nvme(&r, 1), "applies");
    CHECK(!memcmp(nv.sq, before.sq, sizeof nv.sq) && !memcmp(nv.cq, before.cq, sizeof nv.cq) && nv.naer == 1 &&
          nv.f_tmp_over == before.f_tmp_over && nv.cc == before.cc && nv.nsq == 2, "the state is back");
    nvme_poll();
    fill_ram(BUF, 70100, 4096, 13);
    CHECK(rw(1, 70100, 8, BUF) == 0 && file_has(70100, 4096, 13), "and it runs on");
    /* every truncation refused, nothing applied */
    b = save_body();
    struct nvme_state ref = nv;
    int bad = 0;
    for (size_t k = 12; k < b.n; k++) {
        SnapRd t = { b.p + 12, k - 12, 0, 0 };
        if (snap_load_nvme(&t, 1)) bad++;
    }
    CHECK(!bad && !memcmp(nv.sq, ref.sq, sizeof nv.sq), "every truncated section refused (%d loaded)", bad);
    /* a newer layout */
    uint8_t ver0 = b.p[12];
    CHECK(ver0 == 1, "without shadow doorbells: layout 1, which older vslops read (%u)", ver0);
    b.p[12] = NVME_SNAP_VERSION + 1;
    r = (SnapRd){ b.p + 12, b.n - 12, 0, 0 };
    CHECK(!snap_load_nvme(&r, 1) && strstr(snap_err, "layout"), "a newer layout refused: %s", snap_err);
    b.p[12] = ver0;
    /* inconsistent values: one byte at a time pushed to a hostile value
     * must be either refused or describe a state that still checks out */
    int applied_bad = 0;
    for (size_t k = 14; k < b.n; k++) {
        uint8_t keep = b.p[k];
        static const uint8_t vals[] = { 0xFF, 0x80, 0x01, 0x00, 0x13 };
        for (size_t v = 0; v < sizeof vals; v++) {
            if (vals[v] == keep) continue;
            b.p[k] = vals[v];
            r = (SnapRd){ b.p + 12, b.n - 12, 0, 0 };
            if (snap_load_nvme(&r, 1)) {
                for (int q = 0; q < NVME_NQ; q++) {
                    const NvmeSq *s = &nv.sq[q]; const NvmeCq *cq = &nv.cq[q];
                    if (s->on && (s->head >= s->size || s->tail >= s->size || s->size > NVME_AQSIZE_MAX || !nv.cq[s->cqid].on ||
                                  !gpa_ptr(s->base, (uint64_t)s->size * 64)))
                        applied_bad++;
                    if (cq->on && (cq->head >= cq->size || cq->tail >= cq->size || cq->iv >= NVME_NVEC ||
                                   !gpa_ptr(cq->base, (uint64_t)cq->size * 16)))
                        applied_bad++;
                }
                if (nv.naer > NVME_AER_MAX || nv.nsq < 1 || nv.nsq > NVME_IOQ_MAX) applied_bad++;
            }
        }
        b.p[k] = keep;
    }
    CHECK(!applied_bad, "no hostile byte loads an impossible state (%d)", applied_bad);
    r = (SnapRd){ b.p + 12, b.n - 12, 0, 0 };
    CHECK(snap_load_nvme(&r, 1), "the good one loads again");
    /* another disk size */
    hd.nsec++;
    r.i = 0;
    CHECK(!snap_load_nvme(&r, 0) && strstr(snap_err, "size"), "another disk size refused");
    hd.nsec--;
    /* a machine without the controller */
    uint8_t none[2] = { NVME_SNAP_VERSION, 0 };
    SnapRd r0 = { none, 2, 0, 0 };
    CHECK(!snap_load_nvme(&r0, 0) && strstr(snap_err, "-hd-bus nvme"), "taken without -hd-bus nvme: refused here");
    CHECK(snap_nvme_needed() != NULL, "an old snapshot (no section) is refused on this machine");
    free(b.p);
    nvme_poll();
    CHECK(rw(0, 70100, 8, BUF) == 0 && ram_has(BUF, 70100, 4096, 13), "still works");
}

static void test_shutdown(void)
{
    unsigned f0 = stub_flushes;
    mw(0x14, 4, (uint32_t)mr(0x14, 4) | 1u << 14);
    CHECK((mr(0x1C, 4) >> 2 & 3) == 2 && stub_flushes > f0, "shutdown: flushed, SHST complete");
    mw(0x14, 4, 0);
    CHECK(mr(0x1C, 4) == 0 && !nv.sq[0].on, "reset: not ready, no queues");
    mw(0x1000, 4, 1);
    CHECK(mr(0x1C, 4) == 0, "a doorbell while disabled is ignored");
    CHECK(drv_up() && (mr(0x1C, 4) >> 2 & 3) == 0, "enabled again: SHST normal");
}

/* ---- shadow doorbells (Doorbell Buffer Config), as Linux's nvme uses them */
#define SDB  0x160000u               /* shadow doorbells */
#define SEI  0x161000u               /* EventIdx */
#define SCQ2 0x170000u               /* queue pair 2: a CQ of 4, an SQ of 16 */
#define SSQ2 0x171000u
static unsigned sh_rings_sq, sh_rings_cq;
static uint32_t g32(uint64_t a) { uint32_t v; g_get(a, &v, 4); return v; }
static void s32(uint64_t a, uint32_t v) { g_put(a, &v, 4); }
static int need_event(uint16_t ei, uint16_t nw, uint16_t old) { return (uint16_t)(nw - ei - 1) < (uint16_t)(nw - old); }
/* Linux's nvme_dbbuf_update_and_check_event(): the shadow, then the register only past the EventIdx */
/* ... a register the fake hypervisor matches signals its slot instead of exiting */
static void sh_db(int idx, uint32_t v)
{
    uint16_t old = (uint16_t)g32(SDB + 4u * (uint32_t)idx);
    s32(SDB + 4u * (uint32_t)idx, v);
    if (need_event((uint16_t)g32(SEI + 4u * (uint32_t)idx), (uint16_t)v, old)) {
        int sl = fk_slot_at(BAR + 0x1000 + 4u * (uint32_t)idx);
        if (sl >= 0) { doorbell_signal(sl); doorbell_run(0); }
        else mw(0x1000 + 4u * (uint32_t)idx, 4, v);
        if (idx & 1) sh_rings_cq++; else sh_rings_sq++;
    }
}
static void sh_ring(int q) { sh_db(2 * q, dsq[q].tail); }
static int sh_reap(int q, Cqe *e)
{
    uint8_t b[16];
    g_get(dcq[q].base + (uint64_t)dcq[q].head * 16, b, 16);
    uint32_t d3; memcpy(&d3, b + 12, 4);
    if ((int)(d3 >> 16 & 1) != dcq[q].phase) return 0;
    e->cid = (uint16_t)d3; e->st = (int)(d3 >> 17 & 0x7FF);
    if (++dcq[q].head == dcq[q].n) { dcq[q].head = 0; dcq[q].phase ^= 1; }
    return 1;
}
/* every completion waiting on q, then the head through the shadow; how many */
static int sh_reap_all(int q, int *errs)
{
    Cqe e;
    int n = 0;
    while (sh_reap(q, &e)) { n++; if (e.st && errs) (*errs)++; }
    if (n) sh_db(2 * q + 1, dcq[q].head);
    return n;
}
static int dbbuf_cmd(uint64_t dbs, uint64_t eis)
{
    uint8_t c[64];
    cmd_init(c, 0x7C, 0);
    cprp(c, dbs, eis);
    return admin(c, NULL);
}
static void test_shadow(void)
{
    uint8_t c[64];
    static uint8_t z[8192];
    CHECK(drv_up(), "up again");
    cmd_init(c, 0x06, 0); cprp(c, IDB, 0); cdw(c, 10, 1);
    CHECK(admin(c, NULL) == 0 && (g32(IDB + 256) & 0x100), "Identify: OACS says Doorbell Buffer Config");
    cmd_init(c, 0x09, 0); cdw(c, 10, 7); cdw(c, 11, 1u | 1u << 16);
    CHECK(admin(c, NULL) == 0, "two queue pairs");
    CHECK(create_cq(1, IOCQ, IOQN, 1, 1, 0) == 0 && create_sq(1, IOSQ, IOQN, 1) == 0, "queue pair 1");
    /* refused: not page-aligned, outside RAM, none */
    CHECK(dbbuf_cmd(SDB + 8, SEI) == 2 && dbbuf_cmd(SDB, 0x7FFFF000ull) == 2 && dbbuf_cmd(0, SEI) == 2 && !nv.dbs,
          "Doorbell Buffer Config with a bad page: Invalid Field, still off");
    /* a command first, so queue 1's tail is not 0 when they come on */
    cmd_init(c, 0x00, 1);
    CHECK(run_cmd(1, 1, c, NULL) == 0, "a flush the old way");
    memset(z, 0xEE, sizeof z);
    g_put(SDB, z, 8192);                      /* junk: the controller writes what it uses */
    CHECK(dbbuf_cmd(SDB, SEI) == 0 && nv.dbs == SDB && nv.eis == SEI, "Doorbell Buffer Config taken");
    CHECK(g32(SDB + 8) == dsq[1].tail && g32(SDB + 12) == dcq[1].head && g32(SEI + 8) == dsq[1].tail &&
          g32(SEI + 12) == nv.cq[1].tail, "the shadows start at the queues' values, EventIdx at the tails (%u %u %u %u)",
          g32(SDB + 8), g32(SDB + 12), g32(SEI + 8), g32(SEI + 12));
    CHECK(g32(SDB) == 0xEEEEEEEEu && g32(SDB + 4) == 0xEEEEEEEEu, "the admin queue's shadows left alone");
    /* single commands with MSI-X: each one rings its SQ once, the CQ head never */
    uint64_t ex_cq0 = nv.st.ex_cq, ex_sq0 = nv.st.ex_sq;
    unsigned m0 = stub_msi_n;
    sh_rings_sq = sh_rings_cq = 0;
    int done = 0, errs = 0;
    for (int i = 0; i < 600; i++) {               /* past the 256-entry rings' wrap, twice */
        cmd_init(c, 0x00, 1);
        post_only(1, c);
        sh_ring(1);
        done += sh_reap_all(1, &errs);
    }
    CHECK(done == 600 && !errs, "600 commands done (%d, %d errors)", done, errs);
    CHECK(sh_rings_sq == 600 && nv.st.ex_sq - ex_sq0 == 600, "an SQ ring each (%u)", sh_rings_sq);
    CHECK(sh_rings_cq <= 3 && nv.st.ex_cq - ex_cq0 == sh_rings_cq, "CQ head rings: %u of 600 (at most one per wrap)", sh_rings_cq);
    CHECK(stub_msi_n - m0 == 600, "an interrupt each (%u)", stub_msi_n - m0);
    CHECK(fk_armed() == 0 && nv.st.db_ev == 0, "the platform refused the doorbells: they exited");
    /* a batch the guest wrote into the shadow without ringing is found by the next pass */
    for (int i = 0; i < 3; i++) { cmd_init(c, 0x00, 1); post_only(1, c); }
    s32(SDB + 8, dsq[1].tail);                    /* no ring */
    CHECK(sh_reap_all(1, NULL) == 0, "not run yet");
    cmd_init(c, 0x0A, 0); cdw(c, 10, 6);
    CHECK(admin(c, NULL) == 0 && sh_reap_all(1, NULL) == 3, "an admin doorbell's pass ran them too");
    /* a full completion queue: the guest's next head rings, the rest then runs */
    s32(SDB + 16, 0); s32(SDB + 20, 0);           /* as Linux's zeroed buffer */
    CHECK(create_cq(2, SCQ2, 4, 1, 2, 0) == 0 && create_sq(2, SSQ2, 16, 2) == 0, "queue pair 2: CQ of 4");
    CHECK(g32(SEI + 16) == 0, "a new SQ's EventIdx: 0, its first command rings");
    sh_rings_sq = sh_rings_cq = 0;
    for (int i = 0; i < 7; i++) { cmd_init(c, 0x00, 1); post_only(2, c); }
    sh_ring(2);
    CHECK(sh_rings_sq == 1 && nv.sq[2].head == 3, "one ring: 3 run, the CQ full (head %u)", nv.sq[2].head);
    CHECK(g32(SEI + 20) == nv.cq[2].head, "full: the CQ's EventIdx is its head");
    done = sh_reap_all(2, NULL);
    CHECK(done == 3 && sh_rings_cq == 1 && nv.sq[2].head == 6, "the head moved: it rang, 3 more ran (%d, %u, %u)",
          done, sh_rings_cq, nv.sq[2].head);
    done = sh_reap_all(2, NULL);                  /* 3, the head rings again (full), the last one runs */
    done += sh_reap_all(2, NULL);
    CHECK(done == 4 && sh_rings_cq == 2, "then the last one (%d, %u)", done, sh_rings_cq);
    CHECK(nv.sq[2].head == nv.sq[2].tail, "all 7 taken");
    /* the guest's shadow tail past the queue: ignored */
    s32(SDB + 16, 99);
    mw(0x1000 + 16, 4, dsq[2].tail);              /* a ring: the shadow would overrule its value */
    CHECK(nv_ready_t() && nv.sq[2].tail == dsq[2].tail && nv.sq[2].head == dsq[2].tail,
          "a shadow tail past the queue ignored, nothing run, still running (tail %u)", nv.sq[2].tail);
    s32(SDB + 16, dsq[2].tail);
    /* INTx: the line follows the head, so the head always rings */
    msix_on(0);
    sh_rings_cq = 0;
    cmd_init(c, 0x00, 1); post_only(1, c); sh_ring(1);
    CHECK(nv.pci->irq_level == 1 && g32(SEI + 12) == nv.cq[1].head, "INTx: up; EventIdx at the head");
    CHECK(sh_reap_all(1, NULL) == 1 && sh_rings_cq == 1 && nv.pci->irq_level == 0, "consumed: rang, down");
    msix_on(1);
    /* snapshots: layout 2 while on, round trip */
    const char *why;
    nvme_poll();                                  /* the configuration write asked the poll to look */
    CHECK(!nvme_busy(&why), "idle (%s)", nvme_busy(&why) ? why : "");
    SnapBuf b = save_body();
    CHECK(b.n > 14 && b.p[12] == 2, "layout 2 with shadow doorbells (%u)", b.n > 12 ? b.p[12] : 0);
    nv.dbs = nv.eis = 0;
    SnapRd r = { b.p + 12, b.n - 12, 0, 0 };
    CHECK(snap_load_nvme(&r, 1) && nv.dbs == SDB && nv.eis == SEI, "loads: the pages back");
    /* hostile: the pages moved off a page boundary or out of RAM */
    b.p[b.n - 16] ^= 0x08;
    r = (SnapRd){ b.p + 12, b.n - 12, 0, 0 };
    CHECK(!snap_load_nvme(&r, 1) && nv.dbs == SDB, "an unaligned shadow page refused, nothing applied");
    b.p[b.n - 16] ^= 0x08;
    b.p[b.n - 5] = 0x40;
    r = (SnapRd){ b.p + 12, b.n - 12, 0, 0 };
    CHECK(!snap_load_nvme(&r, 1) && nv.eis == SEI, "an EventIdx page outside RAM refused");
    free(b.p);
    /* a controller reset turns them off; the register values count again */
    mw(0x14, 4, 0);
    CHECK(!nv.dbs && !nv.eis, "reset: off");
    CHECK(drv_up(), "up again");
    cmd_init(c, 0x09, 0); cdw(c, 10, 7); cdw(c, 11, 1u | 1u << 16);
    CHECK(admin(c, NULL) == 0 && create_cq(1, IOCQ, IOQN, 1, 1, 0) == 0 && create_sq(1, IOSQ, IOQN, 1) == 0, "queue pair 1 again");
    cmd_init(c, 0x00, 1);
    CHECK(run_cmd(1, 1, c, NULL) == 0, "runs by the register's value");
    char st[512];
    nvme_stat(st, sizeof st);
    CHECK(strstr(st, "nvme: ") && strstr(st, "I/O CQ head") && strstr(st, "shadow doorbells off") && strstr(st, "p99 <"), "stat: %s", st);
}

/* ---- doorbell events on a platform that takes them */
static void test_db_events(void)
{
    uint8_t c[64];
    CHECK(doorbell_count() == 8, "8 slots: the 4 I/O queues' SQ tail and CQ head (%d)", doorbell_count());
    fk_ok = 1;
    doorbell_vm_gone(); doorbell_vm_ready();
    CHECK(drv_up(), "up again");
    CHECK(fk_armed() == 0, "nothing armed without shadow doorbells (the register's value is needed)");
    cmd_init(c, 0x09, 0); cdw(c, 10, 7); cdw(c, 11, 1u | 1u << 16);
    CHECK(admin(c, NULL) == 0, "two queue pairs");
    static uint8_t z[8192];
    g_put(SDB, z, sizeof z); g_put(SEI, z, sizeof z);
    CHECK(create_cq(1, IOCQ, IOQN, 1, 1, 0) == 0 && create_sq(1, IOSQ, IOQN, 1) == 0, "queue pair 1");
    CHECK(create_cq(2, SCQ2, 4, 1, 2, 0) == 0 && create_sq(2, SSQ2, 16, 2) == 0, "queue pair 2: CQ of 4");
    CHECK(dbbuf_cmd(SDB, SEI) == 0, "shadow doorbells on");
    int all = 1;
    for (uint32_t i = 2; i < 10; i++) all &= fk_slot_at(BAR + 0x1000 + 4 * i) >= 0;
    CHECK(fk_armed() == 8 && all && fk_slot_at(BAR + 0x1000) < 0 && fk_slot_at(BAR + 0x1004) < 0,
          "the I/O queues' 8 registers armed, the admin queue's not");
    uint64_t ex0 = nv.st.ex_sq + nv.st.ex_cq, ev0 = nv.st.db_ev;
    sh_rings_sq = sh_rings_cq = 0;
    int done = 0, errs = 0;
    for (int i = 0; i < 300; i++) {
        cmd_init(c, 0x00, 1); post_only(1, c); sh_ring(1);
        done += sh_reap_all(1, &errs);
    }
    CHECK(done == 300 && !errs, "300 commands from doorbell events (%d, %d errors)", done, errs);
    CHECK(nv.st.ex_sq + nv.st.ex_cq == ex0 && nv.st.db_ev - ev0 == sh_rings_sq + sh_rings_cq && sh_rings_sq == 300,
          "no exit: %llu events for %u rings", (unsigned long long)(nv.st.db_ev - ev0), sh_rings_sq + sh_rings_cq);
    /* a full CQ continued by the head's event */
    sh_rings_cq = 0;
    for (int i = 0; i < 7; i++) { cmd_init(c, 0x00, 1); post_only(2, c); }
    sh_ring(2);
    done = 0;
    for (int k = 0; k < 4; k++) done += sh_reap_all(2, NULL);
    CHECK(done == 7 && sh_rings_cq == 2, "7 through a CQ of 4 by head events (%d, %u)", done, sh_rings_cq);
    /* the BAR's decoding off and on */
    cfg_wr(4, 2, 4);
    CHECK(fk_armed() == 0, "decoding off: disarmed");
    cfg_wr(4, 2, 6);
    CHECK(fk_armed() == 8 && fk_slot_at(BAR + 0x1008) >= 0, "on again: armed");
    /* a command written to the shadow but not signalled before a snapshot: run after the load */
    nvme_poll();
    const char *why;
    CHECK(!nvme_busy(&why), "idle");
    SnapBuf b = save_body();
    cmd_init(c, 0x00, 1); post_only(1, c);
    s32(SDB + 8, dsq[1].tail);
    SnapRd r = { b.p + 12, b.n - 12, 0, 0 };
    CHECK(snap_load_nvme(&r, 1) && fk_armed() == 8, "loaded, still armed");
    free(b.p);
    doorbell_after_load();
    doorbell_poll();
    CHECK(sh_reap_all(1, NULL) == 1, "the unsignalled command ran after the load");
    char st[512];
    nvme_stat(st, sizeof st);
    CHECK(strstr(st, "as doorbell events") && strstr(st, "shadow doorbells on"), "stat: %s", st);
    /* a controller reset disarms */
    mw(0x14, 4, 0);
    CHECK(fk_armed() == 0 && !fk_bad, "reset: disarmed");
}

/* The doorbell thread against the vCPU: events run under the lock while
 * the "guest" posts commands and the vCPU moves the BAR's decoding and
 * reads `stat` (TSan: every field touched under the lock). */
static volatile int th_stop;
static int th_slot;
static void *db_thread(void *arg)
{
    (void)arg;
    while (!__atomic_load_n(&th_stop, __ATOMIC_SEQ_CST)) { doorbell_signal(th_slot); doorbell_run(1); }
    return NULL;
}
static void test_db_thread(void)
{
    uint8_t c[64];
    CHECK(drv_up(), "up again");
    cmd_init(c, 0x09, 0); cdw(c, 10, 7); cdw(c, 11, 0);
    CHECK(admin(c, NULL) == 0 && create_cq(1, IOCQ, IOQN, 1, 1, 0) == 0 && create_sq(1, IOSQ, IOQN, 1) == 0, "queue pair 1");
    static uint8_t z[8192];
    g_put(SDB, z, sizeof z); g_put(SEI, z, sizeof z);
    CHECK(dbbuf_cmd(SDB, SEI) == 0, "shadow doorbells on");
    th_slot = fk_slot_at(BAR + 0x1008);
    CHECK(th_slot >= 0, "queue 1's SQ tail armed");
    pthread_t th;
    th_stop = 0;
    if (pthread_create(&th, NULL, db_thread, NULL)) { CHECK(0, "thread"); return; }
    int done = 0;
    for (int i = 0; i < 2000; i++) {
        LOCK();
        cmd_init(c, 0x00, 1); post_only(1, c); s32(SDB + 8, dsq[1].tail);
        UNLOCK();
        if (i % 97 == 0) { LOCK(); cfg_wr(4, 2, 4); cfg_wr(4, 2, 6); UNLOCK(); }   /* disarm and re-arm under its feet (an exit holds the lock) */
        if (i % 50 == 0) { char st[512]; LOCK(); nvme_stat(st, sizeof st); UNLOCK(); }
        for (int k = 0; k < 100000; k++) {
            LOCK();
            int n = sh_reap_all(1, NULL);
            UNLOCK();
            if (n) { done += n; break; }
            LOCK(); mw(0x1008, 4, dsq[1].tail); UNLOCK();   /* while disarmed: the exit's way */
        }
    }
    __atomic_store_n(&th_stop, 1, __ATOMIC_SEQ_CST);
    pthread_join(th, NULL);
    CHECK(done == 2000, "2000 commands with the doorbell thread racing (%d)", done);
    mw(0x14, 4, 0);
}

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "usage: test_nvme DIR\n"); return 2; }
    snprintf(g_img, sizeof g_img, "%s/disk.raw", argv[1]);
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
    doorbell_platform(&fk);   /* before the devices register: the NVMe's slots */
    fprintf(stderr, "-- option\n");   test_option();
    machine_up();
    fprintf(stderr, "-- identity\n"); test_identity();
    fprintf(stderr, "-- enable\n");   test_enable();
    fprintf(stderr, "-- admin\n");    test_admin();
    fprintf(stderr, "-- queues\n");   test_queues();
    msix_on(1);
    fprintf(stderr, "-- rw\n");       test_rw();
    fprintf(stderr, "-- commands\n"); test_cmds();
    fprintf(stderr, "-- hostile\n");  test_hostile();
    fprintf(stderr, "-- irq\n");      test_irq();
    fprintf(stderr, "-- budget\n");   test_budget();
    fprintf(stderr, "-- full\n");     test_full();
    fprintf(stderr, "-- snapshot\n"); test_snapshot();
    fprintf(stderr, "-- shadow\n");   test_shadow();
    fprintf(stderr, "-- db events\n"); test_db_events();
    fprintf(stderr, "-- db thread\n"); test_db_thread();
    CHECK(drv_up(), "up for the shutdown test");
    fprintf(stderr, "-- shutdown\n"); test_shutdown();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
