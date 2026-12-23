// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_net_thread.c - the NAT's sender thread (src/net/net_user.c) under load,
 * for ThreadSanitizer, AddressSanitizer and plain runs: tests/test_net_thread.sh.
 *
 * Like tests/bench_net.c, this includes src/core/vslop_core.h with a stub
 * platform, real loopback sockets, a real device lock and the real sender
 * thread (src/host/host_posix.c). Several threads play virtual CPUs: in turn
 * (a "guest" lock, as one guest kernel would serialise its network stack)
 * they run a small guest TCP over the e1000e's rings, taking the device lock
 * for each register access and for machine_poll(), as exits do. The guest
 * opens many connections to sink threads on 127.0.0.1 (through 10.0.2.2),
 * each carrying a stream whose every byte is a function of the connection
 * and its offset, and the sinks check every byte in order. Meanwhile:
 *  - connections come and go (several at a time, up to -conns in all),
 *  - net_backend_reset() runs at random moments (as F11 / a machine reset),
 *  - some streams end with FIN on the last data segment, some after it,
 *  - TSO packets and MSS-sized frames, with and without window scaling,
 *  - the NAT's buffer budget is small (NU_BUF_BUDGET below), so rings hit it,
 *  - some sinks read slowly and some host sockets have small send buffers,
 *    so host sockets fill up,
 *  - the sender sleeps a little inside some send() calls, so connections
 *    are closed, reset and their rings grown while it holds them.
 * Checked: every byte a sink gets is the right one, in order, with no
 * duplicate connection; a connection no reset touched arrives whole and
 * ends cleanly; no unexpected reset; nothing stalls; afterwards the NAT is
 * empty: no connection, no buffer bytes, no busy record, empty queues.
 *
 *   build/test_net_thread [-conns N] [-active N] [-maxlen BYTES] [-cpus N]
 *                         [-noreset] [-nothread] [-seed N] [-v]
 *   -nothread: no sender thread (host_thread() fails): sends on the vCPUs
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t tn_mtx;    /* the device lock */
void plat_lock(void) { pthread_mutex_lock(&tn_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&tn_mtx); }
#ifndef TN_BUDGET
#define TN_BUDGET (2u << 20)
#endif
#define NU_BUF_BUDGET TN_BUDGET   /* small: connections run into it */

#include "core/vslop_core.h"   /* -Isrc; linked with the machine but net_user.c and src/host/host_fs_posix.c */
#include "net/net_user.c"         /* built here, with NU_BUF_BUDGET above */
const int snap_plat_here = SNAP_PLAT_NONE;
/* host_thread() and the event, as vslop_kvm.c has them; -nothread makes
 * host_thread() fail, as on a host that will not start one */
#define host_thread host_thread_real
#include "host/host_posix.c"      /* built here, without its host_thread() */
#undef host_thread
static int tn_nothread;
int host_thread(void (*fn)(void *), void *arg) { return tn_nothread ? 0 : host_thread_real(fn, arg); }

/* ------------------------------------------------------- the stub platform */
void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "test_net_thread: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
void kick(void) { }   /* the "vCPUs" poll */
uint64_t host_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
void host_time(HostTime *t) { HostTime h = { 2026, 12, 17, 4, 12, 34, 56 }; *t = h; }
void host_sleep_ms(uint32_t ms) { usleep(ms * 1000u); }
int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; (void)ro; return 0; }
uint64_t host_size(HostFile f) { (void)f; return 0; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
void host_close(HostFile f) { (void)f; }
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }
int host_path_exists(const char *path) { (void)path; return 0; }
#include "stub_host_disk.h"   /* host_io_error, host_free_space, host_punch, ... */
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx) { (void)cb; (void)ctx; (void)path; (void)v; (void)nv; return 1; }
static Regs tn_regs;
void vm_create(void) { g_apic = 1; }
void vm_destroy(void) { }
/* snapshots' per-vCPU state (vslop_snap.h): not used by this test */
int cpu_state_get(int cpu, struct CpuState *s) { (void)cpu; (void)s; return 0; }
int cpu_state_set(int cpu, const struct CpuState *s) { (void)cpu; (void)s; return 0; }
void hv_msi(uint64_t addr, uint32_t data) { (void)addr; (void)data; }
void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; hv_msi(addr, data); }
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

/* Real sockets, as src/vslop_kvm.c has them. Every second socket gets a
 * small send buffer, so it fills; the sender sleeps in some send() calls,
 * so the vCPUs get to close, reset and grow what it holds meanwhile. */
