// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * bench_net.c - throughput benchmark for `-net user` with no hypervisor:
 * the e1000e card (src/dev_e1000e.h), or with -virtio virtio-net
 * (src/dev_virtio_net.h), and the NAT behind it (src/net_user.h) driven
 * the way a guest driver drives them, against real loopback sockets.
 *
 * Includes src/vslop_core.h with a stub platform layer (as the fuzz harness
 * does), real non-blocking POSIX sockets, a real device lock and the NAT's
 * real sender thread (src/host_posix.h). A "guest" written here sets up
 * the card's rings, runs a minimal TCP of its own over it, and either sends
 * (upload: guest -> NAT -> host socket -> a sink thread) or receives
 * (download: a source thread -> host socket -> NAT -> guest).
 *
 * What it reports per direction:
 *  - MB/s on this machine (the guest is simulated on the vCPU's thread, so
 *    its own work is in the wall time too; upload sends run on the sender)
 *  - vmm us/MB: time the vCPU thread spends inside vslop's code (register
 *    accesses that would be VM exits, and machine_poll()), including the
 *    host socket syscalls made there; "host send on the vCPU" is the part
 *    of it in send() (0 with the sender thread)
 *  - per MB: register accesses ("exits"), interrupts (MSIs), frames into the
 *    guest, frames out of the guest, host send()/recv() calls
 * The exit and interrupt counts matter most on WHP, where each costs
 * microseconds that this machine does not see.
 *
 *   build/bench_net [-virtio] [-mb N] [-notso] [-seg BYTES] [-perpkt] [-up|-down] [-wnd BYTES] [-rate MB/s]
 *     -virtio virtio-net instead of the e1000e, driven as Linux's virtio_net
 *             drives it: EVENT_IDX, mergeable 4 KB receive buffers, GSO both
 *             ways; a kick only when the device asks for one
 *     -notso  the guest sends 1460-byte frames instead of 64000-byte TSO packets
 *     -seg    the largest TSO packet (default 64000; Windows 11 sends about 16384)
 *     -perpkt upload: write TDT after every packet (and take interrupts), as
 *             Windows 11 does, instead of once per batch
 *     -wnd    the guest's receive window (scaled), for download; default 65535
 *     -rate   the host-side peer reads (upload) or writes (download) no faster
 *             than this, as a real link would; e.g. 262 for 2.2 Gbit/s
 *   (make bench runs it with no options)
 */
#define _GNU_SOURCE
#include <sched.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* a real device lock, as vslop_kvm.c has it: the NAT's sender thread takes it */
static pthread_mutex_t bn_mtx;
static uint64_t bn_lock_wait_ns;   /* the vCPU thread's time waiting for the lock (the sender had it) */
static uint64_t bn_now(void);
static int bn_on_vcpu(void);
static void bn_lock(void)
{
    if (pthread_mutex_trylock(&bn_mtx) == 0) return;
    uint64_t t0 = bn_now();
    pthread_mutex_lock(&bn_mtx);
    if (bn_on_vcpu()) bn_lock_wait_ns += bn_now() - t0;
}
#define LOCK()   bn_lock()
#define UNLOCK() pthread_mutex_unlock(&bn_mtx)
typedef int atom_t;
static inline atom_t bn_xchg(volatile atom_t *p, atom_t v) { atom_t o = *p; *p = v; return o; }
#define ATOM_XCHG(p, v) bn_xchg((p), (v))
typedef struct { uint16_t Selector; uint64_t Base; } SegReg;
typedef int HostFile;

#include "../src/vslop_core.h"
#include "../src/host_posix.h"   /* host_thread(), host_event_*(): the NAT's sender thread */
#ifdef _WIN32
#include "../src/host_fs_win.h"   /* -share (dev_virtiofs.h) */
#else
#include "../src/host_fs_posix.h"
#endif

/* ------------------------------------------------------- the stub platform */
static void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "bench_net: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
static void kick(void) { }
static uint64_t host_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void host_time(HostTime *t) { HostTime h = { 2026, 12, 16, 3, 12, 34, 56 }; *t = h; }
static void host_sleep_ms(uint32_t ms) { (void)ms; }
static int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; (void)ro; return 0; }
static uint64_t host_size(HostFile f) { (void)f; return 0; }
static int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
static int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
static void host_close(HostFile f) { (void)f; }
static int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }
static int host_path_exists(const char *path) { (void)path; return 0; }
static int host_save_file(const char *path, const void *p, uint32_t n) { (void)path; (void)p; (void)n; return 1; }
static Regs bn_regs;
static void vm_create(void) { g_apic = 1; }
static void vm_destroy(void) { }
static unsigned long bn_msis;
static void hv_msi(uint64_t addr, uint32_t data) { (void)addr; (void)data; bn_msis++; }
static void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; hv_msi(addr, data); }
static void regs_get(struct Regs *r) { *r = bn_regs; }
static void regs_set(const struct Regs *r) { bn_regs = *r; }
static int hv_intr_ready(void) { return 1; }
static void hv_intr_inject(uint8_t vec) { (void)vec; }
static void hv_intr_window(void) { }
static void cpu_enter_pm32(uint32_t eip, uint32_t esi, uint32_t gdt_base, uint16_t gdt_limit)
{ (void)eip; (void)esi; (void)gdt_base; (void)gdt_limit; }
static void *host_ram_alloc(uint64_t size)
{
    void *p = calloc(1, (size_t)size);
    if (!p) die("host_ram_alloc");
    return p;
}
static int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size) { (void)id; (void)host; (void)gpa; (void)size; return 1; }

