// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_ahci_worker.c - AHCI's worker thread (src/dev/dev_ahci.c, review
 * D14/D15, SEC-006 family) with real threads and a real recursive device
 * lock, no hypervisor: the test's main thread is a vCPU that takes the
 * lock for each register access, as the platforms do.
 *
 *   - a small command finishes inside the PxCI write (inline)
 *   - a 32 MB write and read go to the worker; while they run the
 *     "vCPU" gets the lock again and again (it is let go between chunks),
 *     and the data is right afterwards, in the image file and guest RAM
 *   - 8 NCQ reads of 8 MB at once, all complete (Set Device Bits)
 *   - an ATAPI read of 12 MB from the CD on port 1 through the worker
 *   - PxCMD.ST off, COMRESET and an HBA reset while the worker is in the
 *     middle of a command: the command is dropped, the port works after
 *   - a held write (host drive "full") on the worker: the machine pauses,
 *     the retry completes it with the data intact
 *   - FLUSH CACHE and FUA writes: flushed to the host; on the worker, never
 *     inside the PxCI write, and with the lock let go while the host
 *     flushes (Linux guests: blk_mq_requeue_work "hogged CPU"); a port
 *     reset meanwhile drops the command, detach and snapshots refuse
 *
 *   test_ahci_worker DIR      (tests/test_ahci_worker.sh: ASan+UBSan, TSan)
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

/* files: real, with "drive full" on demand (only touched under the lock) */
static int pw_all_fail;
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    int fd = open(path, (rw ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0 && rw) { fd = open(path, O_RDONLY | O_CLOEXEC); *ro = 1; }
    if (fd < 0) return 0;
    *f = fd;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return pread(f, buf, n, (off_t)off) == (ssize_t)n; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    if (pw_all_fail) { stub_ioerr = HOST_IO_FULL; return 0; }
    return pwrite(f, buf, n, (off_t)off) == (ssize_t)n;
}
void host_close(HostFile f) { close(f); }
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }

/* -------------------------------------------------------- the machine */
#define RAMSZ (200u << 20)
#define DSZ   (160u << 20)
#define CDSZ  (16u << 20)
#define DATA  0x1000000u          /* guest buffers from 16 MB */
#define CLB   0x20000u
#define FB    0x21000u
#define CTB   0x30000u            /* one 4 KB table per slot */
static char g_img[512], g_iso[512];
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint8_t pat(int seed, uint64_t off) { return (uint8_t)(seed * 37 + off * 13 + (off >> 9) * 7 + (off >> 20) + 1); }
static void mkfile(const char *path, uint64_t size, int seed)
{
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, (off_t)size)) die("create %s", path);
    if (seed) {
        static uint8_t b[1 << 20];
        for (uint64_t o = 0; o < size; o += sizeof b) {
            for (uint32_t i = 0; i < sizeof b; i++) b[i] = pat(seed, o + i);
            if (pwrite(fd, b, sizeof b, (off_t)o) != (ssize_t)sizeof b) die("fill %s", path);
        }
    }
    close(fd);
}
static void machine_up(const char *dir)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
    ram_size = RAMSZ; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = 1;
    g_disk_reserve = 0;
    snprintf(g_img, sizeof g_img, "%s/disk.raw", dir);
    snprintf(g_iso, sizeof g_iso, "%s/cd.iso", dir);
    mkfile(g_img, DSZ, 0);
    mkfile(g_iso, CDSZ, 9);
    if (!disk_open(&hd, g_img, 1, 512)) die("open disk");
    hd_geom(&hd);
    if (!disk_open(&cd, g_iso, 0, 2048)) die("open cd");
    cd.drive = 1;
    LOCK();
    legacy_devices_register();
    CHECK(ahci.wk_evt != NULL, "the worker started");
    machine_reset();
    pci_bios_place();
    for (int n = 0; n < pci_nfns; n++) {
        pci_fns[n].cfg[0x04] |= 7;
        if (pci_fns[n].cfg_written) pci_fns[n].cfg_written(&pci_fns[n]);
    }
    UNLOCK();
}