int host_net_init(void) { return 1; }
static intptr_t sock_nb(int s)
{
    if (s < 0) return -1;
    int fl = fcntl(s, F_GETFL);
    if (fl < 0 || fcntl(s, F_SETFL, fl | O_NONBLOCK) < 0) { close(s); return -1; }
    return s;
}
static struct sockaddr_in sin_of(uint32_t ip, uint16_t port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = htons(port);
    return a;
}
static unsigned tn_nconnect;   /* device lock held (the NAT calls this from vCPUs) */
intptr_t host_tcp_connect(uint32_t ip, uint16_t port)
{
    int s = (int)sock_nb(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)), one = 1;
    if (s < 0) return -1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (tn_nconnect++ & 1) { int sb = 16384; setsockopt(s, SOL_SOCKET, SO_SNDBUF, &sb, sizeof sb); }
    struct sockaddr_in a = sin_of(ip, port);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0 && errno != EINPROGRESS) { close(s); return -1; }
    return s;
}
intptr_t host_udp_open(void) { return sock_nb(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)); }
#include "stub_host_net6.h"   /* IPv6 sockets: none */
static __thread unsigned tn_rand_state = 1;
static unsigned tn_rand(void) { tn_rand_state = tn_rand_state * 1103515245u + 12345u; return tn_rand_state >> 8; }
int host_sock_send(intptr_t s, const void *p, int n)
{
    if (!tn_nothread && tn_rand() % 4 == 0) usleep(tn_rand() % 300);   /* (only the sender sends, with a thread) */
    ssize_t k = send((int)s, p, (size_t)n, MSG_NOSIGNAL);
    if (k >= 0) return (int)k;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
}
int host_sock_recv(intptr_t s, void *p, int n)
{
    ssize_t k = recv((int)s, p, (size_t)n, 0);
    if (k >= 0) return (int)k;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? -1 : -2;
}
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port)
{ (void)s; (void)p; (void)ip; (void)port; return n; }
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port)
{ (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
void host_sock_shutdown(intptr_t s) { shutdown((int)s, SHUT_WR); }
void host_sock_close(intptr_t s) { close((int)s); }
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n)
{
    struct pollfd p[512];
    if (n <= 0) return 0;   /* also keeps (nfds_t)n from wrapping */
    if (n > 512) n = 512;
    for (int i = 0; i < n; i++) {
        p[i].fd = (int)s[i]; p[i].revents = 0;
        p[i].events = (short)(((want[i] & 1) ? POLLIN : 0) | ((want[i] & 2) ? POLLOUT : 0));
    }
    int k = poll(p, (nfds_t)n, 0);
    for (int i = 0; i < n; i++)
        got[i] = (uint8_t)(k > 0 ? (((p[i].revents & (POLLIN | POLLHUP)) ? 1 : 0) | ((p[i].revents & POLLOUT) ? 2 : 0) |
                                    ((p[i].revents & POLLERR) ? 4 : 0)) : 0);
    return k < 0 ? 0 : k;
}
uint32_t host_dns_server(void) { return 0x7F000001u; }
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)ip; (void)icmp; (void)n; return -1; }
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
int host_ping_busy(void) { return 0; }

/* ------------------------------------------------------------ the streams */
static int tn_verbose;
static uint8_t stream_byte(uint32_t id, uint64_t o)
{
    if (o < 4) return (uint8_t)(id >> (8 * o));
    uint32_t x = (uint32_t)o * 0x9E3779B1u + id * 0x85EBCA77u + (uint32_t)(o >> 32);
    x ^= x >> 15; x *= 0x2C1B3C6Du; x ^= x >> 12;
    return (uint8_t)x;
}
static int tn_epoch;              /* net_backend_reset() count (atomic) */
static int epoch_now(void) { return __atomic_load_n(&tn_epoch, __ATOMIC_SEQ_CST); }

/* ------------------------------------------------------------- the sinks */
#define MAXC 8192
static pthread_mutex_t sk_mtx = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int conns;                    /* sink connections that named this id */
    uint64_t bytes;
    int eof, err, bad, epoch_end, done;
} sk[MAXC];
static int sk_anon, sk_fail;
static int tn_lfd;
static uint16_t tn_port;
static int sink_slow(uint32_t id) { return id % 5 == 1; }

static void *sink_conn(void *arg)
{
    int s = (int)(intptr_t)arg;
    static __thread uint8_t b[65536];
    uint64_t got = 0;
    uint32_t id = 0;
    int named = 0, bad = 0, eof = 0, err = 0;
    for (;;) {
        ssize_t k = recv(s, b, sizeof b, 0);
        if (k == 0) { eof = 1; break; }
        if (k < 0) { if (errno == EINTR) continue; err = 1; break; }
        for (ssize_t i = 0; i < k && !bad; i++, got++) {
            if (got < 4) { id |= (uint32_t)b[i] << (8 * got); continue; }
            if (!named) {
                if (id >= MAXC) { bad = 1; break; }
                named = 1;
                pthread_mutex_lock(&sk_mtx);
                sk[id].conns++;
                pthread_mutex_unlock(&sk_mtx);
            }
            if (b[i] != stream_byte(id, got)) bad = 1;
        }
        if (bad) break;
        if (!named && got >= 4) {   /* exactly 4 bytes so far */
            if (id >= MAXC) { bad = 1; break; }
            named = 1;
            pthread_mutex_lock(&sk_mtx);
            sk[id].conns++;
            pthread_mutex_unlock(&sk_mtx);
        }
        if (named && sink_slow(id) && got < (512u << 10)) usleep(1500);   /* a slow reader: the NAT's socket fills */
    }
    close(s);
    pthread_mutex_lock(&sk_mtx);
    if (bad) { sk_fail++; fprintf(stderr, "FAIL: sink: wrong byte at offset %llu of stream %u\n", (unsigned long long)got, id); }
    else if (!named) sk_anon++;
    else { sk[id].bytes = got; sk[id].eof = eof; sk[id].err = err; sk[id].epoch_end = epoch_now(); sk[id].done = 1; }
    pthread_mutex_unlock(&sk_mtx);
    return NULL;
}
static void *sink_listen(void *u)
{
    (void)u;
    for (;;) {
        int s = accept(tn_lfd, NULL, NULL);
        if (s < 0) { if (errno == EINTR || errno == ECONNABORTED) continue; return NULL; }
        pthread_t th;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&a, 256u << 10);
        if (pthread_create(&th, &a, sink_conn, (void *)(intptr_t)s)) die("sink thread");
        pthread_attr_destroy(&a);
    }
}

