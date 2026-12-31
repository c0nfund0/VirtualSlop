// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_tpm.c - the TPM 2.0 device (src/dev/dev_tpm.c) with libtpms behind it,
 * driven through its memory-mapped registers the way a guest driver (Linux
 * tpm_crb, OVMF's Tcg2) does: request locality 0, cmdReady, command into the
 * buffer, START, wait for START to clear, read the response, goIdle. Also
 * checks the ACPI parts (dev_acpi.h): the TPM2 table and the DSDT device.
 *
 *   test_tpm first STATEFILE    new TPM: Startup, SelfTest, GetCapability,
 *                               GetRandom, PCR_Extend/PCR_Read,
 *                               CreatePrimary (ECC P-256 and RSA 2048), an NV
 *                               index defined and written; a guest-like
 *                               loop of 1000 NV writes (SEC-013: the file
 *                               is written at most once a second, the last
 *                               change at exit); a reset (power cycle) and
 *                               the NV index read back
 *   test_tpm again STATEFILE    a new process from the saved state: the NV
 *                               index is still there, PCR 16 is reset
 *   test_tpm snap STATEFILE     machine snapshots (new TPM): the TPM1
 *                               section round trip (NV back to the
 *                               snapshot's value, the file with it),
 *                               damaged / cut-short / oversize / another
 *                               VM's sections refused with nothing
 *                               changed, an older vslop's TPM0 hash rule
 * TPM_PROTECT=user: -tpm-protect user (the state file encrypted; a plain
 * one converted at the start, an encrypted one converted back without
 * it); TPM_UUID=b: another VM's UUID. The crypt layer is the real DPAPI in
 * the Windows build (src/host/tpm_dpapi_win.c), tests/stub_tpm_crypt.h in
 * the POSIX one.
 *
 * machine_poll() is played by poll() (tpm_state_poll() with the "device
 * lock" flag set) while a command runs and after each one, the exit by
 * tpm_state_save() at the end. With the worker, no state file write may
 * happen while the lock is held (CODING 3.2).
 *
 * tests/test_tpm.sh runs both, with the Linux build and, if there is one, the
 * Windows build (build/test_tpm.exe, MinGW libtpms) under Wine.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <openssl/sha.h>
#ifndef O_BINARY
#define O_BINARY 0
#endif

#include "core/vslop_core.h"   /* -Isrc; linked with src/dev/dev_tpm.c, dev_acpi.c, src/core/guest_mem.c */
#include "dev/tpm_ppi_aml.h"   /* what dev_acpi.c puts in the SSDT, to compare */
#include "dev/tpm_file.h"      /* -tpm-protect */
#ifndef _WIN32
#include "stub_tpm_crypt.h"
#endif
uint8_t g_uuid[16];            /* -uuid (dev_smbios.c in vslop): what an encrypted state is bound to */

/* ---- what dev_tpm.c and dev_acpi.c need from the rest of the machine and the platform */
void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "test_tpm: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    int h = open(path, (rw ? O_RDWR : O_RDONLY) | O_BINARY);
    if (h < 0) return 0;
    *f = h;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{ return lseek(f, (off_t)off, SEEK_SET) == (off_t)off && read(f, buf, n) == (int)n; }
void host_close(HostFile f) { close(f); }
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }
uint64_t host_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
int debug_on(const char *name, int *seen, int *on) { (void)seen; *on = getenv("VSLOP_DEBUG") && strstr(getenv("VSLOP_DEBUG"), name); return *on; }
static int saves;        /* host_save_file() calls (atomic: the worker writes too) */
static int save_fail;    /* 1: host_save_file() fails, as on a full drive (atomic) */
static int save_delay_ms; /* a slow host disk: each host_save_file() takes this long (atomic) */
static int saving;       /* a host_save_file() is under way (atomic) */
static pthread_t main_tid;   /* plays CPU 0, the device lock's holder */
static int in_lock;      /* main thread only: inside poll(), as under the device lock */
static int locked_saves; /* host_save_file() calls made under that "lock" */
#define SAVES() __atomic_load_n(&saves, __ATOMIC_SEQ_CST)
/* what dev_tpm.c's log_once() needs (src/core/log.c is not linked) */
int log_take(volatile atom_t *count, int n) { (void)count; (void)n; return 1; }
void vlog(int level, const char *fmt, ...) { va_list a; (void)level; va_start(a, fmt); vfprintf(stderr, fmt, a); va_end(a); fputc('\n', stderr); }
/* The command worker (dev_tpm.c): a real thread, as the platforms give it;
 * TPM_SYNC=1 refuses it, so commands run in the START write. */
static int busy_seen;                     /* START read 1 at least once */
static int no_thread;
static void *thread_main(void *a) { void **v = (void **)a; void (*fn)(void *) = (void (*)(void *))v[0]; void *arg = v[1]; free(v); fn(arg); return NULL; }
int host_thread(void (*fn)(void *), void *arg)
{
    if (no_thread) return 0;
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
void host_sleep_ms(uint32_t ms) { struct timespec t = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L }; nanosleep(&t, NULL); }
int host_path_exists(const char *path) { (void)path; return 0; }
#include "stub_host_disk.h"   /* host_io_error, host_free_space, host_punch, ... */
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    (void)cb; (void)ctx;
    char tmp[4096];
    if (pthread_equal(pthread_self(), main_tid) && in_lock) locked_saves++;
    int delay = __atomic_load_n(&save_delay_ms, __ATOMIC_SEQ_CST);
    if (delay) {
        __atomic_store_n(&saving, 1, __ATOMIC_SEQ_CST);
        host_sleep_ms((uint32_t)delay);
        __atomic_store_n(&saving, 0, __ATOMIC_SEQ_CST);
    }
    if (__atomic_load_n(&save_fail, __ATOMIC_SEQ_CST)) { __atomic_fetch_add(&saves, 1, __ATOMIC_SEQ_CST); return 0; }
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int f = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_BINARY, 0600);
    if (f < 0) return 0;
    int ok = 1;
    for (int i = 0; ok && i < nv; i++) ok = write(f, v[i].p, v[i].n) == (int)v[i].n;
    close(f);
    __atomic_fetch_add(&saves, 1, __ATOMIC_SEQ_CST);
#ifdef _WIN32
    remove(path);       /* rename() does not replace a file there (vslop.c uses MoveFileEx) */
#endif
    return ok && rename(tmp, path) == 0;
}
static int privates;   /* host_file_private() calls: the state file is made owner-only (review D24) */
int host_file_private(const char *path)
{
    privates++;
#ifdef _WIN32
    (void)path;
    return 1;
#else
    return chmod(path, 0600) == 0;
#endif
}
typedef struct { uint64_t lo, hi; uint64_t (*rd)(void *, uint64_t, int); void (*wr)(void *, uint64_t, int, uint64_t); } TMmio;
static TMmio dev, ppi_dev;   /* the CRB registers, then the PPI area */
int bus_add_mmio(uint64_t lo, uint64_t hi, uint64_t (*rd)(void *, uint64_t, int),
                        void (*wr)(void *, uint64_t, int, uint64_t), void *ctx)
{
    (void)ctx;
    TMmio *d = dev.rd ? &ppi_dev : &dev;
    d->lo = lo; d->hi = hi; d->rd = rd; d->wr = wr;
    return 0;
}
int g_ncpu = 1, g_apic = 1;
int g_cpu_max;                                  /* dev/dev_cpuhp.h: the CPU count is fixed here */
int cpu_on(int cpu) { return cpu < g_ncpu; }
/* guest_mem.c takes the device lock for -mem-max's memory only: none here */
PLAT_TLS int plat_lock_depth;
void plat_lock(void) { }
void plat_unlock(void) { }
uint8_t ioapic_id(int ncpu) { return ncpu >= 1 && ncpu <= 14 ? (uint8_t)ncpu : 0; }  /* as dev_ioapic.c (not linked here) */
uint32_t ram_size = 512u << 20;
uint8_t *ram;   /* guest-ram-setup */
uint64_t ram_high;