/* Real sockets, as src/vslop_kvm.c has them, with call counters. */
static unsigned long bn_sends, bn_recvs;
static pthread_t bn_vcpu;          /* the simulated guest's (and vCPU's) thread */
static int bn_on_vcpu(void) { return pthread_equal(pthread_self(), bn_vcpu); }
static uint64_t bn_now(void) { return host_ns(); }
static uint64_t bn_vcpu_send_ns;   /* time in host send() on that thread */
static int host_net_init(void) { return 1; }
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
static intptr_t host_tcp_connect(uint32_t ip, uint16_t port)
{
    int s = (int)sock_nb(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)), one = 1;
    if (s < 0) return -1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct sockaddr_in a = sin_of(ip, port);
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0 && errno != EINPROGRESS) { close(s); return -1; }
    return s;
}
static intptr_t host_udp_open(void) { return sock_nb(socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)); }
static int host_sock_send(intptr_t s, const void *p, int n)
{
    bn_sends++;
    int on_vcpu = pthread_equal(pthread_self(), bn_vcpu);
    uint64_t t0 = on_vcpu ? host_ns() : 0;
    ssize_t k = send((int)s, p, (size_t)n, MSG_NOSIGNAL);
    if (on_vcpu) bn_vcpu_send_ns += host_ns() - t0;
    if (k >= 0) return (int)k;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? 0 : -1;
}
static int host_sock_recv(intptr_t s, void *p, int n)
{
    bn_recvs++;
    ssize_t k = recv((int)s, p, (size_t)n, 0);
    if (k >= 0) return (int)k;
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? -1 : -2;
}
static int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port)
{ (void)s; (void)p; (void)ip; (void)port; return n; }
static int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port)
{ (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
static void host_sock_shutdown(intptr_t s) { shutdown((int)s, SHUT_WR); }
static void host_sock_close(intptr_t s) { close((int)s); }
static int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n)
{
    struct pollfd p[64];
    if (n <= 0) return 0;   /* also keeps (nfds_t)n from wrapping */
    if (n > 64) n = 64;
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
static uint32_t host_dns_server(void) { return 0; }
static int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)ip; (void)icmp; (void)n; return -1; }
static int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
static int host_ping_busy(void) { return 0; }

/* ---------------------------------------------------- the host-side peer */
static int bn_lfd;
static uint16_t bn_port;
static uint64_t bn_total;                 /* bytes to move */
static volatile uint64_t bn_sunk;         /* upload: bytes the sink has received */
static volatile int bn_stop;
static double bn_rate;                    /* -rate: the peer's MB/s, as a real link's (0 = as fast as it can) */
/* Hold the peer to bn_rate: sleep until `done` bytes are due. */
static void pace(uint64_t t0, uint64_t done)
{
    if (bn_rate <= 0) return;
    uint64_t due = t0 + (uint64_t)((double)done / (bn_rate * 1048576.0) * 1e9), now = host_ns();
    if (due > now) { struct timespec ts = { (time_t)((due - now) / 1000000000u), (long)((due - now) % 1000000000u) }; nanosleep(&ts, NULL); }
}
/* The peer thread and the "vCPU" each on a core of their own, when there are
 * cores to spare: less scheduling noise between runs. */
static void pin(int cpu)
{
    cpu_set_t m;
    CPU_ZERO(&m); CPU_SET(cpu, &m);
    if (sysconf(_SC_NPROCESSORS_ONLN) > 2) pthread_setaffinity_np(pthread_self(), sizeof m, &m);
}
static void *sink_thread(void *u)
{
    (void)u;
    pin(2);
    int s = accept(bn_lfd, NULL, NULL);
    static uint8_t b[1 << 18];
    uint64_t t0 = host_ns();
    for (;;) {
        ssize_t k = recv(s, b, bn_rate > 0 ? 16384 : sizeof b, 0);
        if (k <= 0) break;
        bn_sunk += (uint64_t)k;
        pace(t0, bn_sunk);
    }
    close(s);
    return NULL;
}
static void *source_thread(void *u)
{
    (void)u;
    pin(2);
    int s = accept(bn_lfd, NULL, NULL);
    static uint8_t b[1 << 16];
    for (size_t i = 0; i < sizeof b; i++) b[i] = (uint8_t)(i * 7);
    uint64_t left = bn_total, t0 = host_ns();
    size_t chunk = bn_rate > 0 ? 16384 : sizeof b;
    while (left && !bn_stop) {
        ssize_t k = send(s, b, left < chunk ? (size_t)left : chunk, MSG_NOSIGNAL);
        if (k <= 0) break;
        left -= (uint64_t)k;
        pace(t0, bn_total - left);
    }
    shutdown(s, SHUT_WR);
    char c;
    while (recv(s, &c, 1, 0) > 0) { }
    close(s);
    return NULL;
}