/* ------------------------------------------------------------- the guest
 * Everything below runs with tn_guest held (one CPU at a time in the
 * guest's network stack); device registers and machine_poll() also take
 * the device lock, one access at a time. */
#define RAM        (64u << 20)
#define TXR        0x100000u
#define RXR        0x101000u
#define NDESC      256u
#define RXBUF      0x200000u
#define TXBUF      0x400000u
#define HDRBUF     0x800000u
static pthread_mutex_t tn_guest = PTHREAD_MUTEX_INITIALIZER;
static uint64_t bar0;
static void wr(uint32_t off, uint32_t v) { LOCK(); mmio_write(bar0 + off, 4, v); UNLOCK(); }
static const uint8_t g_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static const uint8_t gw_mac[6] = { 0x52, 0x55, 0x0A, 0x00, 0x02, 0x02 };
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t ck(uint32_t s, const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i + 1 < n; i += 2) s += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (n & 1) s += (uint32_t)p[n - 1] << 8;
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)s;
}

enum { G_FREE, G_SYN, G_EST, G_DONE, G_RESET };
typedef struct {
    int state, ws, tso, fin_with_data;
    uint32_t id;
    uint16_t sport;
    uint64_t len;                 /* stream bytes */
    uint32_t iss, snd_una, snd_nxt, rcv_nxt, wnd, wscale;
    int peer_fin, ack_now;
    uint64_t t_progress, t_start;
    int epoch0;
} GConn;
static GConn gc[MAXC];
static uint32_t g_nconn, g_started, g_finished, g_active;
static uint32_t opt_conns = 240, opt_active = 12, opt_cpus = 3;
static uint64_t opt_maxlen = 1u << 20;
static int opt_reset = 1;
static unsigned opt_stall = 60;   /* seconds without finishing: stalled */
static uint16_t g_ipid;
static uint32_t tx_tail, tx_clean, rx_head;
static int g_fail;
static uint64_t g_resets, g_rsts, g_probes, g_gobacks;

/* sequence space: the SYN at iss, stream byte o at iss + 1 + o, FIN at iss + 1 + len */
static uint32_t seq_of(const GConn *c, uint64_t o) { return c->iss + 1 + (uint32_t)o; }
static uint64_t off_of(const GConn *c, uint32_t seq) { return (uint32_t)(seq - c->iss - 1); }