static const void *find(const void *hay, size_t n, const void *needle, size_t k)
{
    for (size_t i = 0; i + k <= n; i++)
        if (!memcmp((const uint8_t *)hay + i, needle, k)) return (const uint8_t *)hay + i;
    return NULL;
}

/* ---- the guest driver's side */
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint64_t mrd(uint32_t off, int sz)
{
    uint64_t a = TPM_MMIO_BASE + off;
    if (a < dev.lo || a + (uint64_t)sz - 1 > dev.hi) die("read outside the device at %X", off);
    return dev.rd(NULL, a, sz);
}
static void mwr(uint32_t off, int sz, uint64_t v)
{
    uint64_t a = TPM_MMIO_BASE + off;
    if (a < dev.lo || a + (uint64_t)sz - 1 > dev.hi) die("write outside the device at %X", off);
    dev.wr(NULL, a, sz, v);
}
static uint32_t r32(uint32_t off) { return (uint32_t)mrd(off, 4); }
static void w32(uint32_t off, uint32_t v) { mwr(off, 4, v); }

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

static void locality_request(void)
{
    w32(CRB_LOC_CTRL, 1);
    CHECK(r32(CRB_LOC_STS) & 1, "locality 0 not granted");
    CHECK((r32(CRB_LOC_STATE) & 0x9E) == 0x82, "LOC_STATE %X after the request", r32(CRB_LOC_STATE));
}

/* One command, as Linux's tpm_crb sends it: returns the response code;
 * the response is in rsp (rsp_n bytes). */
/* machine_poll(), under the device lock */
static void poll(void) { in_lock = 1; tpm_state_poll(); in_lock = 0; }
/* Poll until the worker has made want writes (at most 2 s), then once
 * more to take the result. */
static void settle(int want)
{
    for (int i = 0; i < 2000 && SAVES() < want; i++) { poll(); host_sleep_ms(1); }
    host_sleep_ms(5);
    poll();
}
static uint8_t rsp[4096];
static uint32_t rsp_n;
static double cmd_ms;
static uint32_t tpm_cmd(const uint8_t *cmd, uint32_t n)
{
    if (n != be32(cmd + 2)) die("command size field %u, built %u", be32(cmd + 2), n);
    w32(CRB_CTRL_REQ, 1);                                     /* cmdReady */
    CHECK(r32(CRB_CTRL_REQ) == 0, "CTRL_REQ did not clear");
    CHECK(!(r32(CRB_CTRL_STS) & 3), "CTRL_STS %X after cmdReady", r32(CRB_CTRL_STS));
    uint64_t buf = (uint64_t)r32(CRB_CMD_HADDR) << 32 | r32(CRB_CMD_LADDR);
    uint32_t off = (uint32_t)(buf - TPM_MMIO_BASE), size = r32(CRB_CMD_SIZE);
    CHECK(off == CRB_DATA && size == CRB_DATA_SIZE, "buffer at %X, %u bytes", off, size);
    CHECK(n <= size, "command does not fit");
    /* mixed access sizes, as memcpy_toio may make */
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, cmd + i, 8); mwr(off + i, 8, v); }
    for (; i < n; i++) mwr(off + i, 1, cmd[i]);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    w32(CRB_CTRL_START, 1);
    for (int polls = 0; r32(CRB_CTRL_START) & 1; polls++) {   /* the worker runs it: poll, as a driver does */
        busy_seen = 1;
        poll();                                               /* CPU 0's machine_poll() meanwhile */
        if (polls > 600000) die("START never cleared");
        host_sleep_ms(polls < 100 ? 0 : 1);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    cmd_ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    CHECK(!(r32(CRB_CTRL_STS) & 1), "tpmSts (fatal error) set");
    uint64_t rbuf = (uint64_t)mrd(CRB_RSP_ADDR + 4, 4) << 32 | r32(CRB_RSP_ADDR);
    uint32_t roff = (uint32_t)(rbuf - TPM_MMIO_BASE);
    for (i = 0; i < 6; i++) rsp[i] = (uint8_t)mrd(roff + i, 1);
    rsp_n = be32(rsp + 2);
    if (rsp_n < 10 || rsp_n > r32(CRB_RSP_SIZE)) die("response size %u", rsp_n);
    for (i = 6; i + 4 <= rsp_n; i += 4) { uint32_t v = r32(roff + i); memcpy(rsp + i, &v, 4); }
    for (; i < rsp_n; i++) rsp[i] = (uint8_t)mrd(roff + i, 1);
    w32(CRB_CTRL_REQ, 2);                                     /* goIdle */
    CHECK(r32(CRB_CTRL_STS) & 2, "not idle after goIdle");
    poll();
    return be32(rsp + 6);
}