/* -------------------------------------------------------- the guest driver */
#define RAM        (64u << 20)
#define TXR        0x100000u      /* transmit ring, 256 descriptors */
#define RXR        0x101000u      /* receive ring, 256 descriptors */
#define NDESC      256u
#define RXBUF      0x200000u      /* 2 KB each */
#define TXBUF      0x400000u      /* per transmit descriptor: 4 KB */
#define HDRBUF     0x800000u      /* per transmit descriptor: a header copy */
static uint64_t bar0;
static unsigned long bn_exits;
static uint64_t bn_vmm_ns;
static int g_tso = 1;
static uint32_t g_seg = 64000;   /* -seg: largest TSO packet the guest makes */
static int g_perpkt;              /* -perpkt: a TDT write after each packet */
static int g_virtio;              /* -virtio: virtio-net instead of the e1000e */

static uint32_t rd(uint32_t off)
{
    uint64_t t = host_ns();
    LOCK();
    uint32_t v = (uint32_t)mmio_read(bar0 + off, 4);
    UNLOCK();
    bn_vmm_ns += host_ns() - t; bn_exits++;
    return v;
}
static void wrs(uint32_t off, int sz, uint64_t v)
{
    uint64_t t = host_ns();
    LOCK();
    mmio_write(bar0 + off, sz, v);
    UNLOCK();
    bn_vmm_ns += host_ns() - t; bn_exits++;
}
static void wr(uint32_t off, uint32_t v) { wrs(off, 4, v); }
/* Nothing to do: as a guest would halt (and its vCPU wait without the
 * device lock), let the other threads run before polling again. */
static void poll_vmm(void);
static void idle_vmm(void) { poll_vmm(); sched_yield(); }
static void poll_vmm(void)
{
    uint64_t t = host_ns();
    LOCK();
    machine_poll();
    UNLOCK();
    bn_vmm_ns += host_ns() - t;
}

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

/* guest TCP state */
static uint16_t g_sport = 40000;
static uint32_t g_snd_una, g_snd_nxt, g_rcv_nxt, g_wnd, g_wscale_peer, g_my_wnd = 65535;
static int g_established, g_ws_ok;
static uint64_t g_rcvd;
static uint16_t g_ipid;
static uint32_t tx_tail, tx_clean;   /* our transmit ring: next free, oldest not yet done */

