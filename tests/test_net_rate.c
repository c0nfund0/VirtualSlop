// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_net_rate.c - bandwidth limits per card (src/net/net_rate.c, -net
 * ...,rate=, rate-in=, rate-out=) without a hypervisor: tests/test_net_rate.sh.
 *
 * Checked:
 *  - the token bucket on a clock of its own: the burst, debt from a
 *    frame bigger than the credit, the refill to the byte over many
 *    steps (no drift from the remainder), a clock going back, long
 *    gaps, the wait until the debt is paid, the extremes (64k, 100G);
 *  - the queue: order and contents across the ring's end, gso kept,
 *    the byte and frame limits, 0 and NR_FRAME_MAX + 1 refused;
 *  - the options: rate=/rate-in=/rate-out= in either order, the units,
 *    every bound (63999, 100G + 1, overflowing digits, junk) refused,
 *    also through -net/-nic (internal= takes them too), -net none;
 *  - a measured transfer through the real NAT (src/net/net_user.c,
 *    built here) and real UDP sockets on 127.0.0.1: two cards, card 0
 *    rate=4M, card 1 rate-in=8M,rate-out=2M, both directions at once at
 *    three times their rate for two seconds: each of the four rates
 *    at most 10% over its limit and at least 80% of it (a loaded machine
 *    polls late), so each card is limited on its own;
 *  - delay, not drop: a burst that fits the queue arrives whole, in
 *    order, and takes as long as the rate says; a reset empties it.
 * The frames the NAT hands its card are caught (NET_CARD_DELIVER).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t tr_mtx;
void plat_lock(void) { pthread_mutex_lock(&tr_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&tr_mtx); }

/* the card: what the NAT gives it, counted per card */
static uint64_t tr_in_bytes[4], tr_in_frames[4];
static int tr_space = 1;
static int tr_deliver(const uint8_t *f, uint32_t n);
#define NET_CARD_DELIVER(f, n) tr_deliver((f), (n))
#define NET_CARD_SPACE(k)      ((void)(k), tr_space)
#include "core/vslop_core.h"   /* -Isrc; linked with the machine but net_user.c and src/host/host_posix.c */
#include "net/net_user.c"
#include "net/net_rate.h"
#include "host/host_posix.c"   /* threads, events, random, the address checks */
static int tr_deliver(const uint8_t *f, uint32_t n) { (void)f; if (!tr_space) return 0; tr_in_bytes[net_cur] += n; tr_in_frames[net_cur]++; return 1; }

const int snap_plat_here = SNAP_PLAT_NONE;
void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "test_net_rate: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
void kick(void) { }
uint64_t host_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
void host_time(HostTime *t) { HostTime h = { 2026, 12, 23, 3, 12, 0, 0 }; *t = h; }
void host_sleep_ms(uint32_t ms) { usleep(ms * 1000u); }
int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; (void)ro; return 0; }
uint64_t host_size(HostFile f) { (void)f; return 0; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
void host_close(HostFile f) { (void)f; }
int host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx) { (void)dir; (void)fn; (void)ctx; return -1; }
int host_path_exists(const char *path) { struct stat st; return lstat(path, &st) == 0; }
#include "stub_host_disk.h"
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx) { (void)cb; (void)ctx; (void)path; (void)v; (void)nv; return 1; }
static Regs tr_regs;
void vm_create(void) { g_apic = 1; }
void vm_destroy(void) { }
int cpu_state_get(int cpu, struct CpuState *s) { (void)cpu; (void)s; return 0; }
int cpu_state_set(int cpu, const struct CpuState *s) { (void)cpu; (void)s; return 0; }
void hv_msi(uint64_t addr, uint32_t data) { (void)addr; (void)data; }
void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; (void)addr; (void)data; }
void regs_get(struct Regs *r) { *r = tr_regs; }
void regs_set(const struct Regs *r) { tr_regs = *r; }
int hv_intr_ready(void) { return 1; }
void hv_intr_inject(uint8_t vec) { (void)vec; }
void hv_intr_window(void) { }
void cpu_enter_pm32(uint32_t eip, uint32_t esi, uint32_t gdt_base, uint16_t gdt_limit) { (void)eip; (void)esi; (void)gdt_base; (void)gdt_limit; }
void *host_ram_alloc(uint64_t size) { void *p = calloc(1, (size_t)size); if (!p) die("host_ram_alloc"); return p; }
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size) { (void)id; (void)host; (void)gpa; (void)size; return 1; }

