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
 *
 *   test_disk_worker DIR virtio|nvme [inline]
 *   (tests/test_disk_worker.sh: ASan+UBSan, TSan; `inline` runs with
 *   VSLOP_DEBUG=diskinline, no worker, and expects the vCPU to wait - the
 *   check that the test sees the problem it is for)
 */
#define STUB_OWN_FILES
#define STUB_OWN_LOCK
#define host_thread    stub_host_thread_unused
#define host_event_new stub_host_event_new_unused
#define host_event_set stub_host_event_set_unused
#define host_event_wait stub_host_event_wait_unused
#include "control_stub.h"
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
static int pw_slow, pw_fail, pw_in, pw_done;   /* atomic */
#define A_LD(p) __atomic_load_n((p), __ATOMIC_SEQ_CST)
#define A_ST(p, v) __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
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
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }

/* -------------------------------------------------------- the machine */
#define DSZ (64u << 20)
static char g_img[512];
static int g_nvme, g_inline;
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
#define BUF 0x400000u               /* data, 4 MB */

static void machine_up(const char *dir)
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
    snprintf(g_img, sizeof g_img, "%s/disk.raw", dir);
    int fd = open(g_img, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)DSZ)) die("disk");
    close(fd);
    if (!disk_open(&hd, g_img, 1, 512)) die("open disk");
    hd_geom(&hd);
    LOCK();
    legacy_devices_register();
    machine_reset();
    pci_bios_place();
    cfg_wr(4, 2, 6);
    BAR = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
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
    uint64_t feat = VBLK_F_FLUSH | VIRTIO_F_VERSION_1;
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
static uint8_t v_sts(int k) { uint8_t s; g_get(STS + (uint32_t)k, &s, 1); return s; }

/* ------------------------------------------------- the NVMe driver */
#define ASQ  0x100000u
#define ACQ  0x102000u
#define AQN  16u
#define IOSQ 0x110000u
#define IOCQ 0x118000u
#define IOQN 64u
#define PRPL 0x120000u
static uint32_t sqt[2], cqh[2], cqp[2], cqn[2], sqn[2];
static uint64_t sqb[2], cqb[2];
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

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: test_disk_worker DIR virtio|nvme [inline]\n"); return 2; }
    g_nvme = !strcmp(argv[2], "nvme");
    g_inline = argc > 3 && !strcmp(argv[3], "inline");
    machine_up(argv[1]);
    CHECK(dev_setup(), "the driver set the device up");
    fprintf(stderr, "-- vcpu\n");  test_vcpu_free();
    if (!g_inline) {
        fprintf(stderr, "-- flush\n");   test_flush_order();
        fprintf(stderr, "-- reset\n");   test_reset_in_flight();
        fprintf(stderr, "-- quiesce\n"); test_quiesce();
        fprintf(stderr, "-- held\n");    test_held();
    }
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
