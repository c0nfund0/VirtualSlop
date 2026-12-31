// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_disk_worker.c - the virtio-blk and NVMe worker threads
 * (src/dev/dev_virtio_blk.c, src/dev/dev_nvme.c, docs/DISK_LOCKING.md)
 * with real threads, a real recursive device lock and a slow host disk
 * (host_pwrite() sleeps SLOW_MS, the stub host_flush() waits on its gate),
 * no hypervisor. The test's main thread is a vCPU: it takes the lock for
 * each register access, as the platforms do.
 *
 *   - a 1 MB write: the notify / doorbell write returns at once; while the
 *     host write runs, the vCPU takes the lock for a register read without
 *     waiting for it (the stutter of 0.6: the host I/O ran under the lock);
 *     the request completes with the data in the image file
 *   - a write and a FLUSH (Flush) behind it: answered in order, the host
 *     flush only after the write is in the file
 *   - a device (controller) reset while the worker's host write runs: the
 *     reset waits for the transfer, the request is not answered, the
 *     device works after a new set-up
 *   - snapshots: vblk_quiesce()/nvme_quiesce() wait for the worker, busy
 *     before, idle after
 *   - a held write (host drive "full") on the worker: the machine pauses,
 *     the retry completes it with the data intact
 *   - a slow host flush: the window's keys (kbd_raw(), under the device
 *     lock) do not wait for it, nor does a reset; the requests answered
 *     before it have raised their interrupt; what the reset dropped is
 *     never answered, also when its id comes again; disk_reopen() and a
 *     snapshot save are refused meanwhile, vslop's exit waits
 *   - a refused flush: held and retried, dropped by a reset, an error with
 *     -werror report; NVMe: CC.SHN's flush, a full completion queue
 *   - every image format (raw, VDI, VHD and VHDX, the last two also as a
 *     differencing disk): random writes, write zeroes with unmap, discards,
 *     flushes, reads and resets by the guest, while another thread does
 *     INT 13h's calls on the same disk under the lock and a third one runs
 *     another disk of the format as its worker would; every byte checked,
 *     at the end through a new open of the file
 *
 *   - `disk grow` while a slow host write or flush runs: it waits for it,
 *     the request is answered, the new end can be written; and again and
 *     again beside the random requests above (raw, VDI, VHDX)
 *   - mem: transfers in memory that comes and goes (-mem-max): a block in
 *     use is not unplugged (BUSY), the one beside it is, and after the
 *     answer or a reset it is free
 *
 *   test_disk_worker DIR virtio|nvme [inline | mem | raw|vdi|vhd|vhdx|vhdxdiff]
 *   (tests/test_disk_worker.sh: ASan+UBSan, TSan; `inline` runs with
 *   VSLOP_DEBUG=diskinline, no worker, and expects the vCPU to wait - the
 *   check that the test sees the problem it is for)
 */
#define STUB_OWN_FILES
#define STUB_OWN_LOCK
#define STUB_OWN_SAVE
#define host_thread    stub_host_thread_unused
#define host_event_new stub_host_event_new_unused
#define host_event_set stub_host_event_set_unused
#define host_event_wait stub_host_event_wait_unused
#include "control_stub.h"
#include "disk/disk_chain.h"
#include "disk/disk_vhd.h"
#include "disk/disk_vhdx_host.h"
#include "disk/vdi_diff.h"
#include "disk/vhd_write.h"
#include "ctl/ctl_disk.h"
#include "dev/dev_virtio_mem.h"
#include <sys/mman.h>
#undef host_thread
#undef host_event_new
#undef host_event_set
#undef host_event_wait
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ------------------------------------------------ the platform's side */
static pthread_mutex_t g_mtx;
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
static void *thread_main(void *a)
{
    void **v = (void **)a;
    void (*fn)(void *) = (void (*)(void *))v[0];
    void *arg = v[1];
    free(v);
    fn(arg);
    return NULL;
}
int host_thread(void (*fn)(void *), void *arg)
{
    void **v = malloc(2 * sizeof *v);
    pthread_t t;
    if (!v) return 0;
    v[0] = (void *)fn; v[1] = arg;
    if (pthread_create(&t, NULL, thread_main, v)) { free(v); return 0; }
    pthread_detach(t);
    return 1;
}
typedef struct { pthread_mutex_t m; pthread_cond_t c; int set; } Evt;
void *host_event_new(void)
{
    Evt *e = calloc(1, sizeof *e);
    if (e) { pthread_mutex_init(&e->m, NULL); pthread_cond_init(&e->c, NULL); }
    return e;
}
void host_event_set(void *p) { Evt *e = p; pthread_mutex_lock(&e->m); e->set = 1; pthread_cond_signal(&e->c); pthread_mutex_unlock(&e->m); }
void host_event_wait(void *p, uint32_t ms)
{
    Evt *e = p;
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += ms / 1000; t.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&e->m);
    while (!e->set && pthread_cond_timedwait(&e->c, &e->m, &t) == 0) { }
    e->set = 0;
    pthread_mutex_unlock(&e->m);
}
static uint64_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }

/* files: real, with a slow or "full" drive on demand (atomics: the worker
 * writes without the lock) */
#define SLOW_MS 400
static int pw_slow, pw_fail, pw_in, pw_done, pr_slow, pr_in;   /* atomic */
#define A_LD(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define A_ST(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = !rw;
    int fd = open(path, (rw ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0) return 0;
    *f = fd;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{
    if (!A_LD(&pr_slow)) return pread(f, buf, n, (off_t)off) == (ssize_t)n;
    A_ST(&pr_in, 1);
    usleep(SLOW_MS * 1000);
    int ok = pread(f, buf, n, (off_t)off) == (ssize_t)n;
    A_ST(&pr_in, 0);
    return ok;
}
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    if (A_LD(&pw_fail)) { stub_ioerr = HOST_IO_FULL; return 0; }
    A_ST(&pw_in, 1);
    if (A_LD(&pw_slow)) usleep(SLOW_MS * 1000);
    int ok = pwrite(f, buf, n, (off_t)off) == (ssize_t)n;
    __atomic_add_fetch(&pw_done, 1, __ATOMIC_SEQ_CST);
    A_ST(&pw_in, 0);
    if (!ok) stub_ioerr = HOST_IO_OTHER;
    return ok;
}
void host_close(HostFile f) { close(f); }
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    (void)cb; (void)ctx;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600), ok = fd >= 0;
    for (int i = 0; ok && i < nv; i++) ok = write(fd, v[i].p, v[i].n) == (ssize_t)v[i].n;
    if (fd >= 0) close(fd);
    return ok;
}
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }

/* -------------------------------------------------------- the machine */
#define DSZ (64u << 20)
static char g_img[512];
static int g_nvme, g_inline, g_mem;
static uint8_t pat(int seed, uint64_t off) { return (uint8_t)(seed * 37 + off * 13 + (off >> 9) * 7 + 1); }
static int file_has(uint64_t lba, uint32_t bytes, int seed)
{
    uint8_t *b = malloc(bytes);
    int fd = open(g_img, O_RDONLY), ok = fd >= 0 && pread(fd, b, bytes, (off_t)(lba * 512)) == (ssize_t)bytes;
    if (fd >= 0) close(fd);
    for (uint32_t i = 0; ok && i < bytes; i++) if (b[i] != pat(seed, lba * 512 + i)) ok = 0;
    free(b);
    return ok;
}
static int slot(void) { return g_nvme ? NVME_SLOT : VBLK_SLOT; }
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot() << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot() << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint64_t BAR;
/* register access as a vCPU does it: under the lock; *ms how long it took */
static uint64_t mr(uint32_t off, int sz) { LOCK(); uint64_t v = mmio_read(BAR + off, sz); UNLOCK(); return v; }
static void mw(uint32_t off, int sz, uint64_t v) { LOCK(); mmio_write(BAR + off, sz, v); UNLOCK(); }
static uint64_t mw_ms(uint32_t off, int sz, uint64_t v) { uint64_t t = now_ms(); mw(off, sz, v); return now_ms() - t; }
static void g_put(uint64_t a, const void *p, size_t n) { LOCK(); int ok = gpa_write(a, p, n); UNLOCK(); if (!ok) die("bad guest address"); }
static void g_get(uint64_t a, void *p, size_t n) { LOCK(); int ok = gpa_read(a, p, n); UNLOCK(); if (!ok) die("bad guest address"); }
static uint16_t r16(uint64_t a) { uint16_t v; g_get(a, &v, 2); return v; }
static void w16(uint64_t a, uint16_t v) { g_put(a, &v, 2); }
static void fill(uint64_t a, uint64_t lba, uint32_t bytes, int seed)
{
    uint8_t *b = malloc(bytes);
    for (uint32_t i = 0; i < bytes; i++) b[i] = pat(seed, lba * 512 + i);
    g_put(a, b, bytes);
    free(b);
}
static uint64_t BUF = 0x400000u;    /* data, 4 MB */

/* disk_open(), the images' parents found (host_path_exists()) */
static int image_open(Disk *d, const char *path, int rw)
{
    stub_path_exists = 1;
    int ok = disk_open(d, path, rw, 512);
    stub_path_exists = 0;
    return ok;
}
/* An image of format fmt at base + a suffix, its name in out: DSZ bytes of zeros. */
static void image_make(const char *fmt, const char *base, char *out, size_t n)
{
    char err[300] = "", par[560];
    static uint8_t id[16];
    for (int i = 0; i < 16; i++) id[i] = (uint8_t)(i + 1);
    int ok = 1, diff = !strcmp(fmt, "vhdxdiff") || !strcmp(fmt, "vhd");
    snprintf(par, sizeof par, "%s-base.%s", base, !strcmp(fmt, "vhd") ? "vhd" : "vhdx");
    snprintf(out, n, "%s.%s", base, !strcmp(fmt, "vhdxdiff") ? "vhdx" : fmt);
    unlink(out); unlink(par);
    if (!strcmp(fmt, "vdi")) ok = vdi_create_dynamic(out, DSZ, id, err, sizeof err);
    else if (!strcmp(fmt, "vhdx")) ok = vhdx_create_file(out, DSZ, err, sizeof err);
    else if (!strcmp(fmt, "vhdxdiff")) ok = vhdx_create_file(par, DSZ, err, sizeof err);
    else {   /* raw, or a fixed VHD: the bytes and a footer */
        uint8_t f[512];
        int fd = open(diff ? par : out, O_RDWR | O_CREAT | O_TRUNC, 0600);
        vhd_footer(f, DSZ, id, 1);   /* a dynamic one's: */
        memset(f + 16, 0xFF, 8);     /* no dynamic header */
        f[63] = 2;                   /* fixed */
        memset(f + 64, 0, 4);
        uint32_t sum = 0;
        for (int i = 0; i < 512; i++) sum += f[i];
        sum = ~sum;
        for (int i = 0; i < 4; i++) f[64 + i] = (uint8_t)(sum >> (24 - 8 * i));
        if (fd < 0 || ftruncate(fd, (off_t)DSZ) || (diff && pwrite(fd, f, 512, (off_t)DSZ) != 512)) die("disk");
        close(fd);
    }
    if (ok && diff) {
        int ro;
        HostFile h;
        if (!host_open(&h, par, 0, &ro)) die("parent");
        id[0] = 99;
        ok = vxc_create_diff(out, h, par, id, err, sizeof err);
        host_close(h);
    }
    if (!ok) die("%s: %s", out, err);
}