/* real UDP sockets (as src/vslop_kvm.c has them); no TCP, no pings */
int host_net_init(void) { return 1; }
intptr_t host_tcp_connect(uint32_t ip, uint16_t port) { (void)ip; (void)port; return -1; }
static struct sockaddr_in sin_of(uint32_t ip, uint16_t port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = htons(port);
    return a;
}
intptr_t host_udp_open(void)
{
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    return s < 0 ? -1 : s;
}
#include "stub_host_net6.h"
int host_sock_send(intptr_t s, const void *p, int n) { (void)s; (void)p; (void)n; return -1; }
int host_sock_recv(intptr_t s, void *p, int n) { (void)s; (void)p; (void)n; return -2; }
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port)
{
    struct sockaddr_in a = sin_of(ip, port);
    ssize_t k = sendto((int)s, p, (size_t)n, 0, (struct sockaddr *)&a, sizeof a);
    return k < 0 ? -1 : (int)k;
}
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port)
{
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    ssize_t k = recvfrom((int)s, p, (size_t)n, 0, (struct sockaddr *)&a, &al);
    if (k < 0) return -1;
    *ip = ntohl(a.sin_addr.s_addr); *port = ntohs(a.sin_port);
    return (int)k;
}
void host_sock_shutdown(intptr_t s) { (void)s; }
void host_sock_close(intptr_t s) { close((int)s); }
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n)
{
    struct pollfd p[1024];
    if (n <= 0) return 0;
    if (n > 1024) n = 1024;
    for (int i = 0; i < n; i++) { p[i].fd = (int)s[i]; p[i].events = (short)((want[i] & 1 ? POLLIN : 0) | (want[i] & 2 ? POLLOUT : 0)); p[i].revents = 0; }
    int k = poll(p, (nfds_t)n, 0);
    for (int i = 0; i < n; i++)
        got[i] = (uint8_t)(k > 0 ? ((p[i].revents & POLLIN ? 1 : 0) | (p[i].revents & POLLOUT ? 2 : 0) | (p[i].revents & POLLERR ? 4 : 0)) : 0);
    return k < 0 ? 0 : k;
}
uint32_t host_dns_server(void) { return 0x7F000035u; }
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)ip; (void)icmp; (void)n; return -1; }
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
int host_ping_busy(void) { return 0; }

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ------------------------------------------------------------ the bucket */
static void test_bucket(void)
{
    NrBucket b;
    uint64_t t = 1000000000ull;
    nr_bucket_init(&b, 8000000ull, t);                 /* 8M: 1e6 bytes a second, burst 20 ms = 20000 */
    CHECK(b.bps == 1000000 && b.burst == 20000 && b.credit == 20000, "init: bps %llu burst %llu", (unsigned long long)b.bps, (unsigned long long)b.burst);
    CHECK(nr_bucket_ready(&b, t), "full bucket ready");
    nr_bucket_spend(&b, 65792);                        /* a TSO frame: in debt */
    CHECK(b.credit == 20000 - 65792 && !nr_bucket_ready(&b, t), "debt");
    CHECK(nr_bucket_wait_ns(&b) == 45792000ull, "wait %llu", (unsigned long long)nr_bucket_wait_ns(&b));
    CHECK(!nr_bucket_ready(&b, t + 45791000ull), "still in debt a microsecond before");
    CHECK(nr_bucket_ready(&b, t + 45792000ull) && b.credit == 0, "paid exactly: credit %lld", (long long)b.credit);
    /* refill in odd steps: no byte lost to rounding over a second */
    t += 45792000ull;
    for (int i = 0; i < 1000; i++) { nr_bucket_spend(&b, 1000); nr_bucket_refill(&b, t += 999999ull); }
    CHECK(b.credit >= -1000 && b.credit <= 0, "1000 x (1000 bytes, 999.999 us): credit %lld", (long long)b.credit);
    nr_bucket_refill(&b, t - 5000000ull);              /* a clock read on another thread, a little behind */
    CHECK(b.t == t, "the clock going back changes nothing");
    nr_bucket_refill(&b, t + 3600000000000ull);        /* an hour later: full, not more */
    CHECK(b.credit == 20000, "after an hour: the burst, %lld", (long long)b.credit);
    /* the slowest: 64k = 8000 bytes a second; burst NR_BURST_MIN; a TSO frame takes ~6 s */
    nr_bucket_init(&b, NR_RATE_MIN, 0);
    CHECK(b.bps == 8000 && b.burst == NR_BURST_MIN, "64k: %llu %llu", (unsigned long long)b.bps, (unsigned long long)b.burst);
    nr_bucket_spend(&b, NR_FRAME_MAX);
    uint64_t w = nr_bucket_wait_ns(&b);
    CHECK(w == (uint64_t)(NR_FRAME_MAX - NR_BURST_MIN) * 125000ull, "64k wait %llu", (unsigned long long)w);
    CHECK(!nr_bucket_ready(&b, w - 1) && nr_bucket_ready(&b, w), "64k: ready exactly when paid");
    nr_bucket_spend(&b, NR_FRAME_MAX);
    CHECK(nr_bucket_ready(&b, w + 17000000000ull), "a long gap pays a debt of many seconds");
    /* the fastest: no overflow in the refill */
    nr_bucket_init(&b, NR_RATE_MAX, 0);
    nr_bucket_spend(&b, NR_FRAME_MAX);
    nr_bucket_refill(&b, 999999999ull);
    CHECK(b.credit == (int64_t)b.burst, "100G: full after a second");
    nr_bucket_spend(&b, (uint32_t)b.burst);
    nr_bucket_refill(&b, 999999999ull + 1000ull);   /* 1 us at 1.25e10 B/s: 12500 bytes */
    CHECK(b.credit == 12500, "100G: 1 us = 12500 bytes, %lld", (long long)b.credit);
    nr_bucket_init(&b, 0, 0);
    CHECK(nr_bucket_ready(&b, 5) && !nr_bucket_wait_ns(&b), "no limit: always ready");
}