/* Headers (Ethernet + IPv4 + TCP, 54 bytes, or 58/60 with options) at h. */
static uint32_t mk_hdr(uint8_t *h, uint8_t flags, uint32_t seq, uint32_t paylen, int tso)
{
    uint32_t tl = (flags & 0x02) ? 28 : 20;
    memcpy(h, gw_mac, 6); memcpy(h + 6, g_mac, 6); put16(h + 12, 0x0800);
    uint8_t *ip = h + 14, *t = ip + 20;
    ip[0] = 0x45; ip[1] = 0; put16(ip + 2, tso ? 0 : 20 + tl + paylen); put16(ip + 4, g_ipid++);
    put16(ip + 6, 0x4000); ip[8] = 64; ip[9] = 6; ip[10] = ip[11] = 0;
    put32(ip + 12, 0x0A00020F); put32(ip + 16, 0x0A000202);
    put16(t, g_sport); put16(t + 2, bn_port); put32(t + 4, seq); put32(t + 8, g_rcv_nxt);
    t[12] = (uint8_t)((tl / 4) << 4); t[13] = flags;
    uint32_t w = g_my_wnd >> (g_ws_ok ? 7 : 0);
    put16(t + 14, w > 65535 ? 65535 : w); t[16] = t[17] = 0; t[18] = t[19] = 0;
    if (flags & 0x02) { t[20] = 2; t[21] = 4; put16(t + 22, 1460); t[24] = 1; t[25] = 3; t[26] = 3; t[27] = 7; }
    /* the checksum field holds the pseudo-header sum, as Linux and Windows leave it for the card */
    uint32_t ps = 0x0A00 + 0x020F + 0x0A00 + 0x0202 + 6 + (tso ? 0 : tl + paylen);
    put16(t + 16, ck(ps, NULL, 0));
    return 34 + tl;
}
static uint8_t *txd(uint32_t i) { return gpa_ptr(TXR + (uint64_t)(i % NDESC) * 16, 16); }
static uint32_t tx_free(void) { return NDESC - 1 - (tx_tail - tx_clean); }
static void tx_reap(void)
{
    while (tx_clean != tx_tail && (txd(tx_clean)[12] & 1)) tx_clean++;   /* every descriptor has RS */
}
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
    d[0] = 14; d[1] = 14 + 10; d[2] = 14 + 19; d[3] = 0;   /* IP: start, checksum, end */
    d[4] = 34; d[5] = 34 + 16; d[6] = d[7] = 0;            /* TCP: start, checksum, to the end */
    uint32_t lo = (paylen & 0xFFFFF) | (uint32_t)(tucmd | 0x28) << 24, hi = (uint32_t)hdrlen << 8 | (uint32_t)mss << 16;
    memcpy(d + 8, &lo, 4); memcpy(d + 12, &hi, 4);
}
/* A small frame (handshake, ACK): legacy descriptor, checksum done here. */
static void v_send_ctl(uint8_t flags);
static uint32_t v_send_data(uint32_t len);
static void send_ctl(uint8_t flags)
{
    if (g_virtio) { v_send_ctl(flags); return; }
    uint32_t slot = tx_tail % NDESC;
    uint8_t *h = gpa_ptr(HDRBUF + (uint64_t)slot * 128, 128);
    uint32_t n = mk_hdr(h, flags, g_snd_nxt, 0, 0);
    uint8_t *ip = h + 14;
    put16(ip + 10, (uint16_t)~ck(0, ip, 20));
    uint32_t tl = n - 34;
    put16(ip + 20 + 16, 0);
    put16(ip + 20 + 16, (uint16_t)~ck(0x0A00 + 0x020F + 0x0A00 + 0x0202 + 6 + tl, ip + 20, tl));
    put_legacy(HDRBUF + (uint64_t)slot * 128, n, 0x01 | 0x02 | 0x08);
    if (flags & 0x03) g_snd_nxt++;
}
static uint8_t g_pattern[65536];
/* Queue up to `len` bytes of data as one TSO packet (or MSS frames without TSO). */
static uint32_t send_data(uint32_t len)
{
    if (g_virtio) return v_send_data(len);
    if (!g_tso) {
        if (len > 1460) len = 1460;
        if (tx_free() < 3) return 0;
        uint32_t slot = tx_tail % NDESC;
        uint8_t *h = gpa_ptr(HDRBUF + (uint64_t)slot * 128, 128);
        uint32_t hl = mk_hdr(h, 0x10, g_snd_nxt, len, 0);
        uint8_t *b = gpa_ptr(TXBUF + (uint64_t)slot * 4096, 4096);
        memcpy(b, g_pattern + (g_snd_nxt & 0x7FFF), len);
        put_ctx(0, 0x01 | 0x02, 0, 0);
        put_data(HDRBUF + (uint64_t)slot * 128, hl, 0x02, 3);
        put_data(TXBUF + (uint64_t)slot * 4096, len, 0x01 | 0x02 | 0x08, 3);
        g_snd_nxt += len;
        return len;
    }
    uint32_t pages = (len + 4095) / 4096;
    if (tx_free() < pages + 3) return 0;
    uint32_t slot = tx_tail % NDESC;
    uint8_t *h = gpa_ptr(HDRBUF + (uint64_t)slot * 128, 128);
    uint32_t hl = mk_hdr(h, 0x18, g_snd_nxt, len, 1);
    put_ctx(len, 0x01 | 0x02 | 0x04, (uint8_t)hl, 1460);
    put_data(HDRBUF + (uint64_t)slot * 128, hl, 0x04 | 0x02, 3);
    for (uint32_t off = 0; off < len; off += 4096) {
        uint32_t k = len - off < 4096 ? len - off : 4096, s = tx_tail % NDESC;
        uint8_t *b = gpa_ptr(TXBUF + (uint64_t)s * 4096, 4096);
        memcpy(b, g_pattern + ((g_snd_nxt + off) & 0x7FFF), k);
        put_data(TXBUF + (uint64_t)s * 4096, k, (uint8_t)(0x04 | 0x02 | (off + k >= len ? 0x09 : 0)), 3);
    }
    g_snd_nxt += len;
    return len;
}


