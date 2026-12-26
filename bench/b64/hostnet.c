/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * hostnet.c - vslbench-host's network part (protocol: netproto.h):
 *
 *   vslbench-host -net-server [PORT] [-bind ADDR -allow NET/BITS]
 *       the peer of the benchmark OS's network tests: UDP echo, sink and
 *       blast on PORT (default 5201), until Ctrl+C. Listens on 127.0.0.1
 *       unless -bind names another address; then -allow must say which
 *       senders it serves (VMware: the VMnet8 subnet), others are ignored.
 *
 *   net_host_tests()   (part of the normal host run) the same UDP tests
 *       over 127.0.0.1 against a server thread in this process: the
 *       baseline a VM's numbers compare to.
 *
 * Every datagram is checked (np_op()) before anything is read from it.
 * Only HELLO is answered without the cookie, with no more bytes than it
 * had; BLAST, the one request answered with more data than it carried,
 * needs the cookie that went to the sender's address.
 */
#define _CRT_RAND_S
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define sock_close closesocket
typedef int socklen_t;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define sock_close close
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bench64.h"
#include "netproto.h"

int net_server_main(int argc, char **argv);
void net_host_tests(void);

static int sock_start(void)
{
#ifdef _WIN32
    WSADATA w;
    return WSAStartup(MAKEWORD(2, 2), &w) ? -1 : 0;
#else
    return 0;
#endif
}

static void sock_timeout(sock_t s, int ms)
{
#ifdef _WIN32
    DWORD t = (DWORD)ms;
#else
    struct timeval t = { ms / 1000, (ms % 1000) * 1000 };
#endif
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&t, sizeof t);
}

static void sock_bufs(sock_t s)
{
    int v = 4 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&v, sizeof v);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&v, sizeof v);
}

static int rnd64(uint64_t *r)
{
#ifdef _WIN32
    unsigned a, b;
    if (rand_s(&a) || rand_s(&b)) return -1;
    *r = (uint64_t)a << 32 | b;
    return 0;
#else
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f) return -1;
    size_t n = fread(r, sizeof *r, 1, f);
    fclose(f);
    return n == 1 ? 0 : -1;
#endif
}

/* ------------------------------------------------------------ the server */

#define NPEER 16
struct peer {
    uint32_t addr; uint16_t port; uint64_t cookie, last;
    uint32_t sink_sess; uint64_t pkts, bytes;
    uint32_t blast_sess, blast_seq;
};
struct server {
    sock_t s;
    uint32_t net, mask;             /* who is served (mask 0: everyone, for 127.0.0.1) */
    int quiet;
    volatile int stop;
    struct peer peer[NPEER];
    uint64_t tick;
};

static struct peer *peer_find(struct server *v, uint32_t a, uint16_t p)
{
    for (int i = 0; i < NPEER; i++)
        if (v->peer[i].cookie && v->peer[i].addr == a && v->peer[i].port == p) return &v->peer[i];
    return NULL;
}