static uint32_t mk_hdr(const GConn *c, uint8_t *h, uint8_t flags, uint32_t seq, uint32_t paylen, int tso)
{
    uint32_t tl = (flags & 0x02) ? (c->ws ? 28 : 24) : 20;
    memcpy(h, gw_mac, 6); memcpy(h + 6, g_mac, 6); put16(h + 12, 0x0800);
    uint8_t *ip = h + 14, *t = ip + 20;
    ip[0] = 0x45; ip[1] = 0; put16(ip + 2, tso ? 0 : 20 + tl + paylen); put16(ip + 4, g_ipid++);
    put16(ip + 6, 0x4000); ip[8] = 64; ip[9] = 6; ip[10] = ip[11] = 0;
    put32(ip + 12, 0x0A00020F); put32(ip + 16, 0x0A000202);
    put16(t, c->sport); put16(t + 2, tn_port); put32(t + 4, seq); put32(t + 8, c->rcv_nxt);
    t[12] = (uint8_t)((tl / 4) << 4); t[13] = flags;
    put16(t + 14, 65535); t[16] = t[17] = 0; t[18] = t[19] = 0;
    if (flags & 0x02) {
        t[20] = 2; t[21] = 4; put16(t + 22, 1460);
        if (c->ws) { t[24] = 1; t[25] = 3; t[26] = 3; t[27] = 7; }
    }
    put16(t + 16, ck(0x0A00 + 0x020F + 0x0A00 + 0x0202 + 6 + (tso ? 0 : tl + paylen), NULL, 0));
    return 34 + tl;
}
static uint8_t *txd(uint32_t i) { return gpa_ptr(TXR + (uint64_t)(i % NDESC) * 16, 16); }
static uint32_t tx_free(void) { return NDESC - 1 - (tx_tail - tx_clean); }
static void tx_reap(void) { while (tx_clean != tx_tail && (txd(tx_clean)[12] & 1)) tx_clean++; }
static void put_data(uint64_t addr, uint32_t len, uint8_t cmd, uint8_t popts)
{
    uint8_t *d = txd(tx_tail++);
    memcpy(d, &addr, 8);
    uint32_t lo = len | 1u << 20 | (uint32_t)(cmd | 0x28) << 24, hi = (uint32_t)popts << 8;
    memcpy(d + 8, &lo, 4); memcpy(d + 12, &hi, 4);
}
static void put_legacy(uint64_t addr, uint32_t len, uint8_t cmd)
{
    uint8_t *d = txd(tx_tail++);
    memcpy(d, &addr, 8);
    uint32_t lo = len | (uint32_t)(cmd | 0x08) << 24, hi = 0;
    memcpy(d + 8, &lo, 4); memcpy(d + 12, &hi, 4);
}
static void put_ctx(uint32_t paylen, uint8_t tucmd, uint8_t hdrlen, uint16_t mss)
{
    uint8_t *d = txd(tx_tail++);
    d[0] = 14; d[1] = 14 + 10; d[2] = 14 + 19; d[3] = 0;
    d[4] = 34; d[5] = 34 + 16; d[6] = d[7] = 0;
    uint32_t lo = (paylen & 0xFFFFF) | (uint32_t)(tucmd | 0x28) << 24, hi = (uint32_t)hdrlen << 8 | (uint32_t)mss << 16;
    memcpy(d + 8, &lo, 4); memcpy(d + 12, &hi, 4);
}
/* A segment with no data (SYN, ACK, FIN): one legacy descriptor. */
static int send_ctl(const GConn *c, uint8_t flags, uint32_t seq)
{
    if (tx_free() < 1) return 0;
    uint32_t slot = tx_tail % NDESC;
    uint8_t *h = gpa_ptr(HDRBUF + (uint64_t)slot * 128, 128);
    uint32_t n = mk_hdr(c, h, flags, seq, 0, 0);
    uint8_t *ip = h + 14;
    put16(ip + 10, (uint16_t)~ck(0, ip, 20));
    uint32_t tl = n - 34;
    put16(ip + 20 + 16, 0);
    put16(ip + 20 + 16, (uint16_t)~ck(0x0A00 + 0x020F + 0x0A00 + 0x0202 + 6 + tl, ip + 20, tl));
    put_legacy(HDRBUF + (uint64_t)slot * 128, n, 0x01 | 0x02 | 0x08);
    return 1;
}
/* Stream bytes [o, o + len) as one segment: a TSO packet, or (len <= 1460)
 * one frame; FIN on it if asked. 0 = no room in the ring. */
static int send_data(const GConn *c, uint64_t o, uint32_t len, int fin)
{
    uint8_t fl = (uint8_t)(0x18 | (fin ? 0x01 : 0));
    uint32_t seq = seq_of(c, o);
    if (len <= 1460 && (!c->tso || len < 1460)) {
        if (tx_free() < 3) return 0;
        uint32_t slot = tx_tail % NDESC;
        uint8_t *h = gpa_ptr(HDRBUF + (uint64_t)slot * 128, 128);
        uint32_t hl = mk_hdr(c, h, fl, seq, len, 0);
        uint8_t *b = gpa_ptr(TXBUF + (uint64_t)slot * 4096, 4096);
        for (uint32_t i = 0; i < len; i++) b[i] = stream_byte(c->id, o + i);
        put_ctx(0, 0x01 | 0x02, 0, 0);
        put_data(HDRBUF + (uint64_t)slot * 128, hl, 0x02, 3);
        put_data(TXBUF + (uint64_t)slot * 4096, len, 0x01 | 0x02 | 0x08, 3);
        return 1;
    }
    uint32_t pages = (len + 4095) / 4096;
    if (tx_free() < pages + 3) return 0;
    uint32_t slot = tx_tail % NDESC;
    uint8_t *h = gpa_ptr(HDRBUF + (uint64_t)slot * 128, 128);
    uint32_t hl = mk_hdr(c, h, fl, seq, len, 1);
    put_ctx(len, 0x01 | 0x02 | 0x04, (uint8_t)hl, 1460);
    put_data(HDRBUF + (uint64_t)slot * 128, hl, 0x04 | 0x02, 3);
    for (uint32_t off = 0; off < len; off += 4096) {
        uint32_t k = len - off < 4096 ? len - off : 4096, s = tx_tail % NDESC;
        uint8_t *b = gpa_ptr(TXBUF + (uint64_t)s * 4096, 4096);
        for (uint32_t i = 0; i < k; i++) b[i] = stream_byte(c->id, o + off + i);
        put_data(TXBUF + (uint64_t)s * 4096, k, (uint8_t)(0x04 | 0x02 | (off + k >= len ? 0x09 : 0)), 3);
    }
    return 1;
}