/* Command builder: big-endian fields, size patched in at the end. */
static uint8_t cb[1024];
static uint32_t cn;
static void p8(uint32_t v) { cb[cn++] = (uint8_t)v; }
static void p16(uint32_t v) { p8(v >> 8); p8(v); }
static void p32(uint32_t v) { p16(v >> 16); p16(v); }
static void pbytes(const void *p, uint32_t n) { memcpy(cb + cn, p, n); cn += n; }
static void begin(uint16_t tag, uint32_t cc) { cn = 0; p16(tag); p32(0); p32(cc); }
static void pw_session(void) { p32(9); p32(0x40000009); p16(0); p8(0); p16(0); }  /* empty password */
static uint32_t run(void) { cb[2] = (uint8_t)(cn >> 24); cb[3] = (uint8_t)(cn >> 16); cb[4] = (uint8_t)(cn >> 8); cb[5] = (uint8_t)cn; return tpm_cmd(cb, cn); }

#define NV_INDEX 0x01500016u
static const uint8_t nv_data[16] = "vslop TPM state";

static void startup(void)
{
    begin(0x8001, 0x144); p16(0);                             /* TPM2_Startup(SU_CLEAR) */
    uint32_t rc = run();
    CHECK(rc == 0, "Startup: rc %X", rc);
}
static void pcr16(uint8_t out[32])
{
    begin(0x8001, 0x17E);                                     /* TPM2_PCR_Read */
    p32(1); p16(0x000B); p8(3); p8(0); p8(0); p8(1);          /* SHA-256, PCR 16 */
    uint32_t rc = run();
    CHECK(rc == 0, "PCR_Read: rc %X", rc);
    /* updateCounter, selection (4+2+1+3), count, TPM2B digest */
    const uint8_t *p = rsp + 10 + 4 + 10;
    CHECK(be32(p) == 1 && be16(p + 4) == 32, "PCR_Read: %u digests, size %u", be32(p), be16(p + 4));
    memcpy(out, p + 6, 32);
}
static void nv_read(uint8_t out[16])
{
    begin(0x8002, 0x14E); p32(NV_INDEX); p32(NV_INDEX); pw_session(); p16(16); p16(0);   /* TPM2_NV_Read */
    uint32_t rc = run();
    CHECK(rc == 0, "NV_Read: rc %X", rc);
    CHECK(be16(rsp + 14) == 16, "NV_Read: %u bytes", be16(rsp + 14));
    memcpy(out, rsp + 16, 16);
}
static void nv_write(const uint8_t d[16])
{
    begin(0x8002, 0x137); p32(NV_INDEX); p32(NV_INDEX); pw_session(); p16(16); pbytes(d, 16); p16(0);   /* TPM2_NV_Write */
    uint32_t rc = run();
    CHECK(rc == 0, "NV_Write: rc %X", rc);
}

static void nv_define(void)
{
    begin(0x8002, 0x12A); p32(0x40000001); pw_session();      /* TPM2_NV_DefineSpace */
    p16(0);                                                   /* auth: empty */
    p16(14); p32(NV_INDEX); p16(0x000B); p32(0x02060006); p16(0); p16(16);   /* owner/auth read+write, no DA */
    uint32_t rc = run();
    CHECK(rc == 0, "NV_DefineSpace: rc %X", rc);
}

/* SEC-013: the state file is rewritten whole when libtpms stores the
 * state, which every NV write does. A guest looping NV writes gets at most
 * one file write a second; the last change is written at exit. */
static void nv_write_storm(void)
{
    uint8_t d[16];
    int s0 = SAVES();
    uint64_t t0 = host_ns();
    for (int k = 0; k < 1000; k++) {
        memset(d, 0, sizeof d);
        snprintf((char *)d, sizeof d, "loop %d", k);
        nv_write(d);
    }
    double secs = (double)(host_ns() - t0) / 1e9;
    settle(0);
    int n = SAVES() - s0;
    CHECK(n <= (int)secs + 2, "1000 NV writes in %.1f s wrote the state file %d times (at most one a second)", secs, n);
    printf("SEC-013: 1000 NV writes in %.2f s, the state file written %d times\n", secs, n);

    /* the timing, step by step */
    host_sleep_ms(1100);
    poll();                               /* the storm's last change is due: written */
    settle(s0 + n + 1);
    CHECK(SAVES() == s0 + n + 1, "the storm's last change was not written a second later");
    host_sleep_ms(1100);
    int s1 = SAVES();
    static const uint8_t first_data[16] = "vslop TPM first";
    nv_write(first_data);                 /* due (over 1 s since): written from the poll after it */
    settle(s1 + 1);
    CHECK(SAVES() == s1 + 1, "an NV write over a second after the last file write: %d writes, want 1", SAVES() - s1);
    nv_write(nv_data);                    /* within the second: pending */
    settle(0);
    CHECK(SAVES() == s1 + 1, "an NV write within a second of the last file write was written at once");
    tpm_state_save();                     /* exit: the pending change */
    CHECK(SAVES() == s1 + 2, "exit did not write the pending state (%d writes)", SAVES() - s1);
    tpm_state_save();
    CHECK(SAVES() == s1 + 2, "exit wrote the state file with nothing pending");

    /* a failed write (full host drive): kept, tried again in 5 s, and at exit */
    host_sleep_ms(1100);
    __atomic_store_n(&save_fail, 1, __ATOMIC_SEQ_CST);
    nv_write(first_data);                 /* (libtpms stores only a change) */
    settle(s1 + 3);
    CHECK(SAVES() == s1 + 3, "the failed write was not tried");
    nv_write(nv_data);
    settle(0);
    CHECK(SAVES() == s1 + 3, "a failed write was tried again at once, not in 5 s");
    __atomic_store_n(&save_fail, 0, __ATOMIC_SEQ_CST);
    tpm_state_save();
    CHECK(SAVES() == s1 + 4, "exit did not write the state after a failed write");
    printf("SEC-013: written once a second after the last write, pending changes at exit, a failed write again at exit\n");
}

/* A slow state file write (a busy host disk, a virus scanner: a second or
 * more on Windows) must not hold up the guest's commands: Linux's tpm_crb
 * gives most commands 750 ms to 2 s, a TSS opening the TPM gives its first
 * one 1 s. With the worker doing both, a command queued behind the write
 * (the owner's GNOME login with a TPM, 2026-12-27). */