static void addr_text(char *o, size_t n, uint32_t a, uint16_t p)
{
    snprintf(o, n, "%u.%u.%u.%u:%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255, p);
}

static void blast(struct server *v, struct peer *pe, const struct sockaddr_in *to, const uint8_t *req)
{
    uint32_t size = np_get32(req + 24), ms = np_get32(req + 28);
    if (size < NP_MIN) size = NP_MIN;
    if (size > NP_MAX) size = NP_MAX;
    if (ms > NP_BLAST_MS_MAX) ms = NP_BLAST_MS_MAX;
    static uint8_t b[NP_MAX];
    memset(b, 0, size);
    np_hdr(b, NP_BLAST_DATA, np_get32(req + 8), 0, pe->cookie);
    uint64_t n = 0, end = bp_ns() + (uint64_t)ms * 1000000;
    while (bp_ns() < end) {
        np_put32(b + 12, (uint32_t)n);
        if (sendto(v->s, (const char *)b, (int)size, 0, (const struct sockaddr *)to, sizeof *to) == (int)size) n++;
    }
    memset(b, 0, NP_MIN);
    np_hdr(b, NP_BLAST_END, np_get32(req + 8), 0, pe->cookie);
    np_put64(b + 32, n); np_put64(b + 40, n * size);
    for (int i = 0; i < 3; i++) sendto(v->s, (const char *)b, NP_MIN, 0, (const struct sockaddr *)to, sizeof *to);
    if (!v->quiet) {
        char t[32];
        addr_text(t, sizeof t, pe->addr, pe->port);
        printf("%s: sent %llu datagrams of %u bytes in %u ms\n", t, (unsigned long long)n, size, ms);
        fflush(stdout);
    }
}

static void serve(struct server *v, uint8_t *b, int n, const struct sockaddr_in *from)
{
    int op = np_op(b, n > 0 ? (uint32_t)n : 0);
    uint32_t a = ntohl(from->sin_addr.s_addr);
    uint16_t port = ntohs(from->sin_port);
    if (!op || (v->mask && (a & v->mask) != v->net)) return;
    uint32_t sess = np_get32(b + 8);
    char t[32];
    if (op == NP_HELLO) {
        struct peer *pe = peer_find(v, a, port);
        if (!pe) {                                   /* a new one replaces the oldest */
            pe = &v->peer[0];
            for (int i = 1; i < NPEER; i++) if (v->peer[i].last < pe->last) pe = &v->peer[i];
            memset(pe, 0, sizeof *pe);
            if (rnd64(&pe->cookie) || !pe->cookie) return;
            pe->addr = a; pe->port = port;
            if (!v->quiet) { addr_text(t, sizeof t, a, port); printf("%s: hello\n", t); fflush(stdout); }
        }
        pe->last = ++v->tick;
        b[4] = NP_HELLO_OK;
        np_put64(b + 16, pe->cookie);
        sendto(v->s, (const char *)b, n, 0, (const struct sockaddr *)from, sizeof *from);
        return;
    }
    struct peer *pe = peer_find(v, a, port);
    if (!pe || np_get64(b + 16) != pe->cookie) return;
    pe->last = ++v->tick;
    switch (op) {
    case NP_ECHO:
        b[4] = NP_ECHO_R;
        sendto(v->s, (const char *)b, n, 0, (const struct sockaddr *)from, sizeof *from);
        break;
    case NP_SINK:
        if (sess != pe->sink_sess) { pe->sink_sess = sess; pe->pkts = pe->bytes = 0; }
        pe->pkts++; pe->bytes += (uint64_t)n;
        break;
    case NP_SINK_END: {
        uint64_t p = sess == pe->sink_sess ? pe->pkts : 0, by = sess == pe->sink_sess ? pe->bytes : 0;
        memset(b, 0, NP_MIN);
        np_hdr(b, NP_SINK_REPORT, sess, 0, pe->cookie);
        np_put64(b + 32, p); np_put64(b + 40, by);
        sendto(v->s, (const char *)b, NP_MIN, 0, (const struct sockaddr *)from, sizeof *from);
        if (!v->quiet && p) {
            addr_text(t, sizeof t, a, port);
            printf("%s: received %llu datagrams, %llu bytes\n", t, (unsigned long long)p, (unsigned long long)by);
            fflush(stdout);
        }
        break;
    }
    case NP_BLAST:
        if (sess == pe->blast_sess && np_get32(b + 12) == pe->blast_seq) break;   /* a repeat */
        pe->blast_sess = sess; pe->blast_seq = np_get32(b + 12);
        blast(v, pe, from, b);
        break;
    }
}

static void server_loop(struct server *v)
{
    static uint8_t b[2048];
    while (!v->stop) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int n = (int)recvfrom(v->s, (char *)b, sizeof b, 0, (struct sockaddr *)&from, &fl);
        if (n <= 0 || fl < (socklen_t)sizeof from || from.sin_family != AF_INET) continue;
        serve(v, b, n, &from);
    }
}

/* a UDP socket bound to addr:port (host order); port 0: any */
static sock_t udp_bind(uint32_t addr, uint16_t port)
{
    sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s == BAD_SOCK) return BAD_SOCK;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(addr);
    sa.sin_port = htons(port);
    if (bind(s, (struct sockaddr *)&sa, sizeof sa)) { sock_close(s); return BAD_SOCK; }
    sock_bufs(s);
    return s;
}

static int parse_ip(const char *s, uint32_t *a)
{
    unsigned x[4];
    char c;
    if (sscanf(s, "%u.%u.%u.%u%c", &x[0], &x[1], &x[2], &x[3], &c) != 4) return -1;
    for (int i = 0; i < 4; i++) if (x[i] > 255) return -1;
    *a = x[0] << 24 | x[1] << 16 | x[2] << 8 | x[3];
    return 0;
}