/* register access as a vCPU does it: under the lock */
static uint64_t abar(void) { return pci_bar_addr(ahci.pci, 5); }
static uint32_t preg(int port, uint32_t off)
{
    LOCK();
    uint32_t v = (uint32_t)mmio_read(abar() + 0x100 + 0x80u * (uint32_t)port + off, 4);
    UNLOCK();
    return v;
}
static void pwreg(int port, uint32_t off, uint32_t v)
{
    LOCK();
    mmio_write(abar() + 0x100 + 0x80u * (uint32_t)port + off, 4, v);
    UNLOCK();
}
static uint32_t clb(int port) { return CLB + 0x400u * (uint32_t)port; }
static uint32_t ctb(int port, int slot) { return CTB + 0x20000u * (uint32_t)port + 0x1000u * (uint32_t)slot; }
static void port_start(int port)
{
    pwreg(port, 0x18, 0);
    pwreg(port, 0x00, clb(port)); pwreg(port, 0x04, 0); pwreg(port, 0x08, FB + 0x100u * (uint32_t)port); pwreg(port, 0x0C, 0);
    pwreg(port, 0x10, 0xFFFFFFFFu);
    pwreg(port, 0x14, 0xFFFFFFFFu);
    pwreg(port, 0x18, 0x10); pwreg(port, 0x18, 0x11);
}
/* a command in `slot` with its data at guest address `buf`, in 4 MB PRD
 * entries; ncq_tag >= 0: READ/WRITE FPDMA QUEUED; atapi: a READ(12) packet */
static void cmd_build(int port, int slot, uint8_t cmd, uint64_t lba, uint32_t cnt, int wr, uint32_t buf, uint64_t bytes,
                      int ncq_tag, const uint8_t *packet)
{
    LOCK();
    uint32_t nprd = (uint32_t)((bytes + (4u << 20) - 1) >> 22);
    uint8_t *h = gpa_ptr(clb(port) + 32u * (uint32_t)slot, 32), *t = gpa_ptr(ctb(port, slot), 0x80 + 16 * nprd);
    memset(h, 0, 32); memset(t, 0, 0x80 + 16 * nprd);
    put32(h, 5u | (wr ? 1u << 6 : 0) | (packet ? 1u << 5 : 0) | nprd << 16);
    put32(h + 8, ctb(port, slot));
    t[0] = 0x27; t[1] = 0x80; t[2] = cmd;
    t[4] = (uint8_t)lba; t[5] = (uint8_t)(lba >> 8); t[6] = (uint8_t)(lba >> 16); t[7] = 0x40;
    t[8] = (uint8_t)(lba >> 24); t[9] = (uint8_t)(lba >> 32); t[10] = (uint8_t)(lba >> 40);
    t[12] = (uint8_t)cnt; t[13] = (uint8_t)(cnt >> 8);
    if (ncq_tag >= 0) { t[3] = (uint8_t)cnt; t[11] = (uint8_t)(cnt >> 8); t[12] = (uint8_t)(ncq_tag << 3); t[13] = 0; }
    if (packet) { t[3] = 1; memcpy(t + 0x40, packet, 12); }   /* features: DMA */
    for (uint32_t i = 0; i < nprd; i++) {
        uint64_t k = bytes - ((uint64_t)i << 22) < (4u << 20) ? bytes - ((uint64_t)i << 22) : (4u << 20);
        put32(t + 0x80 + 16 * i, buf + (i << 22)); put32(t + 0x84 + 16 * i, 0); put32(t + 0x8C + 16 * i, (uint32_t)k - 1);
    }
    UNLOCK();
}
static void issue(int port, uint32_t ci, uint32_t sact)
{
    LOCK();
    if (sact) mmio_write(abar() + 0x100 + 0x80u * (uint32_t)port + 0x34, 4, sact);
    mmio_write(abar() + 0x100 + 0x80u * (uint32_t)port + 0x38, 4, ci);
    UNLOCK();
}
static void nap(void) { struct timespec t = { 0, 200000 }; nanosleep(&t, NULL); }
/* Wait for PxCI and PxSACT to clear; counts how often the "vCPU" got the
 * lock in the meantime. 0 = timed out. */