/* ---- the virtio-net driver (-virtio), as Linux's virtio_net drives it */
#define VQ_RX_DESC  0x100000u
#define VQ_RX_AVAIL 0x101000u
#define VQ_RX_USED  0x102000u
#define VQ_TX_DESC  0x104000u
#define VQ_TX_AVAIL 0x105000u
#define VQ_TX_USED  0x106000u
#define VRXBUF      0x200000u     /* 4 KB each, mergeable */
#define VTXBUF      0x1000000u    /* per transmit slot: header and packet */
#define VTXSLOT     0x11000u
static uint16_t v_tx_avail, v_tx_used_seen, v_rx_avail, v_rx_used_seen;
static uint16_t *vq16(uint64_t a) { return (uint16_t *)gpa_ptr(a, 2); }
static uint16_t v_tx_free(void) { return (uint16_t)(NDESC - (uint16_t)(v_tx_avail - v_tx_used_seen)); }
static void v_desc(uint64_t table, uint16_t i, uint64_t addr, uint32_t len, uint16_t flags)
{
    uint8_t *d = gpa_ptr(table + 16ull * i, 16);
    memcpy(d, &addr, 8); memcpy(d + 8, &len, 4); memcpy(d + 12, &flags, 2); memset(d + 14, 0, 2);
}
static void v_avail_add(uint64_t avail, uint16_t *idx, uint16_t id)
{
    *vq16(avail + 4 + 2ull * (*idx % NDESC)) = id;
    (*idx)++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *vq16(avail + 2) = *idx;
}
/* Kick queue q if the device asked for it (vring_need_event on avail_event). */
static void v_kick(int q, uint16_t old, uint16_t now)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint16_t ev = *vq16((q ? VQ_TX_USED : VQ_RX_USED) + 4 + 8ull * NDESC);
    if ((uint16_t)(now - ev - 1) < (uint16_t)(now - old)) wrs(0x1800 + 4u * (uint32_t)q, 2, (uint64_t)q);
}
/* Header + frame from the slot of the next transmit descriptor. */
static void v_tx_post(uint32_t len)
{
    uint16_t id = v_tx_avail % NDESC;
    v_desc(VQ_TX_DESC, id, VTXBUF + (uint64_t)id * VTXSLOT, 12 + len, 0);
    v_avail_add(VQ_TX_AVAIL, &v_tx_avail, id);
}
static uint8_t *v_tx_slot(void) { return gpa_ptr(VTXBUF + (uint64_t)(v_tx_avail % NDESC) * VTXSLOT, VTXSLOT); }
static void v_tx_reap(void) { v_tx_used_seen = *vq16(VQ_TX_USED + 2); }
static void v_send_ctl(uint8_t flags)
{
    uint8_t *b = v_tx_slot();
    memset(b, 0, 12);
    uint8_t *h = b + 12;
    uint32_t n = mk_hdr(h, flags, g_snd_nxt, 0, 0);
    uint8_t *ip = h + 14;
    put16(ip + 10, (uint16_t)~ck(0, ip, 20));
    uint32_t tl = n - 34;
    b[0] = 1; b[6] = 34; b[8] = 16;   /* NEEDS_CSUM at 34 + 16: the pseudo-header sum is in place */
    (void)tl;
    v_tx_post(n);
    if (flags & 0x03) g_snd_nxt++;
}
static uint32_t v_send_data(uint32_t len)
{
    if (!g_tso && len > 1460) len = 1460;
    if (v_tx_free() < 1) return 0;
    uint8_t *b = v_tx_slot(), *h = b + 12;
    memset(b, 0, 12);
    uint32_t hl = mk_hdr(h, 0x18, g_snd_nxt, len, 0);
    put16(h + 14 + 10, (uint16_t)~ck(0, h + 14, 20));
    memcpy(h + hl, g_pattern + (g_snd_nxt & 0x7FFF), len);
    b[0] = 1; b[6] = 34; b[8] = 16;
    if (g_tso && len > 1460) { b[1] = 1; b[2] = (uint8_t)hl; b[4] = 1460 & 0xFF; b[5] = 1460 >> 8; }
    v_tx_post(hl + len);
    g_snd_nxt += len;
    return len;
}
static void v_rx_post(uint16_t id)
{
    v_desc(VQ_RX_DESC, id, VRXBUF + 4096ull * id, 4096, 2 /* WRITE */);
    v_avail_add(VQ_RX_AVAIL, &v_rx_avail, id);
}
/* Received frames: mergeable buffers, num_buffers in the first one's header. */
static int v_rx_process(int *got_data)
{
    int n = 0;
    *got_data = 0;
    uint16_t old = v_rx_avail;
    for (;;) {
        uint16_t uidx = *vq16(VQ_RX_USED + 2);
        if (uidx == v_rx_used_seen) break;
        uint8_t *e = gpa_ptr(VQ_RX_USED + 4 + 8ull * (v_rx_used_seen % NDESC), 8);
        uint32_t id, len; memcpy(&id, e, 4); memcpy(&len, e + 4, 4);
        uint8_t *b = gpa_ptr(VRXBUF + 4096ull * id, 4096);
        uint16_t nb = (uint16_t)(b[10] | b[11] << 8);
        if (!nb || (uint16_t)(uidx - v_rx_used_seen) < nb) break;   /* not all there yet (cannot happen) */
        for (uint16_t k = 0; k < nb; k++) {
            uint8_t *ek = gpa_ptr(VQ_RX_USED + 4 + 8ull * ((uint16_t)(v_rx_used_seen + k) % NDESC), 8);
            uint32_t idk; memcpy(&idk, ek, 4);
            v_rx_post((uint16_t)idk);
        }
        v_rx_used_seen = (uint16_t)(v_rx_used_seen + nb);
        n++;
        uint8_t *f = b + 12;
        if (len < 12 + 54 || get16(f + 12) != 0x0800 || f[23] != 6) continue;
        uint8_t *ip = f + 14, *t = ip + (ip[0] & 15) * 4;
        uint32_t tl = get16(ip + 2), thl = (uint32_t)(t[12] >> 4) * 4;
        uint32_t plen = tl - (uint32_t)(t - ip) - thl;
        if (get16(t + 2) != g_sport) continue;
        uint8_t fl = t[13];
        uint32_t seq = get32(t + 4), ack = get32(t + 8);
        if ((fl & 0x12) == 0x12 && !g_established) {
            g_rcv_nxt = seq + 1; g_snd_una = ack; g_wscale_peer = 0;
            for (uint32_t i = 20; i + 1 < thl; ) {
                if (t[i] == 0) break;
                if (t[i] == 1) { i++; continue; }
                if (t[i] == 3 && t[i + 1] == 3) { g_wscale_peer = t[i + 2]; g_ws_ok = 1; }
                if (t[i + 1] < 2) break;
                i += t[i + 1];
            }
            g_wnd = get16(t + 14);
            g_established = 1;
            continue;
        }
        if (fl & 0x04) die("guest: connection reset");
        if (fl & 0x10) {
            if ((int32_t)(ack - g_snd_una) > 0) g_snd_una = ack;
            g_wnd = (uint32_t)get16(t + 14) << g_wscale_peer;
        }
        if (plen && seq == g_rcv_nxt) { g_rcv_nxt += plen; g_rcvd += plen; *got_data = 1; }
        else if (plen) *got_data = 1;
    }
    /* interrupts again from the next used buffer on (used_event) */
    *vq16(VQ_RX_AVAIL + 4 + 2ull * NDESC) = v_rx_used_seen;
    if (v_rx_avail != old) v_kick(0, old, v_rx_avail);
    return n;
}
static void v_setup(void)
{
    PciFn *f = vn.v.pci;
    f->cfg[0x04] |= 7;
    bar0 = pci_bar_addr(f, 0);
    for (int vec = 0; vec < 3; vec++) {   /* MSI-X table: vectors 0 (receive), 1 (transmit), 2 (configuration) */
        wr(0x2000 + 16u * (uint32_t)vec, 0xFEE00000u); wr(0x2004 + 16u * (uint32_t)vec, 0);
        wr(0x2008 + 16u * (uint32_t)vec, 0x41u + (uint32_t)vec); wr(0x200C + 16u * (uint32_t)vec, 0);
    }
    f->cfg[f->msix_cap + 3] |= 0x80;   /* MSI-X on */
    f->cfg_written(f);
    wrs(0x14, 1, 1); wrs(0x14, 1, 3);
    uint64_t feat = VNET_F_CSUM | VNET_F_GUEST_CSUM | VNET_F_MAC | VNET_F_GUEST_TSO4 | VNET_F_HOST_TSO4 |
                    VNET_F_MRG_RXBUF | VNET_F_STATUS | VIRTIO_F_RING_EVENT_IDX | VIRTIO_F_VERSION_1;
    wr(0x08, 0); wr(0x0C, (uint32_t)feat); wr(0x08, 1); wr(0x0C, (uint32_t)(feat >> 32));
    wrs(0x14, 1, 0x0B);
    const uint32_t d[2] = { VQ_RX_DESC, VQ_TX_DESC }, a[2] = { VQ_RX_AVAIL, VQ_TX_AVAIL }, u[2] = { VQ_RX_USED, VQ_TX_USED };
    for (int q = 0; q < 2; q++) {
        wrs(0x16, 2, (uint64_t)q); wrs(0x18, 2, NDESC); wrs(0x1A, 2, (uint64_t)q);
        wr(0x20, d[q]); wr(0x24, 0); wr(0x28, a[q]); wr(0x2C, 0); wr(0x30, u[q]); wr(0x34, 0);
        wrs(0x1C, 2, 1);
    }
    wrs(0x14, 1, 0x0F);
    for (uint16_t i = 0; i < NDESC; i++) v_rx_post(i);
    v_kick(0, 0, v_rx_avail);
    *vq16(VQ_RX_AVAIL + 4 + 2ull * NDESC) = 0;   /* used_event: interrupt from the first one */
    *vq16(VQ_TX_AVAIL + 4 + 2ull * NDESC) = 0;
}