int net_server_main(int argc, char **argv)
{
    static struct server v;
    uint32_t bind_ip = 0x7F000001u, net = 0;
    int port = NP_PORT, bits = -1;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "-bind") && i + 1 < argc) {
            if (parse_ip(argv[++i], &bind_ip)) { fprintf(stderr, "-bind: an IPv4 address\n"); return 2; }
        } else if (!strcmp(argv[i], "-allow") && i + 1 < argc) {
            char ip[32];
            const char *sl = strchr(argv[++i], '/');
            if (!sl || sl - argv[i] >= (int)sizeof ip || (bits = atoi(sl + 1)) < 8 || bits > 32) {
                fprintf(stderr, "-allow: NET/BITS, BITS 8 to 32, e.g. 192.168.80.0/24\n"); return 2;
            }
            memcpy(ip, argv[i], (size_t)(sl - argv[i])); ip[sl - argv[i]] = 0;
            if (parse_ip(ip, &net)) { fprintf(stderr, "-allow: NET/BITS\n"); return 2; }
        } else if (!strcmp(argv[i], "-q")) {
            v.quiet = 1;
        } else if (argv[i][0] != '-' && (port = atoi(argv[i])) >= 1 && port <= 65535) {
        } else {
            fprintf(stderr, "usage: vslbench-host -net-server [PORT] [-bind ADDR -allow NET/BITS] [-q]\n"
                            "UDP peer of vslbench64's network tests, port 5201 unless given.\n"
                            "Listens on 127.0.0.1 (vslop, QEMU and VirtualBox NAT reach it as 10.0.2.2);\n"
                            "-bind another address (VMware: the VMnet8 adapter's) needs -allow,\n"
                            "the senders it serves (VMware: the VMnet8 subnet, e.g. 192.168.80.0/24).\n");
            return 2;
        }
    }
    int loop = (bind_ip >> 24) == 127;
    if (!bind_ip) { fprintf(stderr, "-bind: name one address, not 0.0.0.0\n"); return 2; }
    if (!loop && bits < 0) { fprintf(stderr, "-bind %s needs -allow NET/BITS: who may use the server\n", "ADDR"); return 2; }
    if (bits >= 0) { v.mask = bits == 32 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> bits); v.net = net & v.mask; }
    if (sock_start()) { fprintf(stderr, "vslbench-host: no sockets\n"); return 1; }
    v.s = udp_bind(bind_ip, (uint16_t)port);
    if (v.s == BAD_SOCK) {
        char t[32];
        addr_text(t, sizeof t, bind_ip, (uint16_t)port);
        fprintf(stderr, "vslbench-host: cannot listen on %s (in use, or not this computer's address)\n", t);
        return 1;
    }
    sock_timeout(v.s, 500);
    char t[32];
    addr_text(t, sizeof t, bind_ip, (uint16_t)port);
    printf("vslbench-host: network test server on %s (UDP)%s; Ctrl+C stops it\n", t,
           loop ? ", for VMs whose NAT forwards to this computer's 127.0.0.1" : "");
    fflush(stdout);
    server_loop(&v);
    return 0;
}

/* ------------------------------------------------------------ the loopback baseline */

static struct server lsrv;
static sock_t cs = BAD_SOCK;
static uint64_t lcookie;
static uint8_t cb[2048];

#ifdef _WIN32
static DWORD WINAPI srv_thread(LPVOID a) { server_loop(a); return 0; }
#else
static void *srv_thread(void *a) { server_loop(a); return NULL; }
#endif

/* the next datagram of op for session within ms, its length (0: none) */
static int c_wait(int op, uint32_t sess, int ms)
{
    uint64_t end = bp_ns() + (uint64_t)ms * 1000000;
    while (bp_ns() < end) {
        int n = (int)recv(cs, (char *)cb, sizeof cb, 0);
        if (n > 0 && np_op(cb, (uint32_t)n) == op && np_get32(cb + 8) == sess) return n;
    }
    return 0;
}

static int c_send(int op, uint32_t sess, uint32_t seq, uint32_t size)
{
    memset(cb, 0, size);
    np_hdr(cb, op, sess, seq, lcookie);
    return send(cs, (const char *)cb, (int)size, 0) == (int)size ? 0 : -1;
}

static double na(const char *w) { snprintf(b_note, sizeof b_note, "%s", w); return B_NAV; }

static double h_rtt(const btest *t)
{
    (void)t;
    uint32_t sess = (uint32_t)bp_ns(), seq = 0;
    uint64_t end = bp_ns() + (uint64_t)(b_seconds * 1e9), ok = 0;
    double sum = 0;
    while (bp_ns() < end) {
        uint64_t t0 = bp_ns();
        if (c_send(NP_ECHO, sess, ++seq, NP_MIN)) continue;
        for (;;) {
            int n = c_wait(NP_ECHO_R, sess, 200);
            if (!n) break;
            if (np_get32(cb + 12) == seq) { sum += (double)(bp_ns() - t0); ok++; break; }
        }
    }
    return ok ? sum / (double)ok / 1000 : na("no reply");
}

