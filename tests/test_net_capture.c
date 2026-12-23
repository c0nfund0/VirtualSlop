// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_net_capture.c - packet capture (src/net/net_pcap.c, -net
 * user,capture=FILE), without a hypervisor. Real files in a scratch
 * folder, the real writer thread and src/host/host_posix.c's
 * host_capture_create(); the device lock is a recursive mutex as on the
 * platforms.
 *
 * Checked:
 *  - the options: capture=, capture-max= (bounds; without capture=
 *    refused), restrict=hostonly|isolated (hostonly with nohost refused)
 *  - a capture: the pcap header and every record (lengths, time stamps),
 *    frames longer than the snap length cut, stat's counts; the file
 *    0600; tests/pcap_check.py reads it too (from the .sh)
 *  - the file's safety: a link, a FIFO, a folder and a file with two
 *    links refused; an own plain file reused and emptied; the control
 *    port's NAME a bare name that never overwrites
 *  - capture-max: the file never passes it, one log line, capture over
 *  - a full queue: frames dropped and counted, never a wait (the writer
 *    held off by holding the device lock)
 *  - a write error ends the capture; at exit the queue is still written
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "core/vslop_core.h"   /* -Isrc; linked with the machine and src/host/host_posix.c */
#include "core/capture.h"
#include "net/net_pcap.h"
#include <pthread.h>
static pthread_mutex_t tc_mtx;   /* the device lock: recursive, as the platforms' */
void plat_lock(void) { pthread_mutex_lock(&tc_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&tc_mtx); }
const int snap_plat_here = SNAP_PLAT_NONE;

void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "test_net_capture: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
void kick(void) { }
uint64_t host_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
void host_time(HostTime *t) { HostTime h = { 2026, 12, 17, 4, 12, 34, 56 }; *t = h; }
void host_sleep_ms(uint32_t ms) { usleep(ms * 1000u); }
int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; (void)ro; return 0; }
uint64_t host_size(HostFile f) { (void)f; return 0; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
static int tc_fail_writes;   /* > 0: host_pwrite fails */
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    if (tc_fail_writes) return 0;
    return pwrite(f, buf, n, (off_t)off) == (ssize_t)n;
}
void host_close(HostFile f) { close(f); }
int host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx) { (void)dir; (void)fn; (void)ctx; return -1; }
int host_path_exists(const char *path) { struct stat st; return lstat(path, &st) == 0; }
#include "stub_host_disk.h"   /* host_io_error, host_free_space, host_punch, ... */
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx) { (void)cb; (void)ctx; (void)path; (void)v; (void)nv; return 1; }
static Regs tn_regs;
void vm_create(void) { g_apic = 1; }
void vm_destroy(void) { }
/* snapshots' per-vCPU state (vslop_snap.h): not used by this test */
int cpu_state_get(int cpu, struct CpuState *s) { (void)cpu; (void)s; return 0; }
int cpu_state_set(int cpu, const struct CpuState *s) { (void)cpu; (void)s; return 0; }
void hv_msi(uint64_t addr, uint32_t data) { (void)addr; (void)data; }
void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; (void)addr; (void)data; }
void regs_get(struct Regs *r) { *r = tn_regs; }
void regs_set(const struct Regs *r) { tn_regs = *r; }
int hv_intr_ready(void) { return 1; }
void hv_intr_inject(uint8_t vec) { (void)vec; }
void hv_intr_window(void) { }
void cpu_enter_pm32(uint32_t eip, uint32_t esi, uint32_t gdt_base, uint16_t gdt_limit)
{ (void)eip; (void)esi; (void)gdt_base; (void)gdt_limit; }
void *host_ram_alloc(uint64_t size)
{
    void *p = calloc(1, (size_t)size);
    if (!p) die("host_ram_alloc");
    return p;
}
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size) { (void)id; (void)host; (void)gpa; (void)size; return 1; }