static void slow_write(void)
{
    static const uint8_t d[16] = "vslop TPM slow";
    host_sleep_ms(1100);
    __atomic_store_n(&save_delay_ms, 1500, __ATOMIC_SEQ_CST);
    int s0 = SAVES();
    nv_write(d);                          /* over a second since the last write: due at once */
    for (int i = 0; i < 2000 && !__atomic_load_n(&saving, __ATOMIC_SEQ_CST); i++) { poll(); host_sleep_ms(1); }
    CHECK(__atomic_load_n(&saving, __ATOMIC_SEQ_CST), "the state file write did not start");
    double worst = 0;
    for (int k = 0; k < 5; k++) {
        begin(0x8001, 0x17B); p16(16);    /* TPM2_GetRandom, while the write goes on */
        uint32_t rc = run();
        CHECK(rc == 0, "GetRandom during a write: rc %X", rc);
        if (cmd_ms > worst) worst = cmd_ms;
    }
    CHECK(__atomic_load_n(&saving, __ATOMIC_SEQ_CST), "the write ended before the commands did (test too slow?)");
    CHECK(worst < 300, "a command waited %.0f ms for the state file write (a 1.5 s write)", worst);
    settle(s0 + 1);
    __atomic_store_n(&save_delay_ms, 0, __ATOMIC_SEQ_CST);
    CHECK(SAVES() == s0 + 1 && !__atomic_load_n(&saving, __ATOMIC_SEQ_CST), "the slow write did not finish");
    char st[512];
    tpm_stat(st, sizeof st);
    CHECK(strstr(st, "tpm: ") && strstr(st, " commands (worker") && strstr(st, "slowest"),
          "stat: %s", st);
    printf("a 1.5 s state file write: commands meanwhile took at most %.1f ms\n%s\n", worst, st);
    nv_write(nv_data);                    /* back to what the rest expects */
}

static uint32_t prop(uint32_t pt)
{
    begin(0x8001, 0x17A); p32(6); p32(pt); p32(1);            /* GetCapability(TPM_PROPERTIES) */
    uint32_t rc = run();
    CHECK(rc == 0, "GetCapability: rc %X", rc);
    /* moreData, capability, count, { property, value } */
    CHECK(be32(rsp + 11) == 6 && be32(rsp + 15) == 1 && be32(rsp + 19) == pt, "GetCapability: wrong answer");
    return be32(rsp + 23);
}
static void create_primary(int rsa)
{
    begin(0x8002, 0x131); p32(0x40000001); pw_session();      /* TPM2_CreatePrimary, owner hierarchy */
    p16(4); p16(0); p16(0);                                   /* inSensitive: no auth, no data */
    p16(26);                                                  /* inPublic */
    p16(rsa ? 0x0001 : 0x0023); p16(0x000B); p32(0x00030072); /* restricted decryption key (storage) */
    p16(0);                                                   /* no policy */
    p16(0x0006); p16(128); p16(0x0043);                       /* AES-128-CFB */
    p16(0x0010);                                              /* scheme: none */
    if (rsa) { p16(2048); p32(0); p16(0); }                   /* 2048 bits, default exponent, unique empty */
    else { p16(0x0003); p16(0x0010); p16(0); p16(0); }        /* NIST P-256, no KDF, unique empty */
    p16(0); p32(0);                                           /* outsideInfo, creationPCR */
    uint32_t rc = run();
    CHECK(rc == 0, "CreatePrimary %s: rc %X", rsa ? "RSA" : "ECC", rc);
    if (rc) return;
    uint32_t h = be32(rsp + 10);
    const uint8_t *pub = rsp + 18;                            /* TPM2B_PUBLIC after the parameter size */
    uint32_t keylen = rsa ? be16(pub + 2 + 26 - 2) : be16(pub + 2 + 26 - 4);
    /* the unique field now holds the key: 256-byte modulus, or x (32) then y */
    CHECK(keylen == (rsa ? 256u : 32u), "CreatePrimary %s: key %u bytes", rsa ? "RSA" : "ECC", keylen);
    printf("CreatePrimary %s: handle %08X, %u-byte public key, %.0f ms\n", rsa ? "RSA 2048" : "ECC P-256", h, keylen, cmd_ms);
    begin(0x8001, 0x165); p32(h);                             /* FlushContext */
    rc = run();
    CHECK(rc == 0, "FlushContext: rc %X", rc);
}