/* Interrupt handler: ICR, then the receive ring. Returns frames seen. */
static uint32_t rx_head;
static int rx_process(int *got_data)
{
    int n = 0;
    *got_data = 0;
    for (;;) {
        uint8_t *d = gpa_ptr(RXR + (uint64_t)(rx_head % NDESC) * 16, 16);
        if (!(d[12] & 1)) break;
        uint32_t len = (uint32_t)(d[8] | d[9] << 8);
        uint8_t *f = gpa_ptr(RXBUF + (uint64_t)(rx_head % NDESC) * 2048, 2048);
        d[12] = 0;
        rx_head++;
        n++;
        if (len < 54 || get16(f + 12) != 0x0800 || f[23] != 6) continue;
        uint8_t *ip = f + 14, *t = ip + (ip[0] & 15) * 4;
        uint32_t tl = get16(ip + 2), thl = (uint32_t)(t[12] >> 4) * 4;
        uint32_t plen = tl - (uint32_t)(t - ip) - thl;
        if (get16(t + 2) != g_sport) continue;
        uint8_t fl = t[13];
        uint32_t seq = get32(t + 4), ack = get32(t + 8);
        if ((fl & 0x12) == 0x12 && !g_established) {   /* SYN-ACK */
            g_rcv_nxt = seq + 1;
            g_snd_una = ack;
            g_wscale_peer = 0;
            for (uint32_t i = 20; i + 1 < thl; ) {
                if (t[i] == 0) break;
                if (t[i] == 1) { i++; continue; }
                if (t[i] == 3 && t[i + 1] == 3) { g_wscale_peer = t[i + 2]; g_ws_ok = 1; }
                if (t[i + 1] < 2) break;
                i += t[i + 1];
            }
            g_wnd = get16(t + 14);
            g_established = 1;
            continue;
        }
        if (fl & 0x04) die("guest: connection reset");
        if (fl & 0x10) {
            if ((int32_t)(ack - g_snd_una) > 0) g_snd_una = ack;
            g_wnd = (uint32_t)get16(t + 14) << g_wscale_peer;
        }
        if (plen && seq == g_rcv_nxt) { g_rcv_nxt += plen; g_rcvd += plen; *got_data = 1; }
        else if (plen) *got_data = 1;   /* out of order: ACK what we have */
    }
    return n;
}
static void rx_return(void)
{
    if (!rx_head) return;
    wr(E1K_RDT, (rx_head - 1) % NDESC);
}