/* the NAT's host side: nothing reaches a host socket here */
int host_net_init(void) { return 1; }
intptr_t host_tcp_connect(uint32_t ip, uint16_t port) { (void)ip; (void)port; return -1; }
intptr_t host_udp_open(void) { return -1; }
#include "stub_host_net6.h"   /* IPv6 sockets: none */
int host_sock_send(intptr_t s, const void *p, int n) { (void)s; (void)p; (void)n; return -1; }
int host_sock_recv(intptr_t s, void *p, int n) { (void)s; (void)p; (void)n; return -1; }
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
void host_sock_shutdown(intptr_t s) { (void)s; }
void host_sock_close(intptr_t s) { (void)s; }
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n) { (void)s; (void)want; memset(got, 0, (size_t)n); return 0; }
uint32_t host_dns_server(void) { return 0x7F000035u; }
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)ip; (void)icmp; (void)n; return -1; }
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
int host_ping_busy(void) { return 0; }

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const char *dir;   /* the scratch folder (argv[1]) */
static char *in_dir(const char *name)
{
    static char b[32][1024];
    static int k;
    char *p = b[k++ & 31];   /* the last 32 stay valid */
    snprintf(p, sizeof b[0], "%s/%s", dir, name);
    return p;
}

/* stat's line for card 0: "... N frames (...), D dropped ..." and the state word */
static void cap_counts(uint64_t *frames, uint64_t *dropped, char *state, size_t sn)
{
    char s[2048];
    ncap_stat(s, sizeof s);
    unsigned long long f = 0, d = 0;
    const char *p = strstr(s, "capture card 0: ");
    *frames = *dropped = 0;
    if (state) state[0] = 0;
    if (!p) return;
    p += 16;
    if (state) { size_t i = 0; while (p[i] && p[i] != ',' && i + 1 < sn) { state[i] = p[i]; i++; } state[i] = 0; }
    const char *q = strstr(p, " frames (");
    while (q && q > p && q[-1] >= '0' && q[-1] <= '9') q--;
    if (q) f = strtoull(q, NULL, 10);
    q = strstr(p, " dropped");
    while (q && q > p && q[-1] >= '0' && q[-1] <= '9') q--;
    if (q) d = strtoull(q, NULL, 10);
    *frames = f; *dropped = d;
}
/* until the writer has closed the file (the state is no longer "on" or "finishing") */
static void cap_wait_done(void)
{
    char st[64];
    uint64_t f, d;
    for (int i = 0; i < 500; i++) {
        cap_counts(&f, &d, st, sizeof st);
        if (strcmp(st, "on") && strcmp(st, "finishing")) return;
        usleep(10000);
    }
    CHECK(0, "the writer never finished (state %s)", st);
}

static uint8_t frm[300000];
static void frame_of(uint32_t n, uint8_t tag)
{
    static int k;   /* every other frame from the guest, as on a card */
    const char *g = "\x52\x54\x00\x12\x34\x56", *nat = "\x52\x55\x0a\x00\x02\x02";
    memset(frm, tag, n);
    memcpy(frm, k & 1 ? g : nat, 6);
    memcpy(frm + 6, k++ & 1 ? nat : g, 6);
}

/* Read a pcap file: the header right, every record whole; frames, and
 * the original and kept length of record k into *orig, *incl. */
static long pcap_read(const char *path, int k, uint32_t *orig, uint32_t *incl, uint8_t *tag)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    uint8_t h[24];
    long n = 0;
    if (fread(h, 1, 24, f) != 24) { fclose(f); return -2; }
    uint32_t magic, snap, link;
    memcpy(&magic, h, 4); memcpy(&snap, h + 16, 4); memcpy(&link, h + 20, 4);
    if (magic != 0xA1B2C3D4u || h[4] != 2 || h[6] != 4 || snap != NCAP_SNAP || link != 1) { fclose(f); return -3; }
    uint64_t last = 0;
    for (;;) {
        uint8_t r[16];
        size_t got = fread(r, 1, 16, f);
        if (!got) break;
        if (got != 16) { fclose(f); return -4; }
        uint32_t s, us, il, ol;
        memcpy(&s, r, 4); memcpy(&us, r + 4, 4); memcpy(&il, r + 8, 4); memcpy(&ol, r + 12, 4);
        uint64_t t = (uint64_t)s * 1000000u + us;
        if (us >= 1000000u || il > ol || il > NCAP_SNAP || t < last) { fclose(f); return -5; }
        last = t;
        static uint8_t b[NCAP_SNAP];
        if (fread(b, 1, il, f) != il) { fclose(f); return -6; }
        if (n == k) { *orig = ol; *incl = il; if (tag) *tag = il > 20 ? b[20] : 0; }
        n++;
    }
    fclose(f);
    return n;
}
static long file_size(const char *p) { struct stat st; return stat(p, &st) ? -1 : (long)st.st_size; }