static GConn *by_port(uint16_t port)
{
    uint32_t i = (uint32_t)(port - 20000u);
    return i < g_nconn ? &gc[i] : NULL;
}
static void conn_end(GConn *c, int st)
{
    if (c->state == G_DONE || c->state == G_RESET) return;
    c->state = st;
    g_finished++; g_active--;
}
/* The card handed frames to the guest: SYN-ACKs, ACKs, FINs, RSTs. */
static void rx_process(void)
{
    int n = 0;
    for (;;) {
        uint8_t *d = gpa_ptr(RXR + (uint64_t)(rx_head % NDESC) * 16, 16);
        if (!(d[12] & 1)) break;
        uint32_t len = (uint32_t)(d[8] | d[9] << 8);
        uint8_t *f = gpa_ptr(RXBUF + (uint64_t)(rx_head % NDESC) * 2048, 2048);
        d[12] = 0;
        rx_head++; n++;
        if (len < 54 || get16(f + 12) != 0x0800 || f[23] != 6) continue;
        uint8_t *ip = f + 14, *t = ip + (ip[0] & 15) * 4;
        uint32_t tl = get16(ip + 2), thl = (uint32_t)(t[12] >> 4) * 4;
        uint32_t plen = tl - (uint32_t)(t - ip) - thl;
        GConn *c = by_port(get16(t + 2));
        if (!c || c->state == G_FREE) continue;
        uint8_t fl = t[13];
        uint32_t seq = get32(t + 4), ack = get32(t + 8);
        if (fl & 0x04) {   /* RST */
            if (c->state == G_DONE || c->state == G_RESET) continue;
            g_rsts++;
            if (c->epoch0 == epoch_now()) {
                fprintf(stderr, "FAIL: stream %u reset with no NAT reset during it (%llu of %llu bytes acked)\n", c->id,
                        (unsigned long long)off_of(c, c->snd_una), (unsigned long long)c->len);
                g_fail++;
            }
            conn_end(c, G_RESET);
            continue;
        }
        if (c->state == G_SYN) {
            if ((fl & 0x12) != 0x12 || ack != c->iss + 1) continue;
            c->rcv_nxt = seq + 1;
            c->snd_una = c->snd_nxt = ack;
            c->wscale = 0;
            for (uint32_t i = 20; i + 1 < thl; ) {
                if (t[i] == 0) break;
                if (t[i] == 1) { i++; continue; }
                if (t[i] == 3 && t[i + 1] == 3) c->wscale = t[i + 2];
                if (t[i + 1] < 2) break;
                i += t[i + 1];
            }
            c->wnd = get16(t + 14);
            c->state = G_EST;
            c->ack_now = 1;
            c->t_progress = host_ns();
            continue;
        }
        if (c->state == G_DONE || c->state == G_RESET) {   /* a repeated FIN: ACK it again */
            if (fl & 0x01) c->ack_now = 1;
            continue;
        }
        if (fl & 0x10) {
            int32_t adv = (int32_t)(ack - c->snd_una);
            if (adv > 0 && (int32_t)(ack - seq_of(c, c->len) - 1) <= 0) {
                c->snd_una = ack;
                if ((int32_t)(c->snd_nxt - ack) < 0) c->snd_nxt = ack;
                c->t_progress = host_ns();
            }
            c->wnd = (uint32_t)get16(t + 14) << c->wscale;
        }
        if (plen) c->ack_now = 1;
        if ((fl & 0x01) && seq == c->rcv_nxt) {
            c->rcv_nxt = seq + plen + 1;
            c->peer_fin = 1;
            c->ack_now = 1;
        }
    }
    if (n) wr(E1K_RDT, (rx_head - 1) % NDESC);
}

/* One connection's turn: handshake, data the window allows, FIN, ACKs,
 * retransmission (go back to the oldest unacknowledged byte after 30 ms
 * without progress; a 1-byte probe into a closed window). Returns 1 if it
 * queued anything. */