static void acpi_check(void)
{
    acpi_build();
    int tpm2 = 0, dev = 0;
    for (uint32_t a = 0; a + 36 <= acpi_next; a += 16) {
        if (!memcmp(acpi_buf + a, "TPM2", 4)) {
            const uint8_t *t = acpi_buf + a;
            uint32_t len, sm; uint64_t ctl;
            memcpy(&len, t + 4, 4); memcpy(&ctl, t + 40, 8); memcpy(&sm, t + 48, 4);
            CHECK(len == 76 && t[8] == 4 && ctl == 0xFED40040u && sm == 7, "TPM2 table: len %u rev %u control %llX start %u",
                  len, t[8], (unsigned long long)ctl, sm);
            tpm2 = 1;
        }
        if (!memcmp(acpi_buf + a, "DSDT", 4)) {
            uint32_t len; memcpy(&len, acpi_buf + a + 4, 4);
            static const uint8_t mem[] = { 0x86, 0x09, 0x00, 0x01, 0x00, 0x00, 0xD4, 0xFE, 0x00, 0x50, 0x00, 0x00 };
            int hid = find(acpi_buf + a, len, "_HID\x0DMSFT0101", 13) != NULL;
            int crs = find(acpi_buf + a, len, mem, sizeof mem) != NULL;
            int dn = find(acpi_buf + a, len, "TPM_\x08_HID", 9) != NULL;
            CHECK(hid && crs && dn, "DSDT: TPM_ device %d, _HID MSFT0101 %d, Memory32Fixed FED40000/5000 %d", dn, hid, crs);
            dev = hid && crs && dn;
        }
    }
    CHECK(tpm2, "no TPM2 table");
    /* SPCR: COM1 as the serial console (Windows EMS on UEFI) */
    int spcr = 0;
    for (uint32_t a = 0; a + 80 <= acpi_next; a += 16)
        if (!memcmp(acpi_buf + a, "SPCR", 4)) {
            const uint8_t *t = acpi_buf + a;
            uint32_t len, gsi; uint64_t base;
            memcpy(&len, t + 4, 4); memcpy(&base, t + 44, 8); memcpy(&gsi, t + 54, 4);
            CHECK(len == 80 && t[8] == 2 && t[36] == 0 && t[40] == 1 && t[41] == 8 && base == 0x3F8 && t[53] == 4 &&
                  gsi == 4 && t[58] == 7 && t[60] == 1 && t[64] == 0xFF && t[66] == 0xFF,
                  "SPCR: len %u rev %u type %u space %u base %llX irq %u gsi %u baud %u", len, t[8], t[36], t[40],
                  (unsigned long long)base, t[53], gsi, t[58]);
            spcr = 1;
        }
    CHECK(spcr, "no SPCR table");
    /* the RSDT lists it */
    int listed = 0;
    for (int i = 0; i < acpi_nptrs; i++)
        if (!acpi_ptrs[i].in_rsdp && acpi_ptrs[i].size == 4) {
            uint32_t to; memcpy(&to, acpi_buf + acpi_ptrs[i].off, 4);
            if (!memcmp(acpi_buf + to, "TPM2", 4)) listed = 1;
        }
    CHECK(listed, "TPM2 table not in the RSDT");
    if (tpm2 && dev && listed) printf("ACPI: TPM2 table (CRB, control area FED40040h) in RSDT/XSDT; DSDT \\_SB.TPM_ MSFT0101\n");

    /* the physical presence SSDT: listed, and its AML is src/dev/tpm_ppi.asl's */
    int ssdt = 0;
    for (int i = 0; i < acpi_nptrs; i++)
        if (!acpi_ptrs[i].in_rsdp && acpi_ptrs[i].size == 4) {
            uint32_t to, len; memcpy(&to, acpi_buf + acpi_ptrs[i].off, 4);
            if (memcmp(acpi_buf + to, "SSDT", 4)) continue;
            memcpy(&len, acpi_buf + to + 4, 4);
            CHECK(len == 36 + sizeof TPM_PPI_AML && !memcmp(acpi_buf + to + 36, TPM_PPI_AML, sizeof TPM_PPI_AML) &&
                  !memcmp(acpi_buf + to + 16, "TPMPPI  ", 8), "SSDT: length %u, not the PPI AML", len);
            ssdt = 1;
        }
    CHECK(ssdt, "no TPM PPI SSDT in the RSDT");
    if (ssdt) printf("ACPI: SSDT with the PPI/MOR _DSM (%u bytes of AML)\n", (unsigned)sizeof TPM_PPI_AML);
}

/* The PPI area and the firmware's etc/tpm/config */
static uint8_t cfgfile[16];
static uint32_t cfgfile_n;
static char cfgname[64];
static void cfg_add(const char *name, const void *p, uint32_t n)
{
    snprintf(cfgname, sizeof cfgname, "%s", name);
    cfgfile_n = n < sizeof cfgfile ? n : (uint32_t)sizeof cfgfile;
    memcpy(cfgfile, p, cfgfile_n);
}
static void ppi_check(void)
{
    CHECK(ppi_dev.lo == 0xFED45000u && ppi_dev.hi == 0xFED453FFu, "PPI area at %llX-%llX",
          (unsigned long long)ppi_dev.lo, (unsigned long long)ppi_dev.hi);
    if (!ppi_dev.rd) return;
    ppi_dev.wr(NULL, 0xFED45005u, 1, 3);                              /* FUNC[5], as the firmware sets it */
    ppi_dev.wr(NULL, 0xFED45109u, 4, 0x05);                           /* PPRQ: Clear, as _DSM sets it */
    ppi_dev.wr(NULL, 0xFED453F8u, 8, 0x1122334455667788ull);          /* the last 8 bytes */
    tpm_reset();                                                      /* a guest reset keeps the area */
    CHECK(ppi_dev.rd(NULL, 0xFED45005u, 1) == 3 && ppi_dev.rd(NULL, 0xFED45109u, 4) == 5 &&
          ppi_dev.rd(NULL, 0xFED453F8u, 8) == 0x1122334455667788ull && ppi_dev.rd(NULL, 0xFED45108u, 2) == 0x0500,
          "PPI area does not keep its contents across a reset");
    tpm_fwcfg_files(cfg_add);
    uint32_t a; memcpy(&a, cfgfile, 4);
    CHECK(!strcmp(cfgname, "etc/tpm/config") && cfgfile_n == 6 && a == 0xFED45000u && cfgfile[4] == 2 && cfgfile[5] == 1,
          "etc/tpm/config: %s, %u bytes", cfgname, cfgfile_n);
    printf("PPI: area at FED45000h kept across a reset; etc/tpm/config = FED45000h, TPM 2, PPI 1.30\n");
}

/* ---- machine snapshots (snap mode): the TPM's section, TPM1 (since
 * 2026-12-27) with the permanent state, and an older vslop's TPM0 with a
 * hash of it. dev_tpm.c's snap_save_tpm() / snap_load_tpm1() /
 * snap_load_tpm() are called as src/core/vslop_snap.c does: a check pass
 * (apply 0), then the apply pass; a section whose reader leaves bytes
 * over or runs short (SnapRd.bad) is refused there too. */