static int wait_done(int port, unsigned *got_lock)
{
    for (int i = 0; i < 100000; i++) {
        if (!preg(port, 0x38) && !preg(port, 0x34)) return 1;
        if (got_lock) (*got_lock)++;
        nap();
    }
    return 0;
}
static void fill_ram(uint32_t a, uint64_t n, int seed, uint64_t base)
{
    LOCK();
    uint8_t *g = gpa_ptr(a, n);
    for (uint64_t i = 0; i < n; i++) g[i] = pat(seed, base + i);
    UNLOCK();
}
static int ram_has(uint32_t a, uint64_t n, int seed, uint64_t base)
{
    LOCK();
    const uint8_t *g = gpa_ptr(a, n);
    int ok = 1;
    for (uint64_t i = 0; i < n && ok; i++) if (g[i] != pat(seed, base + i)) ok = 0;
    UNLOCK();
    return ok;
}
static int file_has(uint64_t off, uint64_t n, int seed)
{
    int fd = open(g_img, O_RDONLY);
    uint8_t *b = malloc((size_t)n);
    int ok = fd >= 0 && b && pread(fd, b, n, (off_t)off) == (ssize_t)n;
    for (uint64_t i = 0; i < n && ok; i++) if (b[i] != pat(seed, off + i)) ok = 0;
    free(b);
    if (fd >= 0) close(fd);
    return ok;
}
static int port_err(int port) { return (preg(port, 0x10) & 0x40000000u) != 0; }
static unsigned flushes(void) { return __atomic_load_n(&stub_flushes, __ATOMIC_SEQ_CST); }
static void flush_fail(int on) { __atomic_store_n(&stub_flush_fail, on, __ATOMIC_SEQ_CST); }
static void flush_gate(int on) { __atomic_store_n(&stub_flush_gate, on, __ATOMIC_SEQ_CST); }
static int flush_in(void) { return __atomic_load_n(&stub_flush_in, __ATOMIC_SEQ_CST); }
static int wait_err(int port) { for (int i = 0; i < 100000; i++) { if (port_err(port)) return 1; nap(); } return 0; }
/* wait until the worker has taken the port and is part way through */
static void until_worker_busy(int port)
{
    for (int i = 0; i < 100000 && preg(port, 0x38); i++) {
        LOCK();
        int w = ahci.wk_port[port];
        UNLOCK();
        if (w) return;
        nap();
    }
}

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "usage: test_ahci_worker DIR\n"); return 2; }
    machine_up(argv[1]);
    port_start(0);
    port_start(1);

    /* small: inline, done when the write returns */
    fill_ram(DATA, 64 << 10, 1, 0);
    cmd_build(0, 0, 0x35, 0, 128, 1, DATA, 64 << 10, -1, NULL);
    issue(0, 1, 0);
    CHECK(!preg(0, 0x38) && !port_err(0), "64 KB write: finished inside the PxCI write");
    CHECK(file_has(0, 64 << 10, 1), "64 KB write: in the file");

    /* FLUSH CACHE (EXT) reaches the host's disk (it used to answer "done"
     * and flush nothing); a failed host flush is the guest's error */
    for (int f = 0; f < 2; f++) {
        unsigned before = flushes();
        cmd_build(0, 0, f ? 0xEA : 0xE7, 0, 0, 0, DATA, 0, -1, NULL);
        issue(0, 1, 0);
        CHECK(wait_done(0, NULL) && !port_err(0) && flushes() == before + 1,
              "FLUSH CACHE%s: one host flush, no error (%u)", f ? " EXT" : "", flushes() - before);
    }
    flush_fail(1);
    cmd_build(0, 0, 0xEA, 0, 0, 0, DATA, 0, -1, NULL);
    issue(0, 1, 0);
    CHECK(wait_err(0), "FLUSH CACHE EXT, the host's flush fails: the guest gets an error");
    flush_fail(0);
    LOCK(); mmio_write(abar() + 0x100 + 0x10, 4, 0xFFFFFFFFu); UNLOCK();   /* clear PxIS */
    port_start(0);
    CHECK(!port_err(0), "after the failed flush: the port works again");

    /* IDENTIFY says there is a write cache (word 82 bit 5), on (85 bit 5),
     * so guests send flushes; SET FEATURES 82h turns it off: every write
     * is then flushed; 02h turns it on again */
    for (int round = 0; round < 3; round++) {
        if (round) {
            cmd_build(0, 0, 0xEF, 0, 0, 0, DATA, 0, -1, NULL);
            LOCK(); gpa_ptr(ctb(0, 0), 0x80)[3] = round == 1 ? 0x82 : 0x02; UNLOCK();
            issue(0, 1, 0);
            CHECK(wait_done(0, NULL) && !port_err(0), "SET FEATURES %02X: done", round == 1 ? 0x82 : 0x02);
        }
        cmd_build(0, 0, 0xEC, 0, 0, 0, DATA, 512, -1, NULL);
        issue(0, 1, 0);
        CHECK(wait_done(0, NULL) && !port_err(0), "IDENTIFY (round %d): done", round);
        LOCK(); const uint8_t *id = gpa_ptr(DATA, 512);
        unsigned w82 = id ? (unsigned)(id[164] | id[165] << 8) : 0, w85 = id ? (unsigned)(id[170] | id[171] << 8) : 0; UNLOCK();
        CHECK((w82 & 0x20) && !(w85 & 0x20) == (round == 1), "IDENTIFY (round %d): write cache supported (%04X), %s (%04X)",
              round, w82, round == 1 ? "off" : "on", w85);
        unsigned before = flushes();
        fill_ram(DATA, 4096, 9, 64 * 512);
        cmd_build(0, 0, 0x35, 64, 8, 1, DATA, 4096, -1, NULL);
        issue(0, 1, 0);
        CHECK(wait_done(0, NULL) && !port_err(0) && file_has(64 * 512, 4096, 9), "write (round %d): in the file", round);
        CHECK((flushes() != before) == (round == 1), "write (round %d): %s (%u flushes)", round,
              round == 1 ? "flushed: the cache is off" : "not flushed: the cache is on", flushes() - before);
    }

    /* an NCQ write with FUA (device bit 7) is flushed before it is done */
    for (int fua = 0; fua < 2; fua++) {
        unsigned before = flushes();
        fill_ram(DATA, 4096, 10 + fua, 128 * 512);
        cmd_build(0, 0, 0x61, 128, 8, 1, DATA, 4096, 0, NULL);
        LOCK(); gpa_ptr(ctb(0, 0), 0x80)[7] = (uint8_t)(0x40 | (fua ? 0x80 : 0)); UNLOCK();
        issue(0, 1, 1);
        CHECK(wait_done(0, NULL) && !port_err(0) && file_has(128 * 512, 4096, 10 + fua), "NCQ write%s: in the file", fua ? " FUA" : "");
        CHECK((flushes() != before) == fua, "NCQ write%s: %u flushes", fua ? " FUA" : "", flushes() - before);
    }

    /* A host flush takes milliseconds (hundreds on a busy drive). Inside
     * the PxCI write it held the guest's CPU that long, and every CPU's
     * device access waited for the lock: a Linux guest logged
     * "blk_mq_requeue_work hogged CPU for >10000us". FLUSH CACHE and a
     * FUA write go to the worker, which flushes with the lock let go. */
    for (int k = 0; k < 2; k++) {
        static const char *what[2] = { "FLUSH CACHE EXT", "NCQ write FUA" };
        flush_gate(1);
        if (k) {
            fill_ram(DATA, 4096, 12, 256 * 512);
            cmd_build(0, 0, 0x61, 256, 8, 1, DATA, 4096, 0, NULL);
            LOCK(); gpa_ptr(ctb(0, 0), 0x80)[7] = 0xC0; UNLOCK();
            issue(0, 1, 1);
        } else {
            cmd_build(0, 0, 0xEA, 0, 0, 0, DATA, 0, -1, NULL);
            issue(0, 1, 0);
        }
        CHECK(preg(0, 0x38) || preg(0, 0x34), "%s: not done inside the PxCI write (handed to the worker)", what[k]);
        for (int i = 0; i < 100000 && !flush_in(); i++) nap();
        CHECK(flush_in(), "%s: the worker is in the host's flush", what[k]);
        LOCK();   /* while the host flushes, a vCPU gets the lock: the worker let go of it */
        int fl = ahci.flushing[0], unl = hd.unlocked_io;
        char why[200] = "";
        int det = ahci_hotplug(0, NULL, why, sizeof why);
        snap_err[0] = 0;
        int snap = snap_dev_check();
        char rw[200] = "";
        int reo = disk_reopen(&hd, rw, sizeof rw);
        UNLOCK();
        CHECK(flush_in() && fl && unl == 1, "%s: a vCPU has the lock while the host flushes (flushing %d, unlocked_io %d)",
              what[k], fl, unl);
        CHECK(!det && !snap && reo == 0, "%s: meanwhile detach (%s), snapshot save (%s) and disk reopen (%d) wait",
              what[k], why, snap_err, reo);
        flush_gate(0);
        CHECK(wait_done(0, NULL) && !port_err(0), "%s: completes once the host's flush is done", what[k]);
        LOCK(); fl = ahci.flushing[0]; unl = hd.unlocked_io; UNLOCK();
        CHECK(!fl && !unl, "%s: nothing left marked in use (%d, %d)", what[k], fl, unl);
        if (k) CHECK(file_has(256 * 512, 4096, 12), "%s: the data in the file", what[k]);
    }
    /* a port reset while the host flushes: the command is dropped, the port works after */
    flush_gate(1);
    cmd_build(0, 0, 0xE7, 0, 0, 0, DATA, 0, -1, NULL);
    issue(0, 1, 0);
    for (int i = 0; i < 100000 && !flush_in(); i++) nap();
    pwreg(0, 0x18, 0x10);                     /* PxCMD.ST off */
    CHECK(!preg(0, 0x38), "PxCMD.ST off during a worker flush: PxCI cleared");
    pwreg(0, 0x10, 0xFFFFFFFFu);              /* PxIS clear: a D2H FIS from now on would be the dropped command's */
    flush_gate(0);
    for (int i = 0; i < 2000; i++) { LOCK(); int w = ahci.wk_port[0] || ahci.flushing[0]; UNLOCK(); if (!w) break; nap(); }
    LOCK(); int bad = ahci.flushing[0] || hd.unlocked_io || (ahci.p[0].is & 1); UNLOCK();
    CHECK(!bad, "PxCMD.ST off during a worker flush: dropped, no stale completion");
    port_start(0);
    fill_ram(DATA, 4096, 13, 4096);
    cmd_build(0, 0, 0x35, 8, 8, 1, DATA, 4096, -1, NULL);
    issue(0, 1, 0);
    CHECK(wait_done(0, NULL) && !port_err(0) && file_has(4096, 4096, 13), "PxCMD.ST off during a worker flush: the port works after");

    /* 32 MB write (65535 sectors, the most one command moves): the worker,
     * the lock let go between chunks */
    uint64_t big = 65535u * 512;
    fill_ram(DATA, big, 2, 1u << 20);
    unsigned got = 0;
    cmd_build(0, 1, 0x35, 2048, (uint32_t)(big / 512), 1, DATA, big, -1, NULL);
    LOCK(); uint64_t y0 = ahci.wk_yields; UNLOCK();
    issue(0, 2, 0);
    CHECK(preg(0, 0x38) == 2, "32 MB write: handed to the worker (PxCI still set after the write)");
    CHECK(wait_done(0, &got) && !port_err(0), "32 MB write: completes");
    LOCK(); uint64_t yields = ahci.wk_yields - y0; UNLOCK();
    CHECK(got >= 1 && yields >= 7, "32 MB write: the worker let go of the lock %llu times (the vCPU had it %u times)",
          (unsigned long long)yields, got);
    CHECK(file_has(1u << 20, big, 2), "32 MB write: data in the file");
    CHECK(preg(0, 0x10) & 1, "32 MB write: D2H FIS interrupt status");
    uint32_t prdbc;
    LOCK(); memcpy(&prdbc, gpa_ptr(clb(0) + 32 + 4, 4), 4); UNLOCK();
    CHECK(prdbc == big, "32 MB write: PRDBC %u", prdbc);

    /* 64 MB read back (most of it from what was just written) */
    LOCK(); memset(gpa_ptr(DATA, 64u << 20), 0, 64u << 20); UNLOCK();
    cmd_build(0, 2, 0x25, 2048, 65535, 0, DATA, 65535u * 512, -1, NULL);
    got = 0;
    issue(0, 4, 0);
    CHECK(wait_done(0, &got) && !port_err(0), "32 MB read (65535 sectors): completes");
    CHECK(ram_has(DATA, big, 2, 1u << 20), "32 MB read: the data");

    /* NCQ: 8 reads of 8 MB at once */
    LOCK(); memset(gpa_ptr(DATA, 64u << 20), 0, 64u << 20); UNLOCK();
    for (int k = 0; k < 8; k++)
        cmd_build(0, k, 0x60, 2048 + 16384u * (uint32_t)k, 16384, 0, DATA + ((uint32_t)k << 23), 8u << 20, k, NULL);
    got = 0;
    issue(0, 0xFF, 0xFF);
    CHECK(wait_done(0, &got) && !port_err(0), "8 NCQ reads of 8 MB: all complete");
    CHECK(ram_has(DATA, 24u << 20, 2, 1u << 20), "8 NCQ reads: the data");
    CHECK(preg(0, 0x10) & 8, "NCQ: Set Device Bits interrupt status");

    /* ATAPI READ(12) of 12 MB from port 1's CD */
    LOCK(); memset(gpa_ptr(DATA, 16u << 20), 0, 16u << 20); UNLOCK();
    uint8_t pk[12] = { 0xA8, 0, 0, 0, 0, 16, 0, 0, (12u << 20) / 2048 >> 8 & 0xFF, (12u << 20) / 2048 & 0xFF, 0, 0 };
    cmd_build(1, 0, 0xA0, 0, 0, 0, DATA, 12u << 20, -1, pk);
    got = 0;
    issue(1, 1, 0);
    CHECK(wait_done(1, &got) && !port_err(1), "ATAPI 12 MB read: completes");
    CHECK(ram_has(DATA, 12u << 20, 9, 16 * 2048), "ATAPI 12 MB read: the data");

    /* resets while the worker is in the middle of a 64 MB write */
    for (int how = 0; how < 3; how++) {
        static const char *what[3] = { "PxCMD.ST off", "COMRESET", "HBA reset" };
        cmd_build(0, 3, 0x35, 0, 65535, 1, DATA, 65535u * 512, -1, NULL);
        issue(0, 8, 0);
        until_worker_busy(0);
        if (how == 0) pwreg(0, 0x18, 0x10);
        else if (how == 1) { pwreg(0, 0x2C, 1); pwreg(0, 0x2C, 0); pwreg(0, 0x18, 0x10); }
        else { LOCK(); mmio_write(abar() + 4, 4, 1); UNLOCK(); }
        CHECK(!preg(0, 0x38), "%s during a worker command: PxCI cleared", what[how]);
        for (int i = 0; i < 2000; i++) { LOCK(); int w = ahci.wk_port[0]; UNLOCK(); if (!w) break; nap(); }
        LOCK(); int w = ahci.wk_port[0]; UNLOCK();
        CHECK(!w, "%s: the worker let go of the port", what[how]);
        if (how == 2) { LOCK(); mmio_write(abar() + 4, 4, 2); UNLOCK(); port_start(1); }   /* interrupts on again */
        port_start(0);
        fill_ram(DATA, 4096, 3 + how, 4096);
        cmd_build(0, 0, 0x35, 8, 8, 1, DATA, 4096, -1, NULL);
        issue(0, 1, 0);
        CHECK(wait_done(0, NULL) && !port_err(0) && file_has(4096, 4096, 3 + how), "%s: the port works after", what[how]);
    }

    /* a write the host refuses, on the worker: held, then retried */
    fill_ram(DATA, 24u << 20, 7, 0);
    LOCK(); pw_all_fail = 1; UNLOCK();
    cmd_build(0, 5, 0x35, 0, (24u << 20) / 512, 1, DATA, 24u << 20, -1, NULL);
    issue(0, 32, 0);
    for (int i = 0; i < 100000; i++) { LOCK(); int h = ahci.p[0].held; UNLOCK(); if (h) break; nap(); }
    LOCK();
    CHECK(ahci.p[0].held && disk_hold == DG_FULL && !ahci.wk_port[0], "held on the worker: port held, machine paused, worker let go");
    pw_all_fail = 0;
    disk_guard_resume();
    disk_guard_park();
    UNLOCK();
    CHECK(wait_done(0, NULL) && !port_err(0) && !disk_hold, "held write: completes after the retry");
    CHECK(file_has(0, 24u << 20, 7), "held write: the data in the file");

    /* ahci_quiesce (the snapshot-load guard; a load with the worker mid-command
     * used to drop it via gen++ and the guest's command errored only after the
     * 30 s SCSI timeout - release CI run 50621737557): idle -> 1 at once; a
     * worker command -> waits, then 1; a held command (PxCI still set) -> 0 */
    CHECK(ahci_quiesce(), "quiesce: idle machine returns 1");
    fill_ram(DATA, 8u << 20, 8, 0);
    cmd_build(0, 6, 0x35, 0, (8u << 20) / 512, 1, DATA, 8u << 20, -1, NULL);
    issue(0, 64, 0);
    until_worker_busy(0);
    CHECK(ahci_quiesce(), "quiesce: waits out the worker's command, returns 1");
    CHECK(wait_done(0, NULL) && !port_err(0), "quiesce: the command completed while quiescing");
    fill_ram(DATA, 24u << 20, 9, 0);
    LOCK(); pw_all_fail = 1; UNLOCK();
    cmd_build(0, 5, 0x35, 0, (24u << 20) / 512, 1, DATA, 24u << 20, -1, NULL);
    issue(0, 32, 0);
    for (int i = 0; i < 100000; i++) { LOCK(); int h = ahci.p[0].held; UNLOCK(); if (h) break; nap(); }
    LOCK();
    CHECK(ahci.p[0].held && !ahci.wk_port[0], "quiesce: held write parked the worker");
    UNLOCK();
    CHECK(!ahci_quiesce(), "quiesce: a held command (PxCI set) keeps it busy -> 0 after the bound");
    LOCK(); pw_all_fail = 0; disk_guard_resume(); disk_guard_park(); UNLOCK();
    CHECK(wait_done(0, NULL) && !port_err(0), "quiesce: the held write completes after the retry");
    CHECK(ahci_quiesce(), "quiesce: idle again -> 1");

    /* quiesce under concurrency (review 121). The real callers (control.c)
     * run snap_dev_quiesce only with the vCPUs parked - load without pause is
     * refused - so no new command can be submitted while quiesce waits; that
     * precondition is what makes the wait terminate. Here it is exercised by
     * draining repeatedly and by a concurrent COMRESET (a register write,
     * never a new command): no deadlock, and quiesce ends idle both times. */
    for (int k = 0; k < 20; k++) {
        fill_ram(DATA, 8u << 20, 10 + k, 0);
        cmd_build(0, 7, 0x35, 0, (8u << 20) / 512, 1, DATA, 8u << 20, -1, NULL);
        issue(0, 1u << 7, 0);
        until_worker_busy(0);
        CHECK(ahci_quiesce(), "quiesce drain %d: waits out the worker, returns 1", k);
        CHECK(wait_done(0, NULL) && !port_err(0) && !preg(0, 0x38), "quiesce drain %d: command completed, PxCI clear", k);
    }
    fill_ram(DATA, 8u << 20, 30, 0);
    cmd_build(0, 8, 0x35, 0, (8u << 20) / 512, 1, DATA, 8u << 20, -1, NULL);
    issue(0, 1u << 8, 0);
    until_worker_busy(0);
    pwreg(0, 0x2C, 1); pwreg(0, 0x2C, 0);   /* COMRESET from the "vCPU" side while quiesce waits */
    CHECK(ahci_quiesce(), "quiesce with a concurrent COMRESET: returns 1, no register-lock deadlock");
    for (int i = 0; i < 2000; i++) { LOCK(); int w = ahci.wk_port[0]; UNLOCK(); if (!w) break; nap(); }
    port_start(0);
    CHECK(ahci_quiesce(), "quiesce after the reset: idle -> 1");

    /* snap_load_ahci restores the whole port struct from a malloc'd temp:
     * fields the format does not save (held) must keep their LIVE values,
     * not malloc garbage - a garbage held wedged the port after a load and
     * commands hung until the 30 s SCSI timeout (release CI run
     * 50621737557). Dirty the heap first so the old bug is deterministic. */
    {
        SnapBuf b;
        CHECK(snap_build(&b), "snap_build for the AHCI load test: %s", snap_err);
        LOCK(); ahci.p[0].held = 0; UNLOCK();
        void *dirty = malloc(AHCI_PORTS * sizeof(AhciPort));
        if (dirty) { memset(dirty, 0xFF, AHCI_PORTS * sizeof(AhciPort)); free(dirty); }
        LOCK();
        int ok = snap_apply(b.p, b.n);
        int h = ahci.p[0].held;
        UNLOCK();
        CHECK(ok, "snap_apply: %s", snap_err);
        CHECK(h == 0, "AHCI load: unsaved port fields keep their live values (held=%d, not garbage)", h);
        free(b.p);
    }

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