/* -------------------------------------------------------------- the queue */
static void fill(uint8_t *f, uint32_t n, uint32_t seed) { for (uint32_t i = 0; i < n; i++) f[i] = (uint8_t)(seed * 131u + i * 7u); }
static void test_queue(void)
{
    static uint8_t f[NR_FRAME_MAX + 1], g[NR_FRAME_MAX];
    NrQueue q;
    memset(&q, 0, sizeof q);
    q.limit = 3000;   /* raised to NR_QUEUE_MIN: two longest frames always fit */
    fill(f, NR_FRAME_MAX, 1);
    CHECK(!nr_queue_push(&q, f, 0, 0) && !nr_queue_push(&q, f, NR_FRAME_MAX + 1, 0), "0 and NR_FRAME_MAX+1 refused");
    CHECK(nr_queue_push(&q, f, NR_FRAME_MAX, 7) && nr_queue_push(&q, f, NR_FRAME_MAX, 8), "two longest frames fit");
    CHECK(!nr_queue_push(&q, f, 100, 0), "full by bytes: refused");
    uint16_t gso = 0;
    CHECK(nr_queue_peek(&q, g, &gso) == NR_FRAME_MAX && gso == 7 && !memcmp(f, g, NR_FRAME_MAX), "first back whole, gso 7");
    nr_queue_pop(&q);
    /* now the ring wraps: odd lengths in and out, contents checked */
    uint32_t in = 0, out = 0, lens[64];
    for (int round = 0; round < 4000; round++) {
        uint32_t n = 14u + (uint32_t)(round * 7919) % 20000u;
        if (nr_queue_push(&q, (fill(f, n, (uint32_t)round + 2), f), n, (uint16_t)round)) lens[in++ % 64] = n | (uint32_t)round << 20;
        while (q.frames > 3 || (round & 1 && q.frames)) {
            uint32_t k = nr_queue_peek(&q, g, &gso);
            if (!out) {   /* the second longest frame from before */
                CHECK(k == NR_FRAME_MAX && gso == 8, "the second longest");
                nr_queue_pop(&q); out = 1; continue;
            }
            uint32_t want = lens[(out - 1) % 64], r = want >> 20;
            fill(f, want & 0xFFFFF, r + 2);
            if (k != (want & 0xFFFFF) || gso != (uint16_t)r || memcmp(f, g, k)) { CHECK(0, "round %d: frame %u wrong", round, out); return; }
            nr_queue_pop(&q); out++;
        }
    }
    CHECK(in > 3000, "most frames fitted (%u)", in);
    nr_queue_clear(&q);
    CHECK(!nr_queue_peek(&q, g, NULL), "cleared");
    for (uint32_t i = 0; i < NR_QUEUE_FRAMES + 5; i++) if (!nr_queue_push(&q, f, 14, 0)) { CHECK(i == NR_QUEUE_FRAMES, "frame cap at %u", i); break; }
    free(q.p);
    CHECK(nr_queue_bytes(0) == NR_QUEUE_MIN && nr_queue_bytes(80000000ull) == 2000000u && nr_queue_bytes(NR_RATE_MAX) == NR_QUEUE_MAX, "queue sizes");
}