/* -mem-max's platform: a block given back cannot be touched */
static uint8_t *h_reserve(uint64_t bytes, uint64_t end, uint32_t blocks, char *why, size_t n)
{
    (void)end; (void)blocks; (void)why; (void)n;
    void *p = mmap(NULL, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static int h_plug(uint32_t i, uint8_t *host, uint64_t gpa, uint64_t n) { (void)i; (void)gpa; return !mprotect(host, n, PROT_READ | PROT_WRITE); }
static int h_unmap(uint32_t i, uint64_t gpa, uint64_t n) { (void)i; (void)gpa; (void)n; return 1; }
static void h_release(uint8_t *host, uint64_t n) { if (madvise(host, n, MADV_DONTNEED) || mprotect(host, n, PROT_NONE)) abort(); }
static uint64_t h_avail(void) { return 64ull << 30; }
static const VmemPlat h_plat = { h_reserve, h_plug, h_unmap, h_release, h_avail };

static void bar_get(void) { BAR = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32; }
static void machine_up(const char *dir, const char *fmt)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
    ram_size = 32u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 1;
    g_hd_bus = g_nvme ? HD_BUS_NVME : HD_BUS_VIRTIO;
    g_disk_reserve = 0;
    char base[400];
    snprintf(base, sizeof base, "%s/disk", dir);
    image_make(fmt, base, g_img, sizeof g_img);
    if (!image_open(&hd, g_img, 1)) die("open disk");
    hd_geom(&hd);
    if (g_mem) { vmem_plat = &h_plat; g_mem_max = ram_size + (128u << 20); vmem_options(); }
    LOCK();
    legacy_devices_register();
    machine_reset();
    pci_bios_place();
    cfg_wr(4, 2, 6);
    bar_get();
    UNLOCK();
    int worker = g_nvme ? nv.wk_evt != NULL : vb.wk_evt != NULL;
    CHECK(worker == !g_inline, "the worker %s", g_inline ? "is off (VSLOP_DEBUG=diskinline)" : "started");
}

/* ------------------------------------------------- the virtio driver */
#define QN 64u
static const uint64_t QD = 0x100000, QA = 0x108000, QU = 0x10C000;
#define HDR 0x200000u
#define STS 0x210000u
static uint16_t aidx, useen, dslot;
static int v_setup(void)
{
    mw(0x14, 1, 0);
    mw(0x14, 1, 1); mw(0x14, 1, 3);
    uint64_t feat = VBLK_F_FLUSH | VBLK_F_DISCARD | VBLK_F_WRITE_ZEROES | VIRTIO_F_VERSION_1;
    mw(0x08, 4, 0); mw(0x0C, 4, (uint32_t)feat);
    mw(0x08, 4, 1); mw(0x0C, 4, (uint32_t)(feat >> 32));
    mw(0x14, 1, 0x0B);
    mw(0x16, 2, 0); mw(0x18, 2, QN); mw(0x1A, 2, 0);
    mw(0x20, 8, QD); mw(0x28, 8, QA); mw(0x30, 8, QU);
    static uint8_t z[0x1000];
    g_put(QA, z, 4 + 2 * QN + 2); g_put(QU, z, 4 + 8 * QN + 2);
    mw(0x1C, 2, 1);
    aidx = useen = dslot = 0;
    mw(0x14, 1, 0x0F);
    return mr(0x14, 1) == 0x0F;
}
/* a request (header k, data of `bytes` at BUF unless 0, status byte k), posted, not kicked */
static void v_post(int k, uint32_t type, uint64_t sector, uint32_t bytes)
{
    uint8_t h[16] = { 0 }, ee = 0xEE;
    memcpy(h, &type, 4); memcpy(h + 8, &sector, 8);
    g_put(HDR + 32u * (uint32_t)k, h, 16);
    g_put(STS + (uint32_t)k, &ee, 1);
    struct { uint64_t a; uint32_t l; int w; } s[3];
    int n = 0;
    s[n].a = HDR + 32u * (uint32_t)k; s[n].l = 16; s[n++].w = 0;
    if (bytes) { s[n].a = BUF; s[n].l = bytes; s[n++].w = type == VBLK_T_IN; }
    s[n].a = STS + (uint32_t)k; s[n].l = 1; s[n++].w = 1;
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
}
static uint64_t v_kick(void) { return mw_ms(0x1800, 2, 0); }
static int v_used(void) { return (uint16_t)(r16(QU + 2) - useen); }
#define KN 60000   /* status bytes STS has room for */
static uint8_t v_sts(int k) { uint8_t s; g_get(STS + (uint32_t)k, &s, 1); return s; }

/* ------------------------------------------------- the NVMe driver */
#define ASQ  0x100000u
#define ACQ  0x102000u
#define AQN  16u
#define IOSQ 0x110000u
#define IOCQ 0x118000u
#define IOQN 64u
#define PRPL 0x120000u
static uint32_t sqt[3], cqh[3], cqp[3], cqn[3], sqn[3];
static uint64_t sqb[3], cqb[3];
static uint16_t cid_next = 1;
static uint16_t n_post(int q, uint8_t opc, uint32_t nsid, uint64_t p1, uint64_t p2, uint32_t c10, uint32_t c11, uint32_t c12)
{
    uint8_t c[64] = { 0 };
    uint16_t cid = cid_next++;
    c[0] = opc; memcpy(c + 2, &cid, 2); memcpy(c + 4, &nsid, 4);
    memcpy(c + 24, &p1, 8); memcpy(c + 32, &p2, 8);
    memcpy(c + 40, &c10, 4); memcpy(c + 44, &c11, 4); memcpy(c + 48, &c12, 4);
    g_put(sqb[q] + (uint64_t)sqt[q] * 64, c, 64);
    sqt[q] = (sqt[q] + 1) % sqn[q];
    return cid;
}
static uint64_t n_ring(int q) { return mw_ms(0x1000 + 8u * (uint32_t)q, 4, sqt[q]); }
/* the next completion on CQ q: 1 and its cid/status, 0 = none yet */
static int n_reap(int q, uint16_t *cid, int *st)
{
    uint8_t b[16];
    g_get(cqb[q] + (uint64_t)cqh[q] * 16, b, 16);
    uint32_t d3; memcpy(&d3, b + 12, 4);
    if ((int)(d3 >> 16 & 1) != (int)cqp[q]) return 0;
    *cid = (uint16_t)d3; *st = (int)(d3 >> 17 & 0x7FF);
    if (++cqh[q] == cqn[q]) { cqh[q] = 0; cqp[q] ^= 1; }
    mw(0x1000 + 8u * (uint32_t)q + 4, 4, cqh[q]);
    return 1;
}
static int n_wait(int q, uint16_t *cid, int *st, int ms)
{
    for (uint64_t t = now_ms(); now_ms() - t < (uint64_t)ms; usleep(1000)) if (n_reap(q, cid, st)) return 1;
    return 0;
}
static int n_admin(uint8_t opc, uint64_t p1, uint32_t c10, uint32_t c11)
{
    uint16_t c = n_post(0, opc, 0, p1, 0, c10, c11, 0), cid;
    int st;
    n_ring(0);
    return n_wait(0, &cid, &st, 3000) && cid == c ? st : -1;
}
static int n_setup(void)
{
    static uint8_t z[0x2000];
    mw(0x14, 4, 0);
    g_put(ACQ, z, AQN * 16); g_put(IOCQ, z, IOQN * 16);
    sqb[0] = ASQ; cqb[0] = ACQ; sqn[0] = cqn[0] = AQN; sqt[0] = cqh[0] = 0; cqp[0] = 1;
    mw(0x24, 4, (AQN - 1) | (AQN - 1) << 16); mw(0x28, 8, ASQ); mw(0x30, 8, ACQ);
    mw(0x14, 4, 1u | 6u << 16 | 4u << 20);
    if ((mr(0x1C, 4) & 3) != 1) return 0;
    if (n_admin(0x05, IOCQ, 1u | (IOQN - 1) << 16, 1u)) return 0;      /* CQ 1, polled */
    if (n_admin(0x01, IOSQ, 1u | (IOQN - 1) << 16, 1u | 1u << 16)) return 0;
    sqb[1] = IOSQ; cqb[1] = IOCQ; sqn[1] = cqn[1] = IOQN; sqt[1] = cqh[1] = 0; cqp[1] = 1;
    return 1;
}
/* a write/read of `bytes` at BUF (page-aligned, PRP list at PRPL), posted */
static uint16_t n_rw(int wr, uint64_t lba, uint32_t bytes)
{
    uint64_t p2 = 0;
    if (bytes > 8192) {
        for (uint32_t i = 1; i < bytes / 4096; i++) { uint64_t a = BUF + 4096ull * i; g_put(PRPL + 8u * (i - 1), &a, 8); }
        p2 = PRPL;
    } else if (bytes > 4096) p2 = BUF + 4096;
    return n_post(1, wr ? 0x01 : 0x02, 1, BUF, p2, (uint32_t)lba, (uint32_t)(lba >> 32), bytes / 512 - 1);
}

/* ------------------------------------------------- the device, either kind */
static int dev_setup(void) { return g_nvme ? n_setup() : v_setup(); }
static int k_next;
/* a 1 MB write of `seed` at lba, posted and kicked: the kick's time */
static uint64_t start_write(uint64_t lba, int seed, uint16_t *cid)
{
    fill(BUF, lba, 1u << 20, seed);
    if (g_nvme) { *cid = n_rw(1, lba, 1u << 20); return n_ring(1); }
    *cid = (uint16_t)k_next;
    v_post(k_next++, VBLK_T_OUT, lba, 1u << 20);
    return v_kick();
}
/* the next answer within ms: 1 and its status (virtio: of request k) */
static int answer(int k, int *st, int ms)
{
    if (g_nvme) { uint16_t cid; return n_wait(1, &cid, st, ms) && cid == (uint16_t)k; }
    for (uint64_t t = now_ms(); now_ms() - t < (uint64_t)ms; usleep(1000))
        if (v_used()) { useen++; *st = v_sts(k); return 1; }
    return 0;
}
static int wait_flag(int *f, int ms)
{
    for (uint64_t t = now_ms(); now_ms() - t < (uint64_t)ms; usleep(500)) if (A_LD(f)) return 1;
    return 0;
}

/* ------------------------------------------------------------ the tests */
static void test_vcpu_free(void)
{
    uint16_t k;
    A_ST(&pw_slow, 1);
    uint64_t kick = start_write(1000, 3, &k);
    if (g_inline) {   /* 0.6's way: the host write ran inside the vCPU's register write, under the lock */
        CHECK(kick >= SLOW_MS - 50, "inline: the notify waited for the host write (%llu ms)", (unsigned long long)kick);
        int st;
        CHECK(answer(k, &st, 100) && st == 0, "inline: answered within the notify");
        A_ST(&pw_slow, 0);
        return;
    }
    CHECK(kick < SLOW_MS / 4, "the notify returned at once (%llu ms; the host write takes %d)", (unsigned long long)kick, SLOW_MS);
    CHECK(wait_flag(&pw_in, 2000), "the worker is in the host write");
    uint64_t t = now_ms();
    (void)mr(g_nvme ? 0x1C : 0x14, 4);   /* CSTS / device status: what a vCPU does meanwhile */
    uint64_t lock_ms = now_ms() - t;
    CHECK(lock_ms < SLOW_MS / 4 && A_LD(&pw_in), "a vCPU register read during the host write took %llu ms (lock free)",
          (unsigned long long)lock_ms);
    LOCK(); int busy_mid = g_nvme ? nv.wk_run : vb.wk_run; UNLOCK();
    CHECK(busy_mid, "the worker is in its pass meanwhile");
    int st = -1;
    CHECK(answer(k, &st, 3000) && st == 0, "the write completed (status %d)", st);
    CHECK(file_has(1000, 1u << 20, 3), "its data is in the image");
    A_ST(&pw_slow, 0);
    LOCK();
    uint64_t unl = g_nvme ? nv.wk_unlocked : vb.wk_unlocked;
    UNLOCK();
    CHECK(unl >= 1, "counted as run without the lock (%llu)", (unsigned long long)unl);
}

static void test_flush_order(void)
{
    uint16_t k, kf;
    unsigned fl0 = __atomic_load_n(&stub_flushes, __ATOMIC_SEQ_CST);
    int done0 = A_LD(&pw_done);
    A_ST(&pw_slow, 1);
    fill(BUF, 3000, 1u << 20, 4);
    if (g_nvme) {
        k = n_rw(1, 3000, 1u << 20);
        kf = n_post(1, 0x00, 1, 0, 0, 0, 0, 0);
        n_ring(1);
    } else {
        k = (uint16_t)k_next; v_post(k_next++, VBLK_T_OUT, 3000, 1u << 20);
        kf = (uint16_t)k_next; v_post(k_next++, VBLK_T_FLUSH, 0, 0);
        v_kick();
    }
    CHECK(wait_flag(&pw_in, 2000), "the write runs");
    CHECK(__atomic_load_n(&stub_flushes, __ATOMIC_SEQ_CST) == fl0, "no host flush while the write before it runs");
    int st = -1, sf = -1;
    CHECK(answer(k, &st, 3000) && st == 0, "the write first (status %d)", st);
    CHECK(answer(kf, &sf, 3000) && sf == 0, "then the flush (status %d)", sf);
    CHECK(__atomic_load_n(&stub_flushes, __ATOMIC_SEQ_CST) > fl0 && A_LD(&pw_done) > done0 && file_has(3000, 1u << 20, 4),
          "flushed after the write reached the file");
    A_ST(&pw_slow, 0);
}

static void test_reset_in_flight(void)
{
    uint16_t k;
    A_ST(&pw_slow, 1);
    start_write(5000, 5, &k);
    CHECK(wait_flag(&pw_in, 2000), "the write runs");
    uint64_t t = now_ms();
    if (g_nvme) mw(0x14, 4, 0); else mw(0x14, 1, 0);   /* CC.EN 0 / device status 0: reset */
    uint64_t r = now_ms() - t;
    CHECK(!A_LD(&pw_in), "the reset returned after the transfer into guest memory (%llu ms)", (unsigned long long)r);
    usleep(200 * 1000);
    int st;
    CHECK(!answer(k, &st, 100), "the request is not answered after the reset");
    LOCK(); int run = g_nvme ? nv.wk_run : vb.wk_run; UNLOCK();
    CHECK(!run, "the worker is idle again");
    A_ST(&pw_slow, 0);
    CHECK(dev_setup(), "set up again after the reset");
    uint64_t kick = start_write(6000, 6, &k);
    st = -1;
    CHECK(kick < 100 && answer(k, &st, 3000) && st == 0 && file_has(6000, 1u << 20, 6), "and works (status %d)", st);
}

static void test_quiesce(void)
{
    uint16_t k;
    A_ST(&pw_slow, 1);
    start_write(7000, 7, &k);
    CHECK(wait_flag(&pw_in, 2000), "the write runs");
    const char *why = NULL;
    LOCK(); int busy = g_nvme ? nvme_busy(&why) : vblk_busy(&why); UNLOCK();
    CHECK(busy && why, "busy while the worker runs: %s", why ? why : "-");
    char qw[200];
    uint64_t t = now_ms();
    int q = snap_dev_quiesce(qw, sizeof qw);
    CHECK(q && !A_LD(&pw_in), "quiesced once the write was done (%llu ms)", (unsigned long long)(now_ms() - t));
    LOCK(); busy = g_nvme ? nvme_busy(&why) : vblk_busy(&why); UNLOCK();
    CHECK(!busy, "idle after the quiesce");
    int st = -1;
    CHECK(answer(k, &st, 1000) && st == 0, "and answered (status %d)", st);
    A_ST(&pw_slow, 0);
}

static void test_held(void)
{
    uint16_t k;
    A_ST(&pw_fail, 1);
    start_write(9000, 9, &k);
    int held = 0;
    for (uint64_t t = now_ms(); now_ms() - t < 2000 && !held; usleep(1000)) {
        LOCK(); held = (g_nvme ? nv.held : vb.held) && disk_hold == DG_FULL; UNLOCK();
    }
    CHECK(held, "a refused write on the worker is held, the machine pausing");
    int st;
    CHECK(!answer(k, &st, 100), "not answered while held");
    LOCK(); A_ST(&pw_fail, 0); disk_guard_resume(); disk_guard_park(); UNLOCK();
    st = -1;
    CHECK(answer(k, &st, 3000) && st == 0 && file_has(9000, 1u << 20, 9), "the retry wrote it (status %d)", st);
    LOCK(); held = (g_nvme ? nv.held : vb.held) || disk_hold; UNLOCK();
    CHECK(!held, "running again");
    uint64_t kick = start_write(9500, 10, &k);
    st = -1;
    CHECK(kick < 100 && answer(k, &st, 3000) && st == 0, "the worker takes the next request (status %d)", st);
}

/* --------------------------------------------------- a slow host flush */
static unsigned flushes(void) { return __atomic_load_n(&stub_flushes, __ATOMIC_SEQ_CST); }
static int start_flush(uint16_t *k)
{
    if (g_nvme) { *k = n_post(1, 0x00, 1, 0, 0, 0, 0, 0); return (int)n_ring(1); }
    *k = (uint16_t)k_next;
    v_post(k_next++, VBLK_T_FLUSH, 0, 0);
    return (int)v_kick();
}
static int in_use(void) { LOCK(); int u = hd.unlocked_io; UNLOCK(); return u; }
static int dev_held(void) { LOCK(); int h = (g_nvme ? nv.held : vb.held) && disk_hold == DG_FULL; UNLOCK(); return h; }
static int held_now(void) { LOCK(); int h = disk_hold; UNLOCK(); return h; }
static void resume(void) { LOCK(); disk_guard_resume(); disk_guard_park(); ctl_park_step(0, 0); UNLOCK(); }
/* the slowest of the window's keys for ms, in ms */
static double keys_for(int ms)
{
    uint64_t end = host_ns() + (uint64_t)ms * 1000000ull, max = 0;
    for (int i = 0; host_ns() < end; i++) {
        uint64_t t = host_ns();
        kbd_raw(0x2A, 0, i & 1, 0);
        if (host_ns() - t > max) max = host_ns() - t;
        usleep(1000);
    }
    return (double)max / 1e6;
}
static void gate_later(void *ms) { usleep((useconds_t)(uintptr_t)ms * 1000); A_ST(&stub_flush_gate, 0); }
static void gate_open_in(int ms) { host_thread(gate_later, (void *)(uintptr_t)ms); }

static void test_slow_flush(void)
{
    uint16_t kw, k;
    int st = -1;
    A_ST(&stub_flush_gate, 1);
    fill(BUF, 1000, 1u << 20, 21);
    if (g_nvme) { kw = n_rw(1, 1000, 1u << 20); k = n_post(1, 0x00, 1, 0, 0, 0, 0, 0); n_ring(1); }
    else { kw = (uint16_t)k_next; v_post(k_next++, VBLK_T_OUT, 1000, 1u << 20); k = (uint16_t)k_next; v_post(k_next++, VBLK_T_FLUSH, 0, 0); v_kick(); }
    CHECK(wait_flag(&stub_flush_in, 2000), "the host flushes");
    double key = keys_for(300);
    printf("%s, a host flush of 300 ms: the slowest key %.2f ms\n", g_nvme ? "NVMe" : "virtio-blk", key);
    CHECK(key < 100 && A_LD(&stub_flush_in), "the window's keys do not wait for it (%.1f ms)", key);
    LOCK(); int due = g_nvme ? nv.cq[1].irq_due : vb.v.q[0].signalled != vb.v.q[0].used_idx; UNLOCK();
    CHECK(!due && answer(kw, &st, 10) && st == 0, "the write before it is answered, its interrupt raised");
    char why[300] = "";
    LOCK();
    snap_err[0] = 0;
    CHECK(!disk_reopen(&hd, why, sizeof why), "disk_reopen() leaves the disk alone");
    CHECK(!snap_dev_check(), "a snapshot save is refused");
    UNLOCK();
    CHECK(!answer(k, &st, 20), "the flush is not answered before the host's is done");
    gate_open_in(150);
    if (g_nvme) nvme_exit_wait(); else vblk_exit_wait();
    CHECK(!A_LD(&stub_flush_in), "vslop's exit waits for it");
    CHECK(answer(k, &st, 3000) && st == 0 && !in_use(), "then it is answered");
}

static void test_reset_in_flush(void)
{
    for (int m = 0; m < 2; m++) {
        const char *what = m ? "machine reset" : g_nvme ? "controller reset" : "device reset";
        uint16_t old, k;
        int st;
        A_ST(&stub_flush_gate, 1);
        start_flush(&old);
        CHECK(wait_flag(&stub_flush_in, 2000), "the host flushes");
        if (m) gate_open_in(150);
        uint64_t t = now_ms();
        if (m) { LOCK(); machine_reset(); pci_bios_place(); cfg_wr(4, 2, 6); bar_get(); UNLOCK(); }
        else if (g_nvme) mw(0x14, 4, 0);
        else mw(0x14, 1, 0);
        t = now_ms() - t;
        if (m) CHECK(t >= 100, "a machine reset waits: the built-in BIOS reads the boot sector (%llu ms)", (unsigned long long)t);
        else CHECK(t < 100 && A_LD(&stub_flush_in) && in_use() == 1, "a %s does not wait for the host's flush (%llu ms)", what, (unsigned long long)t);
        if (m) {
            uint8_t ee = 0xEE;   /* (the reset cleared RAM) */
            g_put(STS + old, &ee, 1);
            CHECK(dev_setup(), "set up again");
            cid_next = old;
            start_flush(&k);
        } else if (!g_nvme) {   /* set up again while the old one is out, the same chain */
            CHECK(dev_setup(), "set up during the old flush");
            start_flush(&k);
            CHECK(!answer(k, &st, 100) && v_sts(old) == 0xEE, "%s: nothing is answered while the old flush is out", what);
            A_ST(&stub_flush_gate, 0);
        } else {
            gate_open_in(150);
            CHECK(dev_setup(), "set up during the old flush");
            cid_next = old;
            start_flush(&k);
            CHECK(k == old, "the same command id");
        }
        CHECK(answer(k, &st, 3000) && st == 0, "%s: the new flush is answered", what);
        CHECK(!answer(k, &st, 50) && (g_nvme || v_sts(old) == 0xEE), "%s: and nothing else", what);
        CHECK(!in_use(), "%s: the disk is free", what);
        cid_next = 1000;
    }
}

static void test_refused_flush(void)
{
    uint16_t k;
    int st;
    A_ST(&stub_flush_fail, 1);
    start_flush(&k);
    for (int i = 0; i < 2000 && !dev_held(); i++) usleep(1000);
    CHECK(dev_held() && !answer(k, &st, 20), "a refused flush is held, the machine pausing");
    resume();
    CHECK(dev_held(), "still refused: held");
    A_ST(&stub_flush_fail, 0);
    resume();
    st = -1;
    CHECK(answer(k, &st, 3000) && st == 0, "taken: answered without an error");
    A_ST(&stub_flush_fail, 1);
    start_flush(&k);
    for (int i = 0; i < 2000 && !dev_held(); i++) usleep(1000);
    if (g_nvme) mw(0x14, 4, 0); else mw(0x14, 1, 0);
    A_ST(&stub_flush_fail, 0);
    resume();
    CHECK(!dev_held() && !held_now(), "a reset drops a held flush, the machine runs on");
    CHECK(dev_setup() && !answer(k, &st, 50), "nothing is answered for it");
    g_werror_stop = 0;
    A_ST(&stub_flush_fail, 1);
    start_flush(&k);
    CHECK(answer(k, &st, 3000) && st == (g_nvme ? 0x280 : VBLK_S_IOERR), "-werror report: the guest's error (%X)", (unsigned)st);
    A_ST(&stub_flush_fail, 0);
    CHECK(!held_now(), "no pause");
    g_werror_stop = 1;
}

/* ------------------------------------------------------ the disk grows */
static void test_grow(void)
{
    char msg[1200];
    uint16_t k, kw;
    int st = -1;
    uint64_t was = hd.nsec;
    A_ST(&pw_slow, 1);
    start_write(1000, 41, &k);
    CHECK(wait_flag(&pw_in, 2000), "the write runs");
    int ok = ctl_disk_grow("hd", "72", msg, sizeof msg);
    CHECK(ok && !A_LD(&pw_in) && hd.nsec == 72u * 2048 && hd.nsec > was, "in a write: waits for it, then grows: %s", msg);
    A_ST(&pw_slow, 0);
    CHECK(answer(k, &st, 3000) && st == 0 && file_has(1000, 1u << 20, 41), "the write is answered, its data in the image (%d)", st);
    A_ST(&stub_flush_gate, 1);
    start_flush(&k);
    CHECK(wait_flag(&stub_flush_in, 2000), "the host flushes");
    gate_open_in(200);
    uint64_t t = now_ms();
    ok = ctl_disk_grow("hd", "80", msg, sizeof msg);
    CHECK(ok && now_ms() - t >= 100 && hd.nsec == 80u * 2048, "in a flush: waits for it, then grows: %s", msg);
    CHECK(answer(k, &st, 3000) && st == 0, "the flush is answered (%d)", st);
    start_write(79u * 2048, 42, &kw);
    CHECK(answer(kw, &st, 3000) && st == 0 && file_has(79u * 2048, 1u << 20, 42), "the new end is written (%d)", st);
    CHECK(!in_use() && !A_LD(&hd.io_busy), "the disk is free");
}

/* ------------------------------------------ memory that comes and goes */
static uint64_t MB_;                /* virtio-mem's registers */
#define MQ 0x300000u                /* its rings: descriptors, available, used, request, answer */
static uint16_t m_idx;
static uint64_t m_rd(uint32_t off, int sz) { LOCK(); uint64_t v = mmio_read(MB_ + off, sz); UNLOCK(); return v; }
static void m_wr(uint32_t off, int sz, uint64_t v) { LOCK(); mmio_write(MB_ + off, sz, v); UNLOCK(); }
static int m_setup(void)
{
    static uint8_t z[0x5000];
    LOCK();
    uint32_t at = 0x80000000u | (uint32_t)VMEM_SLOT << 11;
    bus_out(0xCF8, 4, at | 4); bus_out(0xCFC, 2, 6);
    bus_out(0xCF8, 4, at | 0x10); MB_ = bus_in(0xCFC, 4) & ~0xFu;
    bus_out(0xCF8, 4, at | 0x14); MB_ |= (uint64_t)bus_in(0xCFC, 4) << 32;
    UNLOCK();
    g_put(MQ, z, sizeof z);
    m_wr(0x14, 1, 0); m_wr(0x14, 1, 3);
    m_wr(0x08, 4, 0); m_wr(0x0C, 4, 2);
    m_wr(0x08, 4, 1); m_wr(0x0C, 4, 1);
    m_wr(0x14, 1, 0x0B);
    m_wr(0x16, 2, 0); m_wr(0x18, 2, 64);
    m_wr(0x20, 8, MQ); m_wr(0x28, 8, MQ + 0x1000); m_wr(0x30, 8, MQ + 0x2000);
    m_wr(0x1C, 2, 1);
    m_idx = 0;
    m_wr(0x14, 1, 0x0F);
    return m_rd(0x14, 1) == 0x0F;
}
enum { M_PLUG, M_UNPLUG, M_UNPLUG_ALL };
enum { M_ACK, M_NACK, M_BUSY };
static int m_req(uint16_t type, uint32_t block, uint16_t n)
{
    struct { uint64_t a; uint32_t n; uint16_t fl, nx; } d[2] = { { MQ + 0x3000, 24, 1, 1 }, { MQ + 0x4000, 10, 2, 0 } };
    uint8_t q[24] = { 0 };
    uint64_t a = gpa_hot.base + ((uint64_t)block << gpa_hot.shift);
    uint16_t v;
    memcpy(q, &type, 2); memcpy(q + 8, &a, 8); memcpy(q + 16, &n, 2);
    g_put(MQ + 0x3000, q, 24);
    g_put(MQ, d, 32);
    w16(MQ + 0x1000 + 4 + 2u * (m_idx % 64), 0);
    w16(MQ + 0x1000 + 2, ++m_idx);
    m_wr(0x1800, 2, 0);
    for (int i = 0; i < 1000 && r16(MQ + 0x2000 + 2) != m_idx; i++) { LOCK(); vmem_poll(); UNLOCK(); }
    v = r16(MQ + 0x4000);
    return r16(MQ + 0x2000 + 2) == m_idx ? v : -1;
}
static uint32_t m_pins(void) { uint32_t n = 0; LOCK(); for (uint32_t i = 0; i < gpa_hot.nblk; i++) n += gpa_hot.pin[i]; UNLOCK(); return n; }
static int m_on(void) { int n = 0; LOCK(); for (uint32_t i = 0; i < gpa_hot.nblk; i++) n += gpa_hot.st[i] != GPA_HOT_OFF; UNLOCK(); return n; }
static void test_mem(void)
{
    char why[300];
    uint16_t k;
    int st = -1;
    CHECK(m_setup(), "virtio-mem's driver");
    LOCK(); int ok = vmem_ask(ram_size + (32u << 20), why, sizeof why); UNLOCK();
    CHECK(ok && m_req(M_PLUG, 0, 4) == M_ACK && m_on() == 4, "four blocks");
    BUF = gpa_hot.base + (3u << 19);   /* 1 MB in the blocks 0 and 1 */
    /* the image reads guest memory */
    A_ST(&pw_slow, 1);
    start_write(1000, 51, &k);
    CHECK(wait_flag(&pw_in, 2000), "the write runs");
    CHECK(m_req(M_UNPLUG, 0, 1) == M_BUSY && m_req(M_UNPLUG, 1, 1) == M_BUSY && m_req(M_UNPLUG_ALL, 0, 0) == M_BUSY && m_req(M_UNPLUG, 2, 1) == M_ACK
          && A_LD(&pw_in), "its blocks stay (BUSY), another goes");
    A_ST(&pw_slow, 0);
    CHECK(answer(k, &st, 3000) && st == 0 && file_has(1000, 1u << 20, 51), "the write is whole (%d)", st);
    CHECK(!m_pins(), "nothing pinned after it");
    /* the image writes it */
    A_ST(&pr_slow, 1);
    fill(BUF, 0, 1u << 20, 9);
    if (g_nvme) { k = n_rw(0, 1000, 1u << 20); n_ring(1); } else { k = (uint16_t)k_next; v_post(k_next++, VBLK_T_IN, 1000, 1u << 20); v_kick(); }
    CHECK(wait_flag(&pr_in, 2000), "the read runs");
    CHECK(m_req(M_UNPLUG, 0, 2) == M_BUSY && A_LD(&pr_in), "BUSY in a read");
    A_ST(&pr_slow, 0);
    CHECK(answer(k, &st, 3000) && st == 0, "the read is answered (%d)", st);
    uint8_t *b = malloc(1u << 20);
    g_get(BUF, b, 1u << 20);
    for (uint32_t i = 0; i < 1u << 20 && ok; i++) ok = b[i] == pat(51, 1000 * 512 + i);
    CHECK(ok, "and whole");
    free(b);
    CHECK(m_req(M_UNPLUG, 0, 2) == M_ACK && m_on() == 1, "then they go");
    /* gone memory in a request: an error, nothing touched */
    if (g_nvme) { k = n_rw(1, 1000, 1u << 20); n_ring(1); } else { k = (uint16_t)k_next; v_post(k_next++, VBLK_T_OUT, 1000, 1u << 20); v_kick(); }
    if (g_nvme) CHECK(answer(k, &st, 3000) && st, "a write from blocks that are gone fails (%d)", st);
    else CHECK(!answer(k, &st, 100) || st, "a write from blocks that are gone fails (%d)", st);
    CHECK(dev_setup() && !m_pins(), "set up again");
    /* resets under a transfer: the device's, then the machine's */
    for (int m = 0; m < 2; m++) {
        CHECK(m_req(M_PLUG, 0, 2) == M_ACK, "back");
        A_ST(&pw_slow, 1);
        start_write(3000, 52 + m, &k);
        CHECK(wait_flag(&pw_in, 2000) && m_pins() >= 2, "the write runs");
        if (!m) {
            LOCK();
            mmio_write(BAR + 0x14, g_nvme ? 4 : 1, 0);
            CHECK(!m_pins(), "a device reset waited for the transfer and drops its pins");
            UNLOCK();
            A_ST(&pw_slow, 0);
            CHECK(dev_setup(), "set up again");
            A_ST(&pw_slow, 1);
            start_write(3000, 60, &k);
            CHECK(wait_flag(&pw_in, 2000) && m_req(M_UNPLUG, 0, 2) == M_BUSY, "the next transfer's are its own");
            A_ST(&pw_slow, 0);
            CHECK(answer(k, &st, 3000) && st == 0 && !m_pins() && m_req(M_UNPLUG, 0, 2) == M_ACK, "and end with it (%d)", st);
        } else {
            LOCK(); machine_reset(); pci_bios_place(); cfg_wr(4, 2, 6); bar_get(); UNLOCK();
            A_ST(&pw_slow, 0);
            CHECK(!m_on() && !m_pins(), "a machine reset: no block stays (%d)", m_on());
            usleep(50000);
            CHECK(!m_pins() && !in_use(), "the worker is out of it");
        }
    }
}

static int shst(void) { return (int)(mr(0x1C, 4) >> 2 & 3); }
static void test_nvme_only(void)
{
    /* CC.SHN: after the write before it, the lock free, a reset forgets it */
    uint16_t k, cid;
    int st;
    const char *why;
    for (int again = 0; again < 2; again++) {
        A_ST(&stub_flush_gate, 1);
        start_write(1000, 30 + again, &k);
        uint64_t t = now_ms();
        mw(0x14, 4, (uint32_t)mr(0x14, 4) | 1u << 14);
        CHECK(now_ms() - t < 100 && shst() == 1, "shutdown notification: SHST occurring (%d)", shst());
        CHECK(wait_flag(&stub_flush_in, 2000) && file_has(1000, 1u << 20, 30 + again), "the flush, after the write");
        LOCK(); int busy = nvme_busy(&why); UNLOCK();
        CHECK(busy && keys_for(100) < 50, "busy, the keys do not wait");
        if (again) mw(0x14, 4, 0);
        A_ST(&stub_flush_gate, 0);
        for (int i = 0; i < 2000 && !again && shst() != 2; i++) usleep(1000);
        CHECK(nvme_quiesce() && shst() == (again ? 0 : 2), again ? "a reset forgot it" : "SHST done");
        if (!again) { mw(0x14, 4, 0); }
        CHECK(dev_setup(), "set up again");
    }
    /* a completion queue with room for one */
    static uint8_t z[64];
    g_put(IOCQ + 0x4000, z, 32);
    CHECK(!n_admin(0x05, IOCQ + 0x4000, 2u | 1u << 16, 1u) && !n_admin(0x01, IOSQ + 0x4000, 2u | 15u << 16, 1u | 2u << 16), "queue pair 2");
    sqb[2] = IOSQ + 0x4000; cqb[2] = IOCQ + 0x4000; sqn[2] = 16; cqn[2] = 2; sqt[2] = cqh[2] = 0; cqp[2] = 1;
    uint16_t c[5];
    for (int i = 0; i < 5; i++) c[i] = n_post(2, 0x00, 1, 0, 0, 0, 0, 0);
    n_ring(2);
    CHECK(nvme_quiesce(), "the worker stops at the full queue");
    int ok = 1;
    for (int i = 0; i < 5; i++) ok &= n_wait(2, &cid, &st, 2000) && cid == c[i] && !st;
    CHECK(ok && !n_wait(2, &cid, &st, 20), "each flush once there is room, in order, once");
}

/* ------------------------------------------------------ the image formats */
#define PG 4096u
#define CHUNK 16u                   /* pages; the guest writes the even chunks, INT 13h the odd ones */
#define NPG (DSZ / PG)
typedef struct { Disk *d; int16_t seed[NPG]; unsigned rnd; const char *who; } Model;   /* a page: pat(seed), 0 = zeros, -1 = not known */
static Model g_model, bios_model, other_model;
static Disk other;
static int quit;
static unsigned rnd(Model *m) { m->rnd = m->rnd * 1103515245u + 12345u; return m->rnd >> 8; }
static void pages_make(uint8_t *b, uint32_t pg, uint32_t n, int seed)
{
    for (uint32_t i = 0; i < n * PG; i++) b[i] = seed ? pat(seed, (uint64_t)pg * PG + i) : 0;
}
static int pages_ok(const Model *m, const uint8_t *b, uint32_t pg, uint32_t n)
{
    for (uint32_t p = 0; p < n; p++) {
        int sd = m->seed[pg + p];
        if (sd < 0) continue;
        for (uint32_t i = 0; i < PG; i++) {
            uint64_t at = (uint64_t)(pg + p) * PG + i;
            if (b[p * PG + i] == (sd ? pat(sd, at) : 0)) continue;
            fprintf(stderr, "%s: byte %llu is %02X, not pattern %d\n", m->who, (unsigned long long)at, b[p * PG + i], sd);
            return 0;
        }
    }
    return 1;
}
/* n pages from *pg: inside one chunk of the given parity */
static uint32_t pick(Model *m, int odd, uint32_t *pg)
{
    uint32_t c = (rnd(m) % (NPG / CHUNK / 2)) * 2 + (uint32_t)odd, p = rnd(m) % CHUNK;
    *pg = c * CHUNK + p;
    return 1 + rnd(m) % (CHUNK - p);
}
/* INT 13h's calls: disk_rw() on the guest's disk, the lock held */
static int bios_bad, bios_ops;
static void *bios_main(void *a)
{
    static uint8_t b[CHUNK * PG];
    (void)a;
    while (!A_LD(&quit)) {
        Model *m = &bios_model;
        uint32_t pg, n = pick(m, 1, &pg);
        int wr = rnd(m) & 1, sd = 1 + (int)(rnd(m) % 250);
        if (wr) pages_make(b, pg, n, sd);
        LOCK();
        int ok = disk_rw(&hd, (uint64_t)pg * 8, n * 8, b, wr);
        UNLOCK();
        if (wr) for (uint32_t i = 0; i < n; i++) m->seed[pg + i] = (int16_t)sd;
        if (!ok || (!wr && !pages_ok(m, b, pg, n))) bios_bad++;
        bios_ops++;
        usleep(200);
    }
    return NULL;
}
/* another disk of the same format, as its device's worker runs it */
static int other_bad, other_ops;
static void *other_main(void *a)
{
    static uint8_t b[CHUNK * PG];
    (void)a;
    while (!A_LD(&quit)) {
        Model *m = &other_model;
        uint32_t pg, n = pick(m, (int)(rnd(m) & 1), &pg);
        int wr = rnd(m) & 1, sd = 1 + (int)(rnd(m) % 250), err;
        if (wr) pages_make(b, pg, n, sd);
        LOCK();
        disk_io_out(&other);
        int ok = disk_io_rw(&other, (uint64_t)pg * 8, n * 8, b, wr, &err);
        if (rnd(m) % 8 == 0) ok &= disk_io_flush(&other, &err);
        disk_io_back(&other);
        UNLOCK();
        if (wr) for (uint32_t i = 0; i < n; i++) m->seed[pg + i] = (int16_t)sd;
        if (!ok || (!wr && !pages_ok(m, b, pg, n))) other_bad++;
        other_ops++;
    }
    return NULL;
}
/* one request of the guest's: op 0 write, 1 read, 2 flush, 3 write zeroes (unmap), 4 discard */
static uint16_t guest_send(int op, uint32_t pg, uint32_t n)
{
    static const uint32_t vt[5] = { VBLK_T_OUT, VBLK_T_IN, VBLK_T_FLUSH, VBLK_T_WRITE_ZEROES, VBLK_T_DISCARD };
    uint64_t lba = (uint64_t)pg * 8;
    uint32_t cnt = n * 8;
    uint8_t rg[16] = { 0 };
    uint16_t k;
    if (g_nvme) {
        memcpy(rg + 4, &cnt, 4); memcpy(rg + 8, &lba, 8);
        if (op == 4) g_put(BUF, rg, 16);
        k = op < 2 ? n_rw(!op, lba, n * PG) : op == 2 ? n_post(1, 0x00, 1, 0, 0, 0, 0, 0) :
            op == 3 ? n_post(1, 0x08, 1, 0, 0, (uint32_t)lba, 0, (cnt - 1) | 1u << 25) : n_post(1, 0x09, 1, BUF, 0, 0, 4, 0);
        n_ring(1);
        return k;
    }
    memcpy(rg, &lba, 8); memcpy(rg + 8, &cnt, 4); rg[12] = op == 3;
    if (op > 2) g_put(BUF, rg, 16);
    if (k_next >= KN) k_next = 0;
    k = (uint16_t)k_next++;
    v_post(k % 1024, vt[op], lba, op < 2 ? n * PG : op == 2 ? 0 : 16);
    v_kick();
    return (uint16_t)(k % 1024);
}
/* `disk grow`, as a control client asks for it */
static int grow_bad, grow_ops;
static void *grow_main(void *a)
{
    char size[16], msg[1200];
    (void)a;
    for (unsigned mb = (DSZ >> 20) + 3; !A_LD(&quit); mb += 3) {
        snprintf(size, sizeof size, "%u", mb);
        if (!ctl_disk_grow("hd", size, msg, sizeof msg)) { fprintf(stderr, "%s\n", msg); grow_bad++; }
        grow_ops++;
        usleep(100000);
    }
    return NULL;
}
static void test_format(const char *dir, const char *fmt)
{
    int grows = strcmp(fmt, "vhd") && strcmp(fmt, "vhdxdiff");   /* (differencing images have their parent's size) */
    static uint8_t b[CHUNK * PG];
    char base[400], p2[512];
    pthread_t t1, t2, t3;
    Model *m = &g_model;
    int ops = 0, resets = 0, st;
    snprintf(base, sizeof base, "%s/other", dir);
    image_make(fmt, base, p2, sizeof p2);
    LOCK();
    if (!image_open(&other, p2, 1)) die("open %s", p2);
    UNLOCK();
    m->rnd = 1; bios_model.rnd = 2; other_model.rnd = 3;
    m->who = "guest"; bios_model.who = "INT 13h"; other_model.who = "the other disk";
    if (pthread_create(&t1, NULL, bios_main, NULL) || pthread_create(&t2, NULL, other_main, NULL) ||
        (grows && pthread_create(&t3, NULL, grow_main, NULL))) die("no thread");
    for (uint64_t end = now_ms() + 2500; now_ms() < end && !fails; ops++) {
        uint32_t pg, n = pick(m, 0, &pg), o = rnd(m) % 16;
        int op = o < 7 ? 0 : o < 12 ? 1 : o < 13 ? 2 : o < 15 ? 3 : 4, sd = op ? 0 : 1 + (int)(rnd(m) % 250);
        if (!op) { pages_make(b, pg, n, sd); g_put(BUF, b, n * PG); }
        uint16_t k = guest_send(op, pg, n);
        int rst = rnd(m) % 64 == 0;
        if (rst) {   /* a reset under it: what it wrote is not known */
            CHECK(dev_setup(), "reset and set up");
            resets++;
        } else {
            st = -1;
            CHECK(answer(k, &st, 5000) && st == 0, "op %d at page %u: status %d", op, pg, st);
        }
        if (op == 1 && !rst) { g_get(BUF, b, n * PG); CHECK(pages_ok(m, b, pg, n), "read back at page %u", pg); }
        if (op == 0 || op > 2) for (uint32_t i = 0; i < n; i++) m->seed[pg + i] = (int16_t)(rst || op == 4 ? -1 : sd);
    }
    A_ST(&quit, 1);
    pthread_join(t1, NULL); pthread_join(t2, NULL);
    if (grows) pthread_join(t3, NULL);
    char why[200];
    CHECK(snap_dev_quiesce(why, sizeof why) && !in_use(), "idle at the end");
    CHECK(!bios_bad && !other_bad && ops > 50 && bios_ops > 50 && other_ops > 50, "%d bad of %d INT 13h calls, %d of %d on the other disk, %d guest requests",
          bios_bad, bios_ops, other_bad, other_ops, ops);
    CHECK(!grow_bad && (!grows || grow_ops > 5), "%d of %d grows refused", grow_bad, grow_ops);
    /* what a new open of the files reads */
    Disk now[2];
    LOCK();
    if (!image_open(&now[0], g_img, 0) || !image_open(&now[1], p2, 0)) die("open again");
    CHECK(now[0].nsec == hd.nsec && hd.nsec == ((DSZ >> 20) + 3u * (uint64_t)grow_ops) * 2048, "the image has the new size");
    int bad = 0;
    for (uint32_t c = 0; c < NPG / CHUNK; c++) {
        if (!disk_rw(&now[0], (uint64_t)c * CHUNK * 8, CHUNK * 8, b, 0) || !pages_ok(c & 1 ? &bios_model : m, b, c * CHUNK, CHUNK)) bad++;
        if (!disk_rw(&now[1], (uint64_t)c * CHUNK * 8, CHUNK * 8, b, 0) || !pages_ok(&other_model, b, c * CHUNK, CHUNK)) bad++;
    }
    UNLOCK();
    CHECK(!bad, "%d chunks differ in the files", bad);
    fprintf(stderr, "%s: %d guest requests, %d resets, %d INT 13h calls, %d on the other disk, %d grows\n", fmt, ops, resets, bios_ops, other_ops, grow_ops);
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: test_disk_worker DIR virtio|nvme [inline|FORMAT]\n"); return 2; }
    g_nvme = !strcmp(argv[2], "nvme");
    g_inline = argc > 3 && !strcmp(argv[3], "inline");
    g_mem = argc > 3 && !strcmp(argv[3], "mem");
    const char *fmt = argc > 3 && !g_inline && !g_mem ? argv[3] : NULL;
    machine_up(argv[1], fmt ? fmt : "raw");
    CHECK(dev_setup(), "the driver set the device up");
    if (g_mem) {
        test_mem();
        printf("%d checks, %d failed\n", checks, fails);
        return fails ? 1 : 0;
    }
    if (fmt) {
        fprintf(stderr, "-- format %s\n", fmt); test_format(argv[1], fmt);
        printf("%d checks, %d failed\n", checks, fails);
        return fails ? 1 : 0;
    }
    fprintf(stderr, "-- vcpu\n");  test_vcpu_free();
    if (!g_inline) {
        fprintf(stderr, "-- slow flush\n");     test_slow_flush();
        fprintf(stderr, "-- reset, flush\n");   test_reset_in_flush();
        fprintf(stderr, "-- refused flush\n");  test_refused_flush();
        if (g_nvme) { fprintf(stderr, "-- nvme\n"); test_nvme_only(); }
        fprintf(stderr, "-- flush\n");   test_flush_order();
        fprintf(stderr, "-- reset\n");   test_reset_in_flight();
        fprintf(stderr, "-- quiesce\n"); test_quiesce();
        fprintf(stderr, "-- held\n");    test_held();
        fprintf(stderr, "-- grow\n");    test_grow();
    }
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