static void setup(void)
{
    ram_size = RAM; ram_high = 0;
    ram = calloc(1, RAM);
    g_net = 1;
    g_net_virtio = g_virtio;
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&bn_mtx, &ma);
    LOCK();
    legacy_devices_register();
    machine_reset();
    UNLOCK();
    if (g_virtio) {
        v_setup();
        for (size_t i = 0; i < sizeof g_pattern; i++) g_pattern[i] = (uint8_t)(i * 13 + (i >> 8));
        bn_exits = 0; bn_vmm_ns = 0;
        return;
    }
    PciFn *f = e1k.fn;
    f->cfg[0x04] |= 7;
    uint8_t *m = f->cfg + f->msi_cap;
    m[4] = 0x00; m[5] = 0x00; m[6] = 0xE0; m[7] = 0xFE; m[12] = 0x41; m[2] |= 1;   /* MSI on, vector 41h */
    f->cfg_written(f);
    bar0 = pci_bar_addr(f, 0);
    for (uint32_t i = 0; i < NDESC; i++) {
        uint8_t *d = gpa_ptr(RXR + (uint64_t)i * 16, 16);
        uint64_t a = RXBUF + (uint64_t)i * 2048;
        memcpy(d, &a, 8);
    }
    wr(E1K_RDBAL, RXR); wr(E1K_RDBAH, 0); wr(E1K_RDLEN, NDESC * 16); wr(E1K_RDH, 0); wr(E1K_RDT, NDESC - 1);
    wr(E1K_TDBAL, TXR); wr(E1K_TDBAH, 0); wr(E1K_TDLEN, NDESC * 16); wr(E1K_TDH, 0); wr(E1K_TDT, 0);
    wr(E1K_RCTL, 0x04008002u);   /* enable, broadcast, strip CRC, 2 KB buffers */
    wr(E1K_TCTL, 0x0103F0FAu);
    wr(E1K_IMS, E1K_ICR_TXDW | E1K_ICR_LSC | E1K_ICR_RXT0 | E1K_ICR_RXDMT0 | E1K_ICR_RXO);
    for (size_t i = 0; i < sizeof g_pattern; i++) g_pattern[i] = (uint8_t)(i * 13 + (i >> 8));
    bn_exits = 0; bn_vmm_ns = 0;
}

static uint16_t v_tx_last_kick;
static void kick_tx(void)
{
    if (g_virtio) { v_kick(1, v_tx_last_kick, v_tx_avail); v_tx_last_kick = v_tx_avail; return; }
    wr(E1K_TDT, tx_tail % NDESC);
}

/* The guest's interrupt service: ICR, transmit completions, received frames. */
static unsigned long seen_msis;
static int service(int *got_data)
{
    *got_data = 0;
    if (bn_msis == seen_msis) return 0;
    seen_msis = bn_msis;
    if (g_virtio) {
        v_tx_reap();
        *vq16(VQ_TX_AVAIL + 4 + 2ull * NDESC) = v_tx_used_seen;
        v_rx_process(got_data);
        return 1;
    }
    (void)rd(E1K_ICR);
    int n = rx_process(got_data);
    if (n) rx_return();
    tx_reap();
    return 1;
}

static void connect_guest(void)
{
    g_snd_nxt = g_snd_una = 1000;
    send_ctl(0x02);
    kick_tx();
    uint64_t end = host_ns() + 5000000000ull;
    while (!g_established) {
        int gd;
        poll_vmm();
        service(&gd);
        if (host_ns() > end) die("no SYN-ACK");
    }
    send_ctl(0x10);
    kick_tx();
}

static void report(const char *what, uint64_t bytes, uint64_t ns)
{
    double mb = (double)bytes / 1048576.0;
    printf("%-26s %8.1f MB/s  vmm %6.0f us/MB (host send on the vCPU %5.0f, lock wait %5.0f)  per MB: exits %6.1f  irqs %6.1f  frames in %6.1f  out %6.1f  send() %6.1f  recv() %6.1f\n",
           what, mb / ((double)ns / 1e9), (double)bn_vmm_ns / 1e3 / mb, (double)bn_vcpu_send_ns / 1e3 / mb, (double)bn_lock_wait_ns / 1e3 / mb, bn_exits / mb, bn_msis / mb,
           (g_virtio ? vn.rx_frames : e1k.rx_frames) / mb, (g_virtio ? vn.tx_frames : e1k.tx_frames) / mb, bn_sends / mb, bn_recvs / mb);
}
static void counters_zero(void)
{
    int gd;
    service(&gd);   /* nothing left pending from the handshake */
    bn_exits = 0; bn_vmm_ns = 0; bn_vcpu_send_ns = 0; bn_lock_wait_ns = 0; bn_msis = seen_msis = 0; bn_sends = bn_recvs = 0;
    e1k.rx_frames = e1k.tx_frames = 0;
    vn.rx_frames = vn.tx_frames = 0;
}