static int conn_tx(GConn *c, uint64_t now)
{
    int q = 0;
    if (c->state == G_SYN) {
        if (now - c->t_progress > 50000000ull) { if (send_ctl(c, 0x02, c->iss)) { q = 1; c->t_progress = now; } }
        return q;
    }
    if (c->state == G_DONE || c->state == G_RESET) {
        if (c->ack_now && send_ctl(c, 0x10, c->snd_nxt)) { c->ack_now = 0; q = 1; }
        return q;
    }
    uint32_t fin_seq = seq_of(c, c->len);
    if (c->snd_una == fin_seq + 1 && c->peer_fin) {   /* both sides done */
        if (send_ctl(c, 0x10, c->snd_nxt)) { c->ack_now = 0; q = 1; }
        if (c->epoch0 == epoch_now()) conn_end(c, G_DONE); else conn_end(c, G_RESET);
        return q;
    }
    if (c->snd_una != c->snd_nxt && now - c->t_progress > 30000000ull) {   /* go back */
        c->snd_nxt = c->snd_una; c->t_progress = now; g_gobacks++;
    }
    for (int k = 0; k < 8; k++) {
        uint64_t o = off_of(c, c->snd_nxt);
        if ((int32_t)(c->snd_nxt - fin_seq) > 0) break;   /* FIN sent */
        uint32_t inflight = c->snd_nxt - c->snd_una, room = c->wnd > inflight ? c->wnd - inflight : 0;
        uint64_t left = c->len - o;
        if (!left) {   /* only the FIN */
            if (!send_ctl(c, 0x11, c->snd_nxt)) break;
            c->snd_nxt++; c->ack_now = 0; q = 1;
            break;
        }
        uint32_t n = c->tso ? 60000 : 1460;
        if (n > left) n = (uint32_t)left;
        if (n > room) {
            if (room >= 1460 || (room && room >= left)) n = room;
            else if (!inflight && now - c->t_progress > 30000000ull) {   /* a small window for long: probe it */
                n = room ? room : 1; c->t_progress = now; g_probes++;
            } else break;
        }
        int fin = c->fin_with_data && n == left;
        if (!send_data(c, o, n, fin)) break;
        c->snd_nxt += n + (fin ? 1 : 0);
        c->ack_now = 0; q = 1;
        if (fin) break;
    }
    /* everything acknowledged, waiting for the other side's FIN: now and
     * then an ACK, as a keepalive would (after a NAT reset, its RST ends this) */
    if (c->snd_una == c->snd_nxt && (int32_t)(c->snd_nxt - fin_seq) > 0 && now - c->t_progress > 200000000ull) {
        c->ack_now = 1; c->t_progress = now;
    }
    if (c->ack_now && send_ctl(c, 0x10, c->snd_nxt)) { c->ack_now = 0; q = 1; }
    return q;
}

static uint64_t g_next_reset;
static void conn_start(uint64_t now)
{
    GConn *c = &gc[g_nconn];
    memset(c, 0, sizeof *c);
    c->id = g_nconn;
    c->sport = (uint16_t)(20000 + g_nconn);
    unsigned r = tn_rand();
    switch (r % 8) {
    case 0: c->len = r % 4 == 0 ? 0 : 4 + tn_rand() % 3000; break;
    case 1: case 2: c->len = 4 + tn_rand() % 70000; break;
    case 3: case 4: case 5: c->len = 4 + tn_rand() % (300u << 10); break;
    default: c->len = 4 + (uint64_t)tn_rand() % opt_maxlen; break;
    }
    c->ws = tn_rand() % 4 != 0;
    c->tso = tn_rand() % 3 != 0;
    c->fin_with_data = tn_rand() % 2;
    c->iss = tn_rand() * 7919u;
    c->state = G_SYN;
    c->t_start = now;
    c->t_progress = 0;   /* SYN at once */
    c->epoch0 = epoch_now();
    g_nconn++; g_started++; g_active++;
}

/* One CPU's turn in the guest. Returns 1 when everything is finished. */
static int guest_step(int cpu)
{
    pthread_mutex_lock(&tn_guest);
    uint64_t now = host_ns();
    rx_process();
    while (g_active < opt_active && g_started < opt_conns) conn_start(now);
    int q = 0;
    uint32_t first = tn_rand() % (g_nconn ? g_nconn : 1);
    for (uint32_t i = 0; i < g_nconn; i++) {
        GConn *c = &gc[(first + i) % g_nconn];
        if (c->state == G_FREE) continue;
        if (c->state != G_DONE && c->state != G_RESET && now - c->t_start > (uint64_t)opt_stall * 1000000000ull) {
            fprintf(stderr, "FAIL: stream %u stalled: state %d, %llu of %llu bytes acked, window %u, peer FIN %d\n", c->id, c->state,
                    (unsigned long long)off_of(c, c->snd_una), (unsigned long long)c->len, c->wnd, c->peer_fin);
            LOCK();
            NuTcp *n = nu_tcp_find(0x0A000202u, c->sport, tn_port);
            if (n) fprintf(stderr, "  NAT: state %d rx %u/%u tx %u/%u busy %d full %d queued %d err %d told %u wnd %u guest_fin %d"
                           " host_shut %d host_eof %d fin_sent %d fin_acked %d snd %u/%u buffers %llu\n", n->state, n->rx.n, n->rx.cap,
                           n->tx.n, n->tx.cap, n->sbusy, n->sblocked, n->sq.on, n->serr, n->wnd_told, nu_wnd(n), n->guest_fin,
                           n->host_shut, n->host_eof, n->fin_sent, n->fin_acked, n->snd_una, n->snd_nxt, (unsigned long long)nu.buf_bytes);
            else fprintf(stderr, "  NAT: no such connection\n");
            UNLOCK();
            g_fail++;
            conn_end(c, G_RESET);
        }
        q |= conn_tx(c, now);
    }
    if (q) wr(E1K_TDT, tx_tail % NDESC);
    tx_reap();
    LOCK();
    machine_poll();
    if (cpu == 0 && opt_reset && now >= g_next_reset && g_started < opt_conns) {
        if (g_next_reset) {
            net_backend_reset();
            __atomic_add_fetch(&tn_epoch, 1, __ATOMIC_SEQ_CST);
            g_resets++;
        }
        g_next_reset = now + 100000000ull + (uint64_t)(tn_rand() % 400) * 1000000ull;
    }
    UNLOCK();
    int end = g_finished == opt_conns;
    pthread_mutex_unlock(&tn_guest);
    return end;
}
static int tn_quit;
static void *cpu_thread(void *arg)
{
    int cpu = (int)(intptr_t)arg;
    tn_rand_state = 77u + (unsigned)cpu * 1000003u;
    while (!__atomic_load_n(&tn_quit, __ATOMIC_SEQ_CST)) {
        if (guest_step(cpu)) __atomic_store_n(&tn_quit, 1, __ATOMIC_SEQ_CST);
        if (tn_rand() % 4 == 0) sched_yield();
    }
    return NULL;
}