/* ------------------------------------------------------------ the options */
static void test_options(void)
{
    char err[300];
    uint64_t in = 0, out = 0;
    CHECK(nr_parse_opt("rate=10M", 8, &in, &out, err, sizeof err) == 1 && in == 10000000 && out == 10000000, "rate=10M");
    in = out = 0;
    CHECK(nr_parse_opt("rate-in=2M", 10, &in, &out, err, sizeof err) == 1 && nr_parse_opt("rate=500k", 9, &in, &out, err, sizeof err) == 1 &&
          in == 2000000 && out == 500000, "rate-in= before rate=");
    in = out = 0;
    CHECK(nr_parse_opt("rate=1G", 7, &in, &out, err, sizeof err) == 1 && nr_parse_opt("rate-out=64000", 14, &in, &out, err, sizeof err) == 1 &&
          in == 1000000000 && out == 64000, "rate-out= after rate=");
    CHECK(nr_parse_opt("model=virtio", 12, &in, &out, err, sizeof err) == 0, "not ours");
    static const char *bad[] = { "rate=", "rate=0", "rate=63999", "rate=63k", "rate=100000000001", "rate=101G", "rate=10X", "rate=1M5",
                                 "rate=-1M", "rate=99999999999999999999999", "rate=18446744073709551617", "rate-in=M", "rate-out=1MM", "rate= 1M" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        in = out = 0;
        CHECK(nr_parse_opt(bad[i], strlen(bad[i]), &in, &out, err, sizeof err) == -1 && !in && !out && strstr(err, "64k to 100G"), "%s refused", bad[i]);
    }
    in = out = 0;
    CHECK(nr_parse_opt("rate=64k", 8, &in, &out, err, sizeof err) == 1 && in == 64000, "64k");
    CHECK(nr_parse_opt("rate-in=100G", 12, &in, &out, err, sizeof err) == 1 && in == 100000000000ull, "100G");
    char t[24];
    nr_format(10000000, t, sizeof t); CHECK(!strcmp(t, "10M"), "format %s", t);
    nr_format(1500000, t, sizeof t); CHECK(!strcmp(t, "1500k"), "format %s", t);
    nr_format(64001, t, sizeof t); CHECK(!strcmp(t, "64001"), "format %s", t);
    /* through -net / -nic */
    NetCard c;
    CHECK(net_parse_card("user,host,rate=4M,model=e1000e", 1, &c, err, sizeof err) && nr_get(1, NR_IN) == 4000000 && nr_get(1, NR_OUT) == 4000000 && !c.virtio,
          "-nic user,...,rate=4M");
    CHECK(net_parse_card("internal=lab,rate-out=1M", 2, &c, err, sizeof err) && nr_get(2, NR_OUT) == 1000000 && !nr_get(2, NR_IN), "internal= takes rate-out=");
    CHECK(!net_parse_card("user,rate=7", 3, &c, err, sizeof err) && strstr(err, "rate=7"), "-nic user,rate=7 refused: %s", err);
    CHECK(net_parse_card("user", 1, &c, err, sizeof err) && !nr_limited(1, NR_IN) && !nr_limited(1, NR_OUT), "a card without rate= has none");
    inet_set(2, NULL, 0, NULL, 0);
    nr_set(2, 0, 0);
    CHECK(net_option("user,rate=3M") && nr_get(0, NR_IN) == 3000000, "-net user,rate=3M");
    CHECK(net_option("none") && !nr_limited(0, NR_IN), "-net none: no limit");
}