static void run_upload(void)
{
    pthread_t th;
    pthread_create(&th, NULL, sink_thread, NULL);
    connect_guest();
    counters_zero();
    uint64_t t0 = host_ns(), end = t0 + 20000000000ull, sent = 0;
    while (bn_sunk < bn_total) {
        int queued = 0, gd;
        while (sent < bn_total) {
            uint32_t inflight = g_snd_nxt - g_snd_una;
            uint32_t room = g_wnd > inflight ? g_wnd - inflight : 0;
            uint64_t want = bn_total - sent;
            uint32_t n = room < g_seg ? room : g_seg;
            if (n > want) n = (uint32_t)want;
            if (!g_tso && n > 1460) n = 1460;
            if (n < 1460 && n < want) break;     /* wait for a fuller window, as senders do */
            uint32_t k = send_data(n);
            if (!k) break;
            sent += k; queued = 1;
            if (g_perpkt) { kick_tx(); queued = 0; int gd2; service(&gd2); }   /* as Windows does: TDT per packet */
        }
        if (queued) kick_tx();
        if (!service(&gd) && !queued) idle_vmm();
        if (host_ns() > end) {
#ifdef NU_SEND_MAX   /* (a NAT with the sender thread) */
            LOCK();
            NU_FOR_TCP(c) if (c->used)
                fprintf(stderr, "nat: rx.n %u cap %u, busy %d full %d queued %d err %d, told %u, window now %u, rcv_nxt %u, guest_fin %d\n",
                        c->rx.n, c->rx.cap, c->sbusy, c->sblocked, c->sq.on, c->serr, c->wnd_told, nu_wnd(c), c->rcv_nxt, c->guest_fin);
            fprintf(stderr, "sender idle %d, queue %p; guest snd_una %u snd_nxt %u wnd %u, tx free %u\n",
                    nu.sidle, (void *)nu.sq.head, g_snd_una, g_snd_nxt, g_wnd, g_virtio ? v_tx_free() : tx_free());
            UNLOCK();
#endif
            die("upload stalled: %llu of %llu bytes", (unsigned long long)bn_sunk, (unsigned long long)bn_total);
        }
    }
    uint64_t ns = host_ns() - t0;
    report(g_tso ? "upload (TSO)" : "upload (1460-byte frames)", bn_total, ns);
    bn_stop = 1;
    pthread_cancel(th);
}

static void run_download(void)
{
    pthread_t th;
    pthread_create(&th, NULL, source_thread, NULL);
    connect_guest();
    counters_zero();
    uint64_t t0 = host_ns(), end = t0 + 60000000000ull;
    while (g_rcvd < bn_total) {
        int gd;
        if (service(&gd)) {
            if (gd) { send_ctl(0x10); kick_tx(); }   /* one ACK per interrupt (GRO / delayed ACK) */
        } else idle_vmm();
        if (host_ns() > end) die("download stalled: %llu of %llu bytes", (unsigned long long)g_rcvd, (unsigned long long)bn_total);
    }
    uint64_t ns = host_ns() - t0;
    report("download", bn_total, ns);
    bn_stop = 1;
    pthread_cancel(th);
}

int main(int argc, char **argv)
{
    int up = 1, down = 1;
    uint64_t mb = 256;
    debug_load();   /* VSLOP_DEBUG=net prints the counters once a second */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-mb") && i + 1 < argc) mb = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-notso")) g_tso = 0;
        else if (!strcmp(argv[i], "-up")) down = 0;
        else if (!strcmp(argv[i], "-down")) up = 0;
        else if (!strcmp(argv[i], "-wnd") && i + 1 < argc) g_my_wnd = (uint32_t)strtoul(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "-rate") && i + 1 < argc) bn_rate = strtod(argv[++i], NULL);
        else if (!strcmp(argv[i], "-perpkt")) g_perpkt = 1;
        else if (!strcmp(argv[i], "-virtio")) g_virtio = 1;
        else if (!strcmp(argv[i], "-seg") && i + 1 < argc) { g_seg = (uint32_t)strtoul(argv[++i], NULL, 10); if (g_seg < 1460 || g_seg > 64000) g_seg = 64000; }
        else { fprintf(stderr, "usage: %s [-virtio] [-mb N] [-notso] [-seg BYTES] [-perpkt] [-up|-down] [-wnd BYTES] [-rate MB/s]\n", argv[0]); return 2; }
    }
    bn_total = mb << 20;
    bn_lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = sin_of(0x7F000001u, 0);
    socklen_t al = sizeof a;
    if (bind(bn_lfd, (struct sockaddr *)&a, sizeof a) || listen(bn_lfd, 4) || getsockname(bn_lfd, (struct sockaddr *)&a, &al))
        die("listen: %s", strerror(errno));
    bn_port = ntohs(a.sin_port);
    bn_vcpu = pthread_self();
    /* each direction on a fresh machine and connection: run them in separate
     * processes. setup() comes after fork(): it starts the NAT's sender
     * thread, and a thread does not survive fork() (the upload's child had
     * none and stalled). Before pin(): the sender should not share the
     * vCPU's core. */
    if (up && down) {
        fflush(stdout);
        pid_t p = fork();
        if (p == 0) { setup(); pin(1); run_upload(); fflush(stdout); _exit(0); }
        int st; waitpid(p, &st, 0);
        g_sport++;
        setup(); pin(1);
        run_download();
    } else {
        setup(); pin(1);
        if (up) run_upload(); else run_download();
    }
    return 0;
}