static void test_options(void)
{
    NetCard c;
    char err[300];
    CHECK(net_parse_card("user,restrict=hostonly", 0, &c, err, sizeof err) && c.restrict_ == NET_RESTRICT_HOSTONLY && !c.nohost,
          "restrict=hostonly: the host is the point of it");
    CHECK(!net_parse_card("user,nohost,restrict=hostonly", 0, &c, err, sizeof err) && strstr(err, "nohost"), "hostonly with nohost refused");
    CHECK(net_parse_card("user,restrict=isolated", 1, &c, err, sizeof err) && c.restrict_ == NET_RESTRICT_ISOLATED, "restrict=isolated");
    CHECK(net_parse_card("user,restrict=internet", 0, &c, err, sizeof err) && c.restrict_ == NET_RESTRICT_INTERNET, "restrict=internet as before");
    CHECK(!net_parse_card("user,restrict=hostonlyx", 0, &c, err, sizeof err) && !net_parse_card("user,restrict=", 0, &c, err, sizeof err),
          "unknown restrict= values refused");
    CHECK(net_parse_card("user,capture=x.pcap,capture-max=1", 2, &c, err, sizeof err), "capture= and capture-max= (%s)", err);
    CHECK(!net_parse_card("user,capture-max=5", 2, &c, err, sizeof err) && strstr(err, "without"), "capture-max= alone refused");
    const char *bad[] = { "user,capture=x,capture-max=0", "user,capture=x,capture-max=1048577", "user,capture=x,capture-max=-1",
                          "user,capture=x,capture-max=99999999999999999999", "user,capture=x,capture-max=1M", "user,capture=x,capture-max=" };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!net_parse_card(bad[i], 2, &c, err, sizeof err), "%s should be refused", bad[i]);
    CHECK(!net_parse_card("user,capture=", 2, &c, err, sizeof err), "an empty capture= refused");
    CHECK(net_parse_card("user,capture=x,capture-max=1048576", 2, &c, err, sizeof err), "capture-max=1048576 (the most)");
    ncap_set(2, NULL, 0);
}

static void test_capture(void)
{
    char msg[1400], err[400];
    const char *p = in_dir("a.pcap");
    ncap_set(0, p, 0);
    net_cap_create = host_capture_create;
    CHECK(net_cap_start(err, sizeof err), "capture start: %s", err);
    struct stat st;
    CHECK(lstat(p, &st) == 0 && (st.st_mode & 0777) == 0600, "the capture file is 0600 (%o)", (unsigned)st.st_mode & 0777);
    LOCK();
    net_select(0);
    for (uint32_t i = 0; i < 100; i++) { frame_of(60 + i * 10, (uint8_t)i); ncap_frame(frm, 60 + i * 10); }
    frame_of(NCAP_SNAP + 1000, 0xEE);
    ncap_frame(frm, NCAP_SNAP + 1000);   /* longer than the snap length: cut, its length kept */
    UNLOCK();
    CHECK(ncap_stop(0, msg, sizeof msg), "capture stop: %s", msg);
    CHECK(!ncap_stop(0, msg, sizeof msg), "a second stop: not capturing");
    cap_wait_done();
    uint32_t o = 0, il = 0;
    uint8_t tag = 0;
    CHECK(pcap_read(p, 37, &o, &il, &tag) == 101 && o == 60 + 370 && il == o && tag == 37, "101 records, record 37 whole (%u %u %u)", o, il, tag);
    CHECK(pcap_read(p, 100, &o, &il, NULL) == 101 && o == NCAP_SNAP + 1000 && il == NCAP_SNAP, "the long frame cut at the snap length (%u %u)", o, il);
    uint64_t f, d;
    char state[64];
    cap_counts(&f, &d, state, sizeof state);
    CHECK(f == 101 && d == 0 && !strcmp(state, "off"), "stat: %llu frames, %llu dropped, %s", (unsigned long long)f, (unsigned long long)d, state);
    /* frames after the stop are not captured */
    LOCK(); frame_of(60, 1); ncap_frame(frm, 60); UNLOCK();
    CHECK(pcap_read(p, 0, &o, &il, NULL) == 101, "nothing after stop");

    /* the start-up file again: an own plain file is emptied and reused */
    CHECK(net_cap_start(err, sizeof err), "reuse of an own file: %s", err);
    LOCK(); frame_of(70, 9); ncap_frame(frm, 70); UNLOCK();
    ncap_stop(0, msg, sizeof msg);
    cap_wait_done();
    CHECK(pcap_read(p, 0, &o, &il, NULL) == 1 && o == 70, "the reused file was emptied first");
    ncap_set(0, NULL, 0);
}