static double h_tx(uint32_t size, int mbps)
{
    uint32_t sess = (uint32_t)bp_ns() ^ size, seq = 0;
    memset(cb, 0, size);
    np_hdr(cb, NP_SINK, sess, 0, lcookie);
    uint64_t t0 = bp_ns(), end = t0 + (uint64_t)(b_seconds * 1e9);
    while (bp_ns() < end) {
        np_put32(cb + 12, ++seq);
        send(cs, (const char *)cb, (int)size, 0);
    }
    double s = (double)(bp_ns() - t0) / 1e9;
    for (int i = 0; i < 5; i++) {
        c_send(NP_SINK_END, sess, seq, NP_MIN);
        if (c_wait(NP_SINK_REPORT, sess, 300)) {
            uint64_t p = np_get64(cb + 32), by = np_get64(cb + 40);
            return mbps ? (double)by * 8 / s / 1e6 : (double)p / s;
        }
    }
    return na("no report");
}
static double h_tx_pps(const btest *t) { (void)t; return h_tx(NP_MIN, 0); }
static double h_tx_mbps(const btest *t) { (void)t; return h_tx(1400, 1); }

static double h_rx(const btest *t)
{
    (void)t;
    uint32_t sess = (uint32_t)bp_ns(), ms = (uint32_t)(b_seconds * 1000);
    if (ms > NP_BLAST_MS_MAX) ms = NP_BLAST_MS_MAX;
    memset(cb, 0, NP_MIN);
    np_hdr(cb, NP_BLAST, sess, 1, lcookie);
    np_put32(cb + 24, 1400); np_put32(cb + 28, ms);
    if (send(cs, (const char *)cb, NP_MIN, 0) != NP_MIN) return na("send failed");
    uint64_t first = 0, last = 0, pk = 0, by = 0, firstlen = 0, end = bp_ns() + (uint64_t)(ms + 1000) * 1000000;
    while (bp_ns() < end) {
        int n = (int)recv(cs, (char *)cb, sizeof cb, 0);
        if (n <= 0 || np_get32(cb + 8) != sess) continue;
        int op = np_op(cb, (uint32_t)n);
        if (op == NP_BLAST_END) break;
        if (op != NP_BLAST_DATA) continue;
        last = bp_ns();
        if (!pk) { first = last; firstlen = (uint64_t)n; }
        pk++; by += (uint64_t)n;
    }
    if (pk < 2 || last <= first) return na("no data");
    return (double)(by - firstlen) * 8 / ((double)(last - first) / 1e9) / 1e6;
}

static double h_na(const btest *t) { return na(t->arg ? "guest only" : "host: no gateway"); }

void net_host_tests(void)
{
    static const btest list[] = {
        { "net_ping_gw",     "us",     h_na, 0, 0 },
        { "net_udp_rtt",     "us",     h_rtt, 0, 0 },
        { "net_udp_tx_pps",  "pkt/s",  h_tx_pps, 0, 0 },
        { "net_udp_tx_mbps", "Mbit/s", h_tx_mbps, 0, 0 },
        { "net_udp_rx_mbps", "Mbit/s", h_rx, 0, 0 },
        { "net_doorbell",    "ns",     h_na, 1, 0 },
    };
    const char *why = NULL;
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    if (sock_start()) why = "no sockets";
    else if ((lsrv.s = udp_bind(0x7F000001u, 0)) == BAD_SOCK || (cs = udp_bind(0x7F000001u, 0)) == BAD_SOCK ||
             getsockname(lsrv.s, (struct sockaddr *)&sa, &sl))
        why = "no loopback socket";
    else if (connect(cs, (struct sockaddr *)&sa, sizeof sa))
        why = "loopback connect failed";
    if (!why) {
        lsrv.quiet = 1;
        sock_timeout(lsrv.s, 100);
        sock_timeout(cs, 50);
#ifdef _WIN32
        HANDLE th = CreateThread(NULL, 0, srv_thread, &lsrv, 0, NULL);
        if (!th) why = "no thread";
#else
        pthread_t th;
        if (pthread_create(&th, NULL, srv_thread, &lsrv)) why = "no thread";
#endif
        if (!why) {
            uint32_t sess = (uint32_t)bp_ns();
            c_send(NP_HELLO, sess, 0, NP_MIN);
            if (c_wait(NP_HELLO_OK, sess, 1000)) lcookie = np_get64(cb + 16);
            else why = "loopback server did not answer";
            if (!why)
                for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) b_run(&list[i]);
            lsrv.stop = 1;
#ifdef _WIN32
            WaitForSingleObject(th, INFINITE);
            CloseHandle(th);
#else
            pthread_join(th, NULL);
#endif
            if (!why) { b_env("net_nic", "host loopback 127.0.0.1 (UDP sockets)"); return; }
        }
    }
    snprintf(b_note, sizeof b_note, "%s", why);
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) b_result(list[i].name, list[i].unit, B_NA, 0, why);
    b_env("net_nic", "none (%s)", why);
}