static void setup(void)
{
    ram_size = RAM; ram_high = 0;
    ram = calloc(1, RAM);
    g_net = 1; g_net_nohost = 0; g_net_virtio = 0;   /* -net user,host (peers on 10.0.2.2); these drive the e1000e (virtio-net is the default since 2026-12-18) */
    LOCK();
    legacy_devices_register();
    machine_reset();
    PciFn *f = e1k.fn;
    f->cfg[0x04] |= 7;
    uint8_t *m = f->cfg + f->msi_cap;
    m[4] = 0x00; m[5] = 0x00; m[6] = 0xE0; m[7] = 0xFE; m[12] = 0x41; m[2] |= 1;
    f->cfg_written(f);
    bar0 = pci_bar_addr(f, 0);
    UNLOCK();
    for (uint32_t i = 0; i < NDESC; i++) {
        uint8_t *d = gpa_ptr(RXR + (uint64_t)i * 16, 16);
        uint64_t a = RXBUF + (uint64_t)i * 2048;
        memcpy(d, &a, 8);
    }
    wr(E1K_RDBAL, RXR); wr(E1K_RDBAH, 0); wr(E1K_RDLEN, NDESC * 16); wr(E1K_RDH, 0); wr(E1K_RDT, NDESC - 1);
    wr(E1K_TDBAL, TXR); wr(E1K_TDBAH, 0); wr(E1K_TDLEN, NDESC * 16); wr(E1K_TDH, 0); wr(E1K_TDT, 0);
    wr(E1K_RCTL, 0x04008002u);
    wr(E1K_TCTL, 0x0103F0FAu);
    wr(E1K_IMS, E1K_ICR_TXDW | E1K_ICR_LSC | E1K_ICR_RXT0 | E1K_ICR_RXDMT0 | E1K_ICR_RXO);
}

/* The NAT once the guest is done: connections closed, buffers given back. */
static int nat_check_empty(const char *when)
{
    int bad = 0;
    LOCK();
    uint32_t used = 0, busy = 0;
    NU_FOR_TCP(c) { if (c->used) used++; if (c->sbusy) busy++; }
    if (used || nu.tcp.live || busy || nu.buf_bytes || nu.sq.head || nu.aq.head) {
        fprintf(stderr, "%s: NAT not empty: %u used (%u live), %u busy, %llu buffer bytes, queue %s, attention %s\n", when, used,
                nu.tcp.live, busy, (unsigned long long)nu.buf_bytes, nu.sq.head ? "not empty" : "empty", nu.aq.head ? "not empty" : "empty");
        bad = 1;
    }
    UNLOCK();
    return bad;
}