static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *p = NULL;
    *n = 0;
    if (!f) return NULL;
    if (!fseek(f, 0, SEEK_END)) {
        long sz = ftell(f);
        if (sz > 0 && sz <= (long)TPMF_STATE_MAX && !fseek(f, 0, SEEK_SET) && (p = malloc((size_t)sz)) &&
            fread(p, 1, (size_t)sz, f) == (size_t)sz) *n = (size_t)sz;
        else { free(p); p = NULL; }
    }
    fclose(f);
    return p;
}
/* The -tpm FILE's plain state (opened if it is encrypted) */
static uint8_t *file_plain(size_t *n)
{
    size_t fn;
    uint8_t *f = slurp(g_tpm_path, &fn), *st = NULL;
    *n = 0;
    if (!f) return NULL;
    if (!tpmf_is_protected(f, fn)) { *n = fn; return f; }
    char why[300];
    if (!tpmf_unseal(tpm_crypt, g_uuid, f, fn, &st, n, why, sizeof why)) { printf("cannot open the state file: %s\n", why); st = NULL; *n = 0; }
    free(f);
    return st;
}
static int same_bytes(const uint8_t *a, size_t an, const uint8_t *b, size_t bn) { return a && b && an == bn && !memcmp(a, b, an); }
static uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void put_le32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint64_t fnv64(const uint8_t *p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001B3ull; }
    return h;
}
/* snap_save_tpm()'s section: its tag; the body, malloc'd */
static uint8_t *save_section(uint32_t *tag, size_t *n)
{
    SnapBuf b = { 0 };
    uint64_t len = 0;
    snap_save_tpm(&b);
    *n = 0;
    if (b.n < 12) { free(b.p); return NULL; }
    memcpy(tag, b.p, 4); memcpy(&len, b.p + 4, 8);
    if (len != b.n - 12) { free(b.p); return NULL; }
    memmove(b.p, b.p + 12, (size_t)len);
    *n = (size_t)len;
    return b.p;
}
static int load_sect(const uint8_t *p, size_t n, int apply, int tpm0)
{
    SnapRd r = { p, n, 0, 0 };
    snap_err[0] = 0;
    int ok = tpm0 ? snap_load_tpm(&r, apply) : snap_load_tpm1(&r, apply);
    return ok && !r.bad;
}
/* Both passes refuse it (snap_err holds want, if given) */
static void refused(const uint8_t *p, size_t n, const char *what, const char *want)
{
    int c = load_sect(p, n, 0, 0);
    CHECK(!c, "TPM1 %s: the check pass took it", what);
    CHECK(!want || strstr(snap_err, want), "TPM1 %s: refused with \"%s\", not \"%s\"", what, snap_err, want);
    CHECK(!load_sect(p, n, 1, 0), "TPM1 %s: the apply pass took it", what);
}
static void snap_test(void)
{
    static const uint8_t va[16] = "snapshot val A", vb[16] = "after it, val B";
    int sealed = g_tpm_protect == TPM_PROTECT_USER;
    uint8_t got[16];
    nv_define();
    nv_write(va);
    tpm_state_save();
    size_t an, bn, n;
    uint8_t *pa = file_plain(&an);   /* the permanent state at the snapshot */
    uint32_t tag = 0;
    uint8_t *s = save_section(&tag, &n);
    CHECK(s && tag == SNAP_T_TPM1 && n > 6 && s[0] == 1 && s[1] == (sealed ? 1 : 0),
          "the snapshot's TPM section: tag %08X, %zu bytes, layout %u, form %u", tag, n, s ? s[0] : 0, s ? s[1] : 0);
    if (!s || n < 6 + 4 + 0x1000 + 4 + 0x400 + 4) die("no TPM1 section");
    uint32_t pn = le32(s + 2);
    if ((uint64_t)pn + 6 + 4 + 0x1000 + 4 + 0x400 + 4 > n) die("TPM1: permanent state of %u bytes in a %zu-byte section", pn, n);
    size_t crb_at = 6 + (size_t)pn + 4, vn_at = crb_at + 0x1000 + 4 + 0x400;
    if (sealed) {
        CHECK(tpmf_is_protected(s + 6, pn), "-tpm-protect user: the snapshot's permanent state is not in the encrypted form");
        CHECK(!find(s + 6, pn, va, sizeof va), "-tpm-protect user: the NV index's value is readable in the snapshot's permanent state");
    } else {
        CHECK(same_bytes(s + 6, pn, pa, an), "the snapshot's permanent state is not the state file's");
        CHECK(find(s + 6, pn, va, sizeof va) != NULL, "the NV index's value is not in the snapshot's permanent state");
    }
    printf("snapshot: TPM1 section, %zu bytes, the permanent state %s (%u bytes)\n", n, sealed ? "encrypted" : "plain", pn);

    nv_write(vb);                    /* the guest changes NV after the snapshot */
    tpm_state_save();
    size_t fbn;
    uint8_t *fb = slurp(g_tpm_path, &fbn);   /* the file as it is now: refusals leave it so */
    uint8_t *pb = file_plain(&bn);
    CHECK(!same_bytes(pa, an, pb, bn), "an NV write did not change the permanent state");

    /* damaged, hostile, cut short: refused in both passes, nothing changed */
    uint8_t *t = malloc(n + 1);
    if (!t) die("out of memory");
    for (size_t k = 0; k < n; k++) refused(s, k, "cut short", NULL);
    memcpy(t, s, n); t[n] = 0;
    refused(t, n + 1, "with a byte over", NULL);
    memcpy(t, s, n); put_le32(t + 2, TPMF_STATE_MAX + 1);
    refused(t, n, "permanent state over the limit", "too large");
    memcpy(t, s, n); put_le32(t + 2, 0xFFFFFFF0u);
    refused(t, n, "permanent state length near 4 GiB", NULL);
    memcpy(t, s, n); put_le32(t + vn_at, TPMF_STATE_MAX + 1);
    refused(t, n, "volatile state over the limit", "too large");
    memcpy(t, s, n); put_le32(t + vn_at, 0xFFFFFFF0u);
    refused(t, n, "volatile state length near 4 GiB", NULL);
    memcpy(t, s, n); t[0] = 2;
    refused(t, n, "in a newer layout", "newer vslop");
    memcpy(t, s, n); t[1] = 2;
    refused(t, n, "in an unknown form", NULL);
    memcpy(t, s, n); put_le32(t + crb_at - 4, 0x0FFF);
    refused(t, n, "with a short interface page", NULL);
    memcpy(t, s, n); t[1] ^= 1;
    refused(t, n, sealed ? "encrypted, marked plain" : "plain, marked encrypted", NULL);
    {   /* an empty permanent state */
        uint8_t *e = malloc(n - pn);
        if (!e) die("out of memory");
        memcpy(e, s, 2); put_le32(e + 2, 0); memcpy(e + 6, s + 6 + pn, n - 6 - pn);
        refused(e, n - pn, "with an empty permanent state", sealed ? NULL : "empty");
        free(e);
    }
    if (sealed) {
        memcpy(t, s, n); t[6 + pn / 2] ^= 0x40;
        refused(t, n, "encrypted, a byte changed", "does not open");
        g_uuid[15] ^= 1;
        refused(s, n, "encrypted for another VM (UUID)", "does not open");
        g_uuid[15] ^= 1;
#ifndef _WIN32
        stub_crypt_user = 2;
        refused(s, n, "encrypted for another Windows user", "does not open");
        stub_crypt_user = 1;
#endif
    }
    g_tpm = 0;
    refused(s, n, "on a machine without a TPM", "no TPM");
    g_tpm = 1;
    size_t fn2;
    uint8_t *f2 = slurp(g_tpm_path, &fn2);
    CHECK(same_bytes(f2, fn2, fb, fbn), "a refused TPM1 section changed the state file");
    free(f2);
    nv_read(got);
    CHECK(!memcmp(got, vb, 16), "a refused TPM1 section changed the TPM: NV reads \"%s\"", (const char *)got);
    printf("snapshot: TPM1 cut short (every length), over-long, oversize, a newer layout, %s refused; state file and TPM unchanged\n",
           sealed ? "damaged, another VM's, another user's" : "a wrong form");

    if (!sealed) {   /* a permanent state libtpms refuses: the TPM keeps the file's */
        uint8_t *g = malloc(n - pn + 64);
        if (!g) die("out of memory");
        memcpy(g, s, 2); put_le32(g + 2, 64); memset(g + 6, 0x5A, 64); memcpy(g + 6 + 64, s + 6 + pn, n - 6 - pn);
        int saves0 = SAVES();
        CHECK(load_sect(g, n - pn + 64, 0, 0) && load_sect(g, n - pn + 64, 1, 0), "a garbage permanent state: the load failed (%s)", snap_err);
        f2 = slurp(g_tpm_path, &fn2);
        CHECK(same_bytes(f2, fn2, fb, fbn) && SAVES() == saves0, "a permanent state libtpms refused reached the state file");
        free(f2);
        locality_request();
        startup();                   /* as after a reset */
        nv_read(got);
        CHECK(!memcmp(got, vb, 16), "a permanent state libtpms refused: NV reads \"%s\", not the file's", (const char *)got);
        tpm_state_save();            /* (e47ee30 started a new, empty TPM here, and this wrote it over the file) */
        size_t kn;
        uint8_t *k = file_plain(&kn);
        CHECK(k && find(k, kn, vb, sizeof vb), "a permanent state libtpms refused: the state file lost the TPM's NV index");
        free(k);
        free(g);
        printf("snapshot: a permanent state libtpms refuses: the TPM keeps the state file's, unchanged\n");
    }

    /* the round trip: NV back to the snapshot's value, the file with it */
    int saves0 = SAVES();
    CHECK(load_sect(s, n, 0, 0), "TPM1: the check pass refused it: %s", snap_err);
    CHECK(SAVES() == saves0, "the check pass wrote the state file");
    CHECK(load_sect(s, n, 1, 0), "TPM1: the apply pass refused it: %s", snap_err);
    CHECK(SAVES() == saves0 + 1, "the state file was not written before the load returned (%d writes)", SAVES() - saves0);
    size_t ln;
    uint8_t *pl = file_plain(&ln);
    CHECK(same_bytes(pl, ln, pa, an), "after the load the state file does not hold the snapshot's permanent state");
    free(pl);
    f2 = slurp(g_tpm_path, &fn2);
    CHECK(f2 && tpmf_is_protected(f2, fn2) == sealed, "after the load the state file is %s", sealed ? "plain" : "encrypted");
    free(f2);
    nv_read(got);                    /* no Startup: the volatile state came back too */
    CHECK(!memcmp(got, va, 16), "after the load NV reads \"%s\", not the snapshot's value", (const char *)got);
    printf("snapshot: loaded: NV back to \"%s\", the state file (%s) with it, written before the load returned\n",
           (const char *)got, sealed ? "encrypted" : "plain");
    if (sealed) {   /* -tpm-protect off since the save: it still opens here, the file becomes plain */
        nv_write(vb);
        tpm_state_save();
        g_tpm_protect = TPM_PROTECT_NONE;
        CHECK(load_sect(s, n, 0, 0) && load_sect(s, n, 1, 0), "an encrypted TPM1 with -tpm-protect off since: %s", snap_err);
        f2 = slurp(g_tpm_path, &fn2);
        CHECK(same_bytes(f2, fn2, pa, an), "an encrypted TPM1 loaded with -tpm-protect off: the file is not the plain state");
        free(f2);
        nv_read(got);
        CHECK(!memcmp(got, va, 16), "an encrypted TPM1 loaded with -tpm-protect off: NV reads \"%s\"", (const char *)got);
        g_tpm_protect = TPM_PROTECT_USER;
        tpm_state_save();
    }

    /* an older vslop's TPM0: a hash of the permanent state, loaded while
     * the file still holds that state */
    size_t cn;
    uint8_t *cur = file_plain(&cn);
    if (!cur) die("no state file");
    SnapBuf o = { 0 };
    snap_pu8(&o, 1);
    snap_pu64(&o, fnv64(cur, cn)); snap_pu32(&o, (uint32_t)cn);
    snap_put(&o, s + crb_at - 4, vn_at - (crb_at - 4));   /* interface page, PPI area, as saved */
    snap_pu32(&o, 0);                                      /* no volatile state */
    CHECK(load_sect(o.p, o.n, 0, 1) && load_sect(o.p, o.n, 1, 1), "an older vslop's TPM0 (the file unchanged) refused: %s", snap_err);
    locality_request();
    startup();
    nv_read(got);
    CHECK(!memcmp(got, va, 16), "after an older vslop's TPM0 NV reads \"%s\"", (const char *)got);
    nv_write(vb);
    tpm_state_save();
    CHECK(!load_sect(o.p, o.n, 0, 1) && strstr(snap_err, "older vslop"), "an older vslop's TPM0 after an NV change: \"%s\"", snap_err);
    o.p[0] = 0;
    CHECK(!load_sect(o.p, o.n, 0, 1) && strstr(snap_err, "without"), "a TPM0 without a TPM on a machine with one: \"%s\"", snap_err);
    printf("snapshot: an older vslop's TPM0 loads while the state file holds what it hashed, refused after an NV change\n");
    free(o.p); free(cur); free(t); free(s); free(pa); free(pb); free(fb);
}