static void test_files(void)
{
    char err[400];
    HostFile h;
    uint64_t ep;
    /* a link to a file: never followed, never written through */
    const char *target = in_dir("target"), *lnk = in_dir("link.pcap");
    int fd = open(target, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(fd >= 0 && write(fd, "keep", 4) == 4, "target made");
    close(fd);
    CHECK(symlink(target, lnk) == 0, "link made");
    CHECK(!host_capture_create(lnk, 1, &h, &ep, err, sizeof err), "a link refused (reuse)");
    CHECK(!host_capture_create(lnk, 0, &h, &ep, err, sizeof err), "a link refused (new)");
    CHECK(file_size(target) == 4, "the link's target untouched");
    /* a dangling link: O_EXCL does not create its target */
    const char *dang = in_dir("dangling.pcap"), *nowhere = in_dir("nowhere");
    CHECK(symlink(nowhere, dang) == 0, "dangling link made");
    CHECK(!host_capture_create(dang, 1, &h, &ep, err, sizeof err) && file_size(nowhere) < 0, "a dangling link refused, nothing made");
    /* a FIFO: refused without blocking */
    const char *fifo = in_dir("fifo.pcap");
    CHECK(mkfifo(fifo, 0600) == 0, "fifo made");
    CHECK(!host_capture_create(fifo, 1, &h, &ep, err, sizeof err) && strstr(err, "not a plain file"), "a FIFO refused (%s)", err);
    /* a folder */
    const char *sub = in_dir("sub.pcap");
    CHECK(mkdir(sub, 0700) == 0, "folder made");
    CHECK(!host_capture_create(sub, 1, &h, &ep, err, sizeof err), "a folder refused");
    /* a file with a second hard link */
    const char *two = in_dir("two.pcap"), *two2 = in_dir("two-b");
    fd = open(two, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(fd >= 0 && write(fd, "keep", 4) == 4, "two made");
    close(fd);
    CHECK(link(two, two2) == 0, "hard link made");
    CHECK(!host_capture_create(two, 1, &h, &ep, err, sizeof err) && file_size(two2) == 4, "a file with two links refused, untouched");
    /* without reuse an existing file is never opened */
    CHECK(!host_capture_create(target, 0, &h, &ep, err, sizeof err) && strstr(err, "exists"), "exists: refused without reuse");
    /* a new one: the wall clock comes back */
    CHECK(host_capture_create(in_dir("new.pcap"), 0, &h, &ep, err, sizeof err) && ep > 1700000000000000ull, "a new file, the time since 1970");
    close(h);
    /* through the option: a link at FILE stops vslop's start with a reason */
    ncap_set(0, lnk, 0);
    CHECK(!net_cap_start(err, sizeof err) && strstr(err, "link"), "capture= at a link: refused (%s)", err);
    ncap_set(0, NULL, 0);

    /* the control port's NAME: a bare name in the capture folder, never an existing file */
    char msg[1400];
    CHECK(!ncap_start(0, "../x.pcap", msg, sizeof msg) && strstr(msg, "bare"), "../x.pcap refused (%s)", msg);
    CHECK(!ncap_start(0, "a/b.pcap", msg, sizeof msg), "a/b.pcap refused");
    CHECK(!ncap_start(0, "target", msg, sizeof msg) && strstr(msg, "exists"), "an existing name refused (%s)", msg);
    CHECK(!ncap_start(1, "x.pcap", msg, sizeof msg) && strstr(msg, "no network card"), "a card that is not there refused");
    CHECK(ncap_start(0, "ctl.pcap", msg, sizeof msg) && file_size(in_dir("ctl.pcap")) >= 0, "start NAME: %s", msg);
    CHECK(!ncap_start(0, "ctl2.pcap", msg, sizeof msg) && strstr(msg, "capturing"), "a second capture on the same card refused");
    ncap_stop(0, msg, sizeof msg);
    cap_wait_done();
    CHECK(ncap_start(0, "", msg, sizeof msg) && strstr(msg, "vslop-20261217-123456.pcap"), "start without NAME: a dated name (%s)", msg);
    ncap_stop(0, msg, sizeof msg);
    cap_wait_done();
    CHECK(file_size(in_dir("vslop-20261217-123456.pcap")) == 24, "the dated file has its header");
}

static void test_cap_and_queue(void)
{
    char err[400], msg[1400], st[64];
    uint64_t f, d;
    /* capture-max=1: the file stops at 1 MB */
    const char *p = in_dir("max.pcap");
    ncap_set(0, p, 1);
    CHECK(net_cap_start(err, sizeof err), "%s", err);
    for (int i = 0; i < 2000; i++) {
        LOCK(); frame_of(1514, 3); ncap_frame(frm, 1514); UNLOCK();
        if (!(i & 63)) usleep(1000);
    }
    cap_wait_done();
    cap_counts(&f, &d, st, sizeof st);
    long sz = file_size(p);
    CHECK(sz > 0 && sz <= (1 << 20) && sz > (1 << 20) - 1530 - 1, "capture-max=1: %ld bytes", sz);
    CHECK(!strcmp(st, "stopped at capture-max"), "state %s", st);
    CHECK(pcap_read(p, 0, &(uint32_t){ 0 }, &(uint32_t){ 0 }, NULL) == (long)f, "every frame counted is in the file (%llu)", (unsigned long long)f);
    CHECK(!ncap_stop(0, msg, sizeof msg), "stop after the cap: not capturing");

    /* a full queue: the writer held off (the lock), frames dropped, counted */
    p = in_dir("full.pcap");
    ncap_set(0, p, 64);
    CHECK(net_cap_start(err, sizeof err), "%s", err);
    LOCK();
    uint64_t t0 = host_ns();
    int n = 0;
    for (; n < 4000; n++) { frame_of(1514, 4); ncap_frame(frm, 1514); }
    uint64_t took = host_ns() - t0;
    UNLOCK();
    ncap_stop(0, msg, sizeof msg);
    cap_wait_done();
    cap_counts(&f, &d, st, sizeof st);
    CHECK(d > 0 && f + d == 4000 && f * 1530 <= NCAP_QUEUE, "full queue: %llu kept, %llu dropped", (unsigned long long)f, (unsigned long long)d);
    CHECK(took < 2000000000ull, "4000 frames into a full queue took %llu ms (never a wait)", (unsigned long long)(took / 1000000));
    CHECK(pcap_read(p, 0, &(uint32_t){ 0 }, &(uint32_t){ 0 }, NULL) == (long)f, "the file holds what was kept");

    /* a write error ends the capture */
    p = in_dir("werr.pcap");
    ncap_set(0, p, 0);
    CHECK(net_cap_start(err, sizeof err), "%s", err);
    usleep(50000);   /* the header written */
    tc_fail_writes = 1;
    LOCK(); frame_of(100, 5); ncap_frame(frm, 100); UNLOCK();
    cap_wait_done();
    tc_fail_writes = 0;
    cap_counts(&f, &d, st, sizeof st);
    CHECK(!strcmp(st, "failed"), "a failed write: state %s", st);
    LOCK(); frame_of(100, 5); ncap_frame(frm, 100); UNLOCK();
    CHECK(file_size(p) == 24, "nothing after the failure (%ld)", file_size(p));
    ncap_set(0, NULL, 0);
}

/* at exit the queue is still written: a child that captures, holds the
 * writer off and exits */
static void test_exit_drain(void)
{
    const char *p = in_dir("exit.pcap");
    fflush(stdout);
    pid_t c = fork();
    if (c == 0) {
        char err[400];
        ncap_set(0, p, 0);
        if (!net_cap_start(err, sizeof err)) _exit(3);
        LOCK();
        for (int i = 0; i < 500; i++) { frame_of(1000, 6); ncap_frame(frm, 1000); }
        exit(0);   /* the lock still held: only the atexit handler can write them */
    }
    int ws = 0;
    CHECK(waitpid(c, &ws, 0) == c && WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "the child exited (%d)", ws);
    CHECK(pcap_read(p, 0, &(uint32_t){ 0 }, &(uint32_t){ 0 }, NULL) == 500, "all 500 frames written at exit (%ld)", pcap_read(p, 0, &(uint32_t){ 0 }, &(uint32_t){ 0 }, NULL));
}

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "usage: test_net_capture SCRATCH-FOLDER\n"); return 2; }
    dir = argv[1];
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&tc_mtx, &ma);
    static char cd[] = "-capture-dir";
    char *av[] = { cd, (char *)dir, NULL };
    int ai = 0;
    capture_option(2, av, &ai);
    g_net = 1;
    net_backend_reset();
    test_options();
    test_capture();
    test_files();
    test_cap_and_queue();
    test_exit_drain();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