int main(int argc, char **argv)
{
    unsigned seed = (unsigned)time(NULL);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-conns") && i + 1 < argc) opt_conns = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-active") && i + 1 < argc) opt_active = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-maxlen") && i + 1 < argc) opt_maxlen = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-cpus") && i + 1 < argc) opt_cpus = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-seed") && i + 1 < argc) seed = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-noreset")) opt_reset = 0;
        else if (!strcmp(argv[i], "-stall") && i + 1 < argc) opt_stall = (unsigned)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-nothread")) tn_nothread = 1;
        else if (!strcmp(argv[i], "-v")) tn_verbose = 1;
        else { fprintf(stderr, "usage: %s [-conns N] [-active N] [-maxlen BYTES] [-cpus N] [-noreset] [-nothread] [-seed N] [-v]\n", argv[0]); return 2; }
    }
    if (opt_conns > MAXC || opt_conns > 40000) opt_conns = MAXC;
    if (opt_cpus < 1 || opt_cpus > 16) opt_cpus = 3;
    if (opt_maxlen < 8) opt_maxlen = 8;
    tn_rand_state = seed;
    printf("test_net_thread: seed %u, %u connections (%u at a time, up to %llu bytes), %u CPUs, %s, %s\n", seed, opt_conns,
           opt_active, (unsigned long long)opt_maxlen, opt_cpus, tn_nothread ? "no sender thread" : "sender thread",
           opt_reset ? "resets" : "no resets");
    fflush(stdout);
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&tn_mtx, &ma);

    tn_lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = sin_of(0x7F000001u, 0);
    socklen_t al = sizeof a;
    if (bind(tn_lfd, (struct sockaddr *)&a, sizeof a) || listen(tn_lfd, 128) || getsockname(tn_lfd, (struct sockaddr *)&a, &al))
        die("listen: %s", strerror(errno));
    tn_port = ntohs(a.sin_port);
    pthread_t lt;
    if (pthread_create(&lt, NULL, sink_listen, NULL)) die("listen thread");
    pthread_detach(lt);

    setup();
    LOCK();
    int threaded = nu.sthread;
    UNLOCK();
    if (threaded == tn_nothread) die("sender thread %s", threaded ? "started with -nothread" : "did not start");

    uint64_t t0 = host_ns();
    pthread_t cpu[16];
    for (uint32_t i = 0; i < opt_cpus; i++)
        if (pthread_create(&cpu[i], NULL, cpu_thread, (void *)(intptr_t)i)) die("CPU thread");
    for (uint32_t i = 0; i < opt_cpus; i++) pthread_join(cpu[i], NULL);
    double secs = (double)(host_ns() - t0) / 1e9;

    /* let the sinks see the last ends, the NAT free the last connections */
    int fails = g_fail;
    uint64_t total = 0;
    for (int w = 0; w < 500; w++) {
        pthread_mutex_lock(&tn_guest);
        LOCK(); machine_poll(); uint32_t live = nu.tcp.live; UNLOCK();
        rx_process();
        int q = 0;
        for (uint32_t i = 0; i < g_nconn; i++) q |= conn_tx(&gc[i], host_ns());
        if (q) wr(E1K_TDT, tx_tail % NDESC);
        tx_reap();
        pthread_mutex_unlock(&tn_guest);
        pthread_mutex_lock(&sk_mtx);
        int pending = 0;
        for (uint32_t i = 0; i < g_nconn; i++)
            if (gc[i].state == G_DONE && gc[i].len >= 4 && !sk[i].done) pending = 1;
        pthread_mutex_unlock(&sk_mtx);
        if (!live && !pending) break;
        usleep(10000);
    }
    if (nat_check_empty("after the guest")) fails++;
    LOCK(); net_backend_reset(); UNLOCK();
    usleep(100000);   /* the sender hands back what it held */
    if (nat_check_empty("after a final reset")) fails++;

    uint32_t done = 0, reset = 0, whole = 0;
    pthread_mutex_lock(&sk_mtx);
    for (uint32_t i = 0; i < g_nconn; i++) {
        GConn *c = &gc[i];
        if (sk[i].conns > 1) { fprintf(stderr, "FAIL: stream %u reached the host %d times\n", i, sk[i].conns); fails++; }
        if (sk[i].bytes > c->len) { fprintf(stderr, "FAIL: stream %u: %llu bytes for %llu\n", i, (unsigned long long)sk[i].bytes, (unsigned long long)c->len); fails++; }
        total += sk[i].bytes;
        if (c->state == G_DONE) {
            done++;
            if (c->len < 4) continue;   /* the sink cannot name it */
            if (!sk[i].done || sk[i].bytes != c->len || !sk[i].eof || sk[i].err) {
                fprintf(stderr, "FAIL: stream %u finished in the guest, host got %llu of %llu bytes (%s)\n", i,
                        (unsigned long long)sk[i].bytes, (unsigned long long)c->len,
                        !sk[i].done ? "still open" : sk[i].err ? "error" : sk[i].eof ? "end" : "?");
                fails++;
            } else whole++;
        } else if (c->state == G_RESET) reset++;
        else { fprintf(stderr, "FAIL: stream %u never finished (state %d)\n", i, c->state); fails++; }
    }
    fails += sk_fail;
    pthread_mutex_unlock(&sk_mtx);
    LOCK();
    unsigned long long bc = nus.busy_close, bg = nus.busy_grow, full = nus.snd_full, sends = nus.snd;
    UNLOCK();
    printf("  %.1f s, %.1f MB to the host; %u finished (%u checked whole), %u reset by %llu NAT resets; %llu RSTs, %llu go-backs, %llu probes\n"
           "  host sends %llu (%llu found the socket full); closed while the sender had them %llu, rings grown meanwhile %llu\n",
           secs, (double)total / 1048576.0, done, whole, reset, (unsigned long long)g_resets, (unsigned long long)g_rsts,
           (unsigned long long)g_gobacks, (unsigned long long)g_probes, sends, full, bc, bg);
    if (opt_reset && !g_resets) printf("  note: no reset happened (run too short)\n");
    printf("%s\n", fails ? "FAIL" : "OK");
    return fails ? 1 : 0;
}