int main(int argc, char **argv)
{
    if (argc != 3 || (strcmp(argv[1], "first") && strcmp(argv[1], "again") && strcmp(argv[1], "snap")))
        die("usage: test_tpm first|again|snap STATEFILE");
    int first = !strcmp(argv[1], "first"), snap = !strcmp(argv[1], "snap");
    g_tpm_path = argv[2];
    static const uint8_t ua[16] = { 0x6f, 0x1c, 0x2a, 0x90, 0x4b, 0xe3, 0x4a, 0x5e, 0x9d, 0x0c, 0x1b, 0x2c, 0x3d, 0x4e, 0x5f, 0x60 };
    memcpy(g_uuid, ua, 16);
    if (getenv("TPM_UUID") && !strcmp(getenv("TPM_UUID"), "b")) g_uuid[15] = 0x61;
    g_tpm_protect = getenv("TPM_PROTECT") && !strcmp(getenv("TPM_PROTECT"), "user") ? TPM_PROTECT_USER : TPM_PROTECT_NONE;
#ifdef _WIN32
    tpm_crypt = &host_tpm_dpapi;
#else
    tpm_crypt = &stub_tpm_crypt;
#endif
    main_tid = pthread_self();
    no_thread = getenv("TPM_SYNC") && !strcmp(getenv("TPM_SYNC"), "1");
    tpm_register();
    CHECK(g_tpm && dev.lo == 0xFED40000u && dev.hi == 0xFED44FFFu, "device not at FED40000h-FED44FFFh");
    tpm_reset();                                              /* power on, as machine_reset() does */

    uint32_t id = r32(CRB_INTF_ID);
    CHECK((id & 0xF) == 1 && (id >> 4 & 0xF) == 1 && (id >> 14 & 1) && (id >> 17 & 3) == 1, "INTF_ID %08X is not CRB", id);
    CHECK((r32(CRB_LOC_STATE) & 0xFF) == 0x81, "LOC_STATE %X at power-on", r32(CRB_LOC_STATE));
    CHECK(mrd(0x1000, 4) == 0x81 && mrd(0x1030, 4) == 0, "locality 1's page");
    CHECK(r32(CRB_CTRL_STS) == 2, "not idle at power-on");
    locality_request();
    w32(CRB_LOC_CTRL, 2);
    CHECK(!(r32(CRB_LOC_STATE) & 2) && !(r32(CRB_LOC_STS) & 1), "relinquish");
    locality_request();

    startup();
    if (snap) {
        snap_test();
        tpm_state_save();
        if (fails) { printf("FAIL: %d checks failed\n", fails); return 1; }
        return 0;
    }
    uint8_t pcr[32], zero[32] = { 0 };
    if (first) {
        begin(0x8001, 0x143); p8(1);                          /* TPM2_SelfTest(full) */
        uint32_t rc = run();
        CHECK(rc == 0, "SelfTest: rc %X", rc);

        uint32_t man = prop(0x105), maxcmd = prop(0x11E), fam = prop(0x100);
        char m[5] = { (char)(man >> 24), (char)(man >> 16), (char)(man >> 8), (char)man, 0 };
        printf("GetCapability: family \"%c%c%c\", manufacturer \"%s\", max command %u bytes\n",
               (char)(fam >> 24), (char)(fam >> 16), (char)(fam >> 8), m, maxcmd);
        CHECK(fam == 0x322E3000u, "family %08X is not \"2.0\"", fam);
        CHECK(maxcmd <= CRB_DATA_SIZE && maxcmd >= 1024, "max command size %u vs buffer %u", maxcmd, CRB_DATA_SIZE);

        uint8_t r1[16], r2[16];
        for (int k = 0; k < 2; k++) {
            begin(0x8001, 0x17B); p16(16);                    /* TPM2_GetRandom(16) */
            rc = run();
            CHECK(rc == 0 && be16(rsp + 10) == 16, "GetRandom: rc %X", rc);
            memcpy(k ? r2 : r1, rsp + 12, 16);
        }
        CHECK(memcmp(r1, r2, 16), "GetRandom gave the same bytes twice");
        printf("GetRandom: %02x%02x%02x%02x... (16 bytes, twice, different)\n", r1[0], r1[1], r1[2], r1[3]);

        uint8_t d[32], cat[64], want[32];
        for (int k = 0; k < 32; k++) d[k] = (uint8_t)k;
        pcr16(pcr);
        CHECK(!memcmp(pcr, zero, 32), "PCR 16 not zero after Startup");
        begin(0x8002, 0x182); p32(16); pw_session(); p32(1); p16(0x000B); pbytes(d, 32);   /* TPM2_PCR_Extend */
        rc = run();
        CHECK(rc == 0, "PCR_Extend: rc %X", rc);
        pcr16(pcr);
        memcpy(cat, zero, 32); memcpy(cat + 32, d, 32);
        SHA256(cat, 64, want);
        CHECK(!memcmp(pcr, want, 32), "PCR 16 after the extend is not SHA-256(0...0 || digest)");
        printf("PCR_Extend + PCR_Read: PCR 16 = %02x%02x%02x%02x... = SHA-256(old || digest)\n", pcr[0], pcr[1], pcr[2], pcr[3]);

        create_primary(0);
        create_primary(1);

        nv_define();
        nv_write_storm();                                     /* ends with nv_data written */
        if (!no_thread) slow_write();

        /* guest reset: a power cycle; NV stays, PCRs start over */
        tpm_reset();
        locality_request();
        startup();
    }
    uint8_t got[16];
    nv_read(got);
    CHECK(!memcmp(got, nv_data, 16), "NV index content differs");
    pcr16(pcr);
    CHECK(!memcmp(pcr, zero, 32), "PCR 16 survived a power cycle");
    printf("%s: NV index %08X reads \"%s\", PCR 16 back to zero\n",
           first ? "after a reset" : "new process from the state file", NV_INDEX, (const char *)got);

    if (first) { acpi_check(); ppi_check(); }
    tpm_state_save();                                         /* vslop's exit: machine_save_state() */
    printf("state saved %d times this run\n", SAVES());
    if (!no_thread) CHECK(!locked_saves, "%d state file writes under the device lock (the worker must make them)", locked_saves);
    if (privates != 1) { fprintf(stderr, "test_tpm: the state file was made private %d times (want 1)\n", privates); return 1; }
    if (first && !no_thread) {
        CHECK(busy_seen, "START never read 1: the commands did not run on the worker");
        printf("worker: commands ran off the CPU's thread (START read 1 while one ran)\n");
    }
    if (no_thread) CHECK(!busy_seen, "START read 1 without a worker");
    if (fails) { printf("FAIL: %d checks failed\n", fails); return 1; }
    return 0;
}