/* ------------------------------------------------- the measured transfer */
#define PAY 1400u
#define FRAME (42u + PAY)
static int host_sock[2];
static uint16_t host_port[2];
static uint8_t guest_mac[2][6] = { { 0x52, 0x54, 0, 0x12, 0x34, 0x56 }, { 0x52, 0x54, 0, 0x12, 0x34, 0x57 } };
/* a UDP datagram from the guest of card i to its gateway, port host_port[i] */
static void guest_send(int i, uint32_t seq)
{
    static uint8_t f[FRAME];
    uint32_t net = 0x0A000200u + ((uint32_t)i << 8);
    memcpy(f, nu_mac, 6); memcpy(f + 6, guest_mac[i], 6); f[12] = 8; f[13] = 0;
    uint8_t *ip = f + 14;
    memset(ip, 0, 20);
    ip[0] = 0x45; nu_put16(ip + 2, 28 + PAY); ip[8] = 64; ip[9] = 17;
    nu_put32(ip + 12, net | 15u); nu_put32(ip + 16, net | 2u);
    uint8_t *u = ip + 20;
    nu_put16(u, (uint16_t)(5000 + i)); nu_put16(u + 2, host_port[i]); nu_put16(u + 4, 8 + PAY); u[6] = u[7] = 0;
    memset(u + 8, (int)(seq & 0xFF), PAY);
    nu_put32(u + 8, seq);
    LOCK();
    net_select(i);
    net_backend_tx(f, FRAME);
    net_backend_flush();
    net_select(0);
    UNLOCK();
}
static void poll_nat(void) { LOCK(); net_poll(); UNLOCK(); }

/* a host socket per card; the NAT's socket for the guest's port, once seen */
static struct sockaddr_in nat_addr[2];
static int nat_known[2];
static uint64_t host_got[2];   /* payload bytes */
static uint32_t host_seq_next[2], host_order_bad[2];
static void host_drain(int i)
{
    uint8_t b[2048];
    struct sockaddr_in a;
    socklen_t al;
    for (;;) {
        al = sizeof a;
        ssize_t k = recvfrom(host_sock[i], b, sizeof b, 0, (struct sockaddr *)&a, &al);
        if (k < 0) return;
        if (!nat_known[i]) { nat_addr[i] = a; nat_known[i] = 1; }
        host_got[i] += (uint64_t)k;
        if (k >= 4) {
            uint32_t s = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
            if (s != host_seq_next[i]) host_order_bad[i]++;
            host_seq_next[i] = s + 1;
        }
    }
}
static void host_send(int i)
{
    static uint8_t b[PAY];
    if (!nat_known[i]) return;
    sendto(host_sock[i], b, PAY, 0, (struct sockaddr *)&nat_addr[i], sizeof nat_addr[i]);
}
static uint64_t now_ns(void) { return host_ns(); }

static void test_transfer(void)
{
    char err[300];
    NetCard c;
    /* card 0: rate=4M both ways; card 1: 8M in, 2M out */
    CHECK(net_option("user,host,rate=4M"), "-net");
    net_nextra = 0;
    CHECK(net_parse_card("user,host,rate-in=8M,rate-out=2M", 1, &c, err, sizeof err), "-nic: %s", err);
    net_cards[++net_nextra] = c;
    for (int i = 0; i < 2; i++) {
        host_sock[i] = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
        struct sockaddr_in a = sin_of(0x7F000001u, 0);
        socklen_t al = sizeof a;
        int big = 1 << 20;
        setsockopt(host_sock[i], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
        if (host_sock[i] < 0 || bind(host_sock[i], (struct sockaddr *)&a, sizeof a) || getsockname(host_sock[i], (struct sockaddr *)&a, &al)) die("host socket");
        host_port[i] = ntohs(a.sin_port);
    }
    LOCK();
    for (int i = 1; i >= 0; i--) { net_select(i); net_backend_reset(); }
    UNLOCK();
    /* first frames: the NAT learns the MACs and opens its sockets */
    uint32_t seq[2] = { 0, 0 };
    for (int i = 0; i < 2; i++) guest_send(i, seq[i]++);
    for (int k = 0; k < 200 && !(nat_known[0] && nat_known[1]); k++) { poll_nat(); host_drain(0); host_drain(1); usleep(1000); }
    CHECK(nat_known[0] && nat_known[1], "the NAT's sockets seen by the host");

    /* delay, not drop: 80 frames at once on card 0 (4M = 500 KB/s; they fit its queue) */
    usleep(50000);
    poll_nat();
    host_drain(0);
    uint64_t base = host_got[0];
    host_order_bad[0] = 0;
    uint64_t t0 = now_ns();
    for (int k = 0; k < 80; k++) guest_send(0, seq[0]++);
    uint64_t t_done = 0;
    while (now_ns() - t0 < 2000000000ull) {
        poll_nat(); host_drain(0);
        if (host_got[0] - base >= 80ull * PAY) { t_done = now_ns(); break; }
        usleep(200);
    }
    double took = (double)(t_done - t0) / 1e9, expect = (80.0 * FRAME - 16384.0) / 500000.0;
    CHECK(t_done && host_got[0] - base == 80ull * PAY && !host_order_bad[0], "80 frames: %llu of %u bytes, %u out of order",
          (unsigned long long)(host_got[0] - base), 80 * PAY, host_order_bad[0]);
    CHECK(took > expect * 0.85 && took < expect * 2.0, "80 frames took %.3f s, the rate says %.3f", took, expect);
    printf("burst: 80 frames in %.3f s (rate: %.3f)\n", took, expect);

    /* both cards, both ways, three times the rate offered, 2 s measured after 0.3 s */
    static const double rate_out[2] = { 4e6, 2e6 }, rate_in[2] = { 4e6, 8e6 };
    uint64_t start = now_ns(), m0 = start + 300000000ull, m1 = m0 + 2000000000ull;
    uint64_t got_out0[2] = { 0, 0 }, got_in0[2] = { 0, 0 };
    double sent_out[2] = { 0, 0 }, sent_in[2] = { 0, 0 };
    int measuring = 0;
    for (;;) {
        uint64_t t = now_ns();
        if (!measuring && t >= m0) {
            measuring = 1;
            for (int i = 0; i < 2; i++) { got_out0[i] = host_got[i]; got_in0[i] = tr_in_bytes[i]; }
        }
        if (t >= m1) break;
        double el = (double)(t - start) / 1e9;
        for (int i = 0; i < 2; i++) {
            while (sent_out[i] * FRAME * 8 < 3 * rate_out[i] * el) { guest_send(i, seq[i]++); sent_out[i]++; }
            while (sent_in[i] * (PAY + 42) * 8 < 3 * rate_in[i] * el) { host_send(i); sent_in[i]++; }
        }
        poll_nat();
        host_drain(0); host_drain(1);
        usleep(100);
    }
    for (int i = 0; i < 2; i++) {
        double out_bps = (double)(host_got[i] - got_out0[i]) / PAY * FRAME * 8 / 2.0;
        double in_bps = (double)(tr_in_bytes[i] - got_in0[i]) * 8 / 2.0;
        printf("card %d: out %.2f Mbit/s (limit %.0f), in %.2f Mbit/s (limit %.0f)\n", i, out_bps / 1e6, rate_out[i] / 1e6, in_bps / 1e6, rate_in[i] / 1e6);
        CHECK(out_bps > rate_out[i] * 0.8 && out_bps < rate_out[i] * 1.1, "card %d out: %.0f against %.0f", i, out_bps, rate_out[i]);
        CHECK(in_bps > rate_in[i] * 0.8 && in_bps < rate_in[i] * 1.1, "card %d in: %.0f against %.0f", i, in_bps, rate_in[i]);
    }
    char st[1024];
    LOCK(); nr_stat(st, sizeof st); UNLOCK();
    CHECK(strstr(st, "rate card 0: in 4M") && strstr(st, "rate card 1: in 8M") && strstr(st, "out 2M"), "stat: %s", st);
    printf("%s", st);
    /* a reset empties the queues */
    for (int k = 0; k < 40; k++) guest_send(1, seq[1]++);
    LOCK(); net_select(1); CHECK(!nr_clear(1, NR_OUT), "frames wait"); net_backend_reset();
    net_select(0); net_backend_reset(); net_select(1); CHECK(nr_clear(1, NR_OUT), "reset: queue empty, bucket full"); net_select(0); UNLOCK();
    CHECK(!nr_active(), "nothing waits after the reset");
    /* the card refuses: a passed frame's credit comes back, nothing is lost from the queue */
    tr_space = 0;
    LOCK();
    net_select(1);
    uint64_t before = tr_in_frames[1];
    uint8_t f[60] = { 0 };
    CHECK(!net_card_room(1), "no room: the NAT holds off");
    for (int k = 0; k < 2000; k++) net_card_receive(f, 60);   /* 120000 bytes refused: none of it spent */
    CHECK(tr_in_frames[1] == before && nr_clear(1, NR_IN), "refused by the card: the credit comes back");
    net_select(0);
    UNLOCK();
    tr_space = 1;
    close(host_sock[0]); close(host_sock[1]);
}

int main(void)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&tr_mtx, &ma);
    test_bucket();
    test_queue();
    test_options();
    test_transfer();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
