// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_nohost.c - where the NAT may lead (src/net/net_nohost.c: no host access
 * by default, `,host`, `,restrict=internet|hostonly|isolated`) and its host-socket limits
 * (src/net/net_user.c: TCP/UDP caps, the new-connection rate, connects in
 * progress, random ISNs), without a hypervisor:
 * the NAT (src/net/net_user.c) is handed guest frames - TCP SYNs, UDP datagrams,
 * ICMP echo requests - and a stub platform records what reaches the host's
 * sockets. host_addr_is_local() is the real one from src/host/host_posix.c.
 *
 * Checked, with `,host` and without (the default):
 *  - TCP to 10.0.2.2 (the host's 127.0.0.1), to a LAN address of this
 *    machine, to 127.0.0.1 itself, and to an outside address
 *  - UDP to the same, and DNS to 10.0.2.3 (always allowed)
 *  - ping to this machine's LAN address and to an outside address
 *  - the address cache: the same answer twice, and an expired entry asked again
 *  - net_option(): `user` is without host access, `,host` opens it
 *  - restrict=internet: RFC 1918, link-local, CGNAT refused; internet and
 *    DNS through 10.0.2.3 still pass
 *  - restrict=hostonly: 10.0.2.2 and DNS only; restrict=isolated: nothing
 *    reaches the host, DNS included (the NAT answers it: net_dns.h)
 *  - the NAT's DNS answers (net_dns.c): NXDOMAIN, an A record from the
 *    hook, FORMERR, NOTIMP, a compression pointer and an over-long label
 *    refused, responses not answered, an odd name never handed to the hook
 *  - the limits: rate (token bucket), connects in progress, the TCP cap
 *    (refuse while all are busy, reset the quietest once idle), the UDP
 *    cap (close the quietest), distinct ISNs
 */
#define _GNU_SOURCE
#include <ifaddrs.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "core/vslop_core.h"   /* -Isrc; linked with the machine and src/host/host_posix.c, host_fs_posix.c */
#include "net/net_dns.h"
void plat_lock(void) { }
void plat_unlock(void) { }
const int snap_plat_here = SNAP_PLAT_NONE;

void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "test_nohost: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
void kick(void) { }
static uint64_t tn_now = 1000000000ull;
uint64_t host_ns(void) { return tn_now += 1000; }
void host_time(HostTime *t) { HostTime h = { 2026, 12, 17, 4, 12, 34, 56 }; *t = h; }
void host_sleep_ms(uint32_t ms) { (void)ms; }
int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; (void)ro; return 0; }
uint64_t host_size(HostFile f) { (void)f; return 0; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
void host_close(HostFile f) { (void)f; }
int host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx) { (void)dir; (void)fn; (void)ctx; return -1; }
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

/* What reached the host: the last address and how many calls. */
static int n_connect, n_sendto, n_ping, n_udp_open, connect_ok;
static uint32_t last_ip;
int host_net_init(void) { return 1; }
intptr_t host_tcp_connect(uint32_t ip, uint16_t port)
{ (void)port; n_connect++; last_ip = ip; return connect_ok ? 100 + n_connect : -1; }
intptr_t host_udp_open(void) { n_udp_open++; return 7; }
#include "stub_host_net6.h"   /* IPv6 sockets: none */
int host_sock_send(intptr_t s, const void *p, int n) { (void)s; (void)p; (void)n; return -1; }
int host_sock_recv(intptr_t s, void *p, int n) { (void)s; (void)p; (void)n; return -1; }
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port)
{ (void)s; (void)p; (void)port; n_sendto++; last_ip = ip; return n; }
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
void host_sock_shutdown(intptr_t s) { (void)s; }
void host_sock_close(intptr_t s) { (void)s; }
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n) { (void)s; (void)want; memset(got, 0, (size_t)n); return 0; }
uint32_t host_dns_server(void) { return 0x7F000035u; }   /* 127.0.0.53, as systemd-resolved */
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)icmp; (void)n; n_ping++; last_ip = ip; return 0; }
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
int host_ping_busy(void) { return 0; }

/* ------------------------------------------------------ the guest's frames */
static uint8_t fr[1514];
static uint32_t frame_src_set, frame_src;   /* a source address other than the guest's (AUD-24) */
static uint32_t frame(uint32_t dst, uint8_t proto, uint32_t plen)
{
    memset(fr, 0, 34);
    memcpy(fr, nu_mac, 6);
    static const uint8_t gm[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    memcpy(fr + 6, gm, 6);
    nu_put16(fr + 12, 0x0800);
    uint8_t *ip = fr + 14;
    ip[0] = 0x45; nu_put16(ip + 2, 20 + plen); ip[8] = 64; ip[9] = proto;
    nu_put32(ip + 12, frame_src_set ? frame_src : NU_GUEST); nu_put32(ip + 16, dst);
    return 34 + plen;
}
static void syn(uint32_t dst, uint16_t port)
{
    static uint16_t sport = 40000;
    uint8_t *t = fr + 34;
    memset(t, 0, 20);
    nu_put16(t, sport++); nu_put16(t + 2, port); nu_put32(t + 4, 1000);
    t[12] = 5 << 4; t[13] = TH_SYN; nu_put16(t + 14, 65535);
    net_backend_tx(fr, frame(dst, 6, 20));
}
static uint16_t udp_sport = 5000;
static void udp(uint32_t dst, uint16_t port)
{
    uint8_t *u = fr + 34;
    nu_put16(u, udp_sport); nu_put16(u + 2, port); nu_put16(u + 4, 12); nu_put16(u + 6, 0);
    memcpy(u + 8, "ping", 4);
    net_backend_tx(fr, frame(dst, 17, 12));
}
static void echo(uint32_t dst)
{
    uint8_t *p = fr + 34;
    memset(p, 0, 16);
    p[0] = 8; p[5] = 1; p[7] = 1;
    net_backend_tx(fr, frame(dst, 1, 16));
}

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* One destination: does each kind of traffic reach the host? */
static void expect(const char *what, uint32_t dst, int tcp_ok, int udp_ok, int ping_ok)
{
    int c = n_connect, s = n_sendto, p = n_ping;
    syn(dst, 5555);
    CHECK((n_connect - c) == tcp_ok, "%s: TCP %s (nohost %d restrict %d)", what, tcp_ok ? "should connect" : "should be refused",
          g_net_nohost, g_net_restrict);
    CHECK(nu.tcp.live == 0, "%s: no TCP record may stay (connect stub fails)", what);
    udp(dst, 9999);
    CHECK((n_sendto - s) == udp_ok, "%s: UDP %s (nohost %d restrict %d)", what, udp_ok ? "should be sent" : "should be dropped",
          g_net_nohost, g_net_restrict);
    if (ping_ok >= 0) {
        echo(dst);
        CHECK((n_ping - p) == ping_ok, "%s: ping %s (nohost %d restrict %d)", what, ping_ok ? "should go out" : "should be dropped",
              g_net_nohost, g_net_restrict);
    }
}

/* restrict=internet, with and without host access */
static void test_restrict(void)
{
    static const struct { const char *what; uint32_t ip; } priv[] = {
        { "10.1.2.3", 0x0A010203u }, { "172.16.0.1", 0xAC100001u }, { "172.31.255.254", 0xAC1FFFFEu },
        { "192.168.1.1", 0xC0A80101u }, { "169.254.169.254 (metadata)", 0xA9FEA9FEu }, { "100.64.0.1", 0x64400001u },
        { "100.127.255.1", 0x647FFF01u }, { "192.0.0.9", 0xC0000009u }, { "198.18.0.1", 0xC6120001u },
    };
    static const struct { const char *what; uint32_t ip; } pub[] = {
        { "8.8.8.8", 0x08080808u }, { "172.32.0.1", 0xAC200001u }, { "100.128.0.1", 0x64800001u },
        { "192.169.0.1", 0xC0A90001u }, { "11.0.0.1", 0x0B000001u }, { "192.0.2.7", 0xC0000207u },
    };
    char w[96];
    for (int host = 0; host < 2; host++) {
        g_net_nohost = !host;
        g_net_restrict = 0;
        for (unsigned i = 0; i < sizeof priv / sizeof priv[0]; i++) {
            CHECK(nu_private_addr(priv[i].ip), "%s is not public", priv[i].what);
            snprintf(w, sizeof w, "%s, LAN allowed", priv[i].what);
            int local = !host && host_addr_is_local(priv[i].ip) == 1;   /* this machine's own LAN address */
            expect(w, priv[i].ip, !local, !local, !local);
        }
        g_net_restrict = 1;
        for (unsigned i = 0; i < sizeof priv / sizeof priv[0]; i++) {
            snprintf(w, sizeof w, "%s, restrict=internet", priv[i].what);
            expect(w, priv[i].ip, 0, 0, 0);
        }
        for (unsigned i = 0; i < sizeof pub / sizeof pub[0]; i++) {
            CHECK(!nu_private_addr(pub[i].ip), "%s is public", pub[i].what);
            snprintf(w, sizeof w, "%s, restrict=internet", pub[i].what);
            expect(w, pub[i].ip, 1, 1, 1);
        }
        int s = n_sendto;
        udp(NU_DNS, 53);
        CHECK(n_sendto == s + 1, "restrict=internet: DNS through 10.0.2.3 still works (host %d)", host);
        expect(host ? "10.0.2.2, host + restrict" : "10.0.2.2, restrict", NU_GW, host, host, -1);
    }
    /* restrict=hostonly (the option sets host): 10.0.2.2 and DNS only */
    g_net_nohost = 0;
    g_net_restrict = NET_RESTRICT_HOSTONLY;
    expect("10.0.2.2, hostonly", NU_GW, 1, 1, -1);
    CHECK(last_ip == 0x7F000001u, "hostonly: 10.0.2.2 is 127.0.0.1");
    expect("192.168.1.1, hostonly", 0xC0A80101u, 0, 0, 0);
    expect("8.8.8.8, hostonly", 0x08080808u, 0, 0, 0);
    expect("127.0.0.1, hostonly", 0x7F000001u, 0, 0, 0);
    int s = n_sendto;
    udp(NU_DNS, 53);
    CHECK(n_sendto == s + 1, "hostonly: DNS through 10.0.2.3 still reaches the resolver");
    /* restrict=isolated: nothing reaches the host, ,host or not; DNS is the NAT's own */
    for (int host = 0; host < 2; host++) {
        g_net_nohost = !host;
        g_net_restrict = NET_RESTRICT_ISOLATED;
        expect("10.0.2.2, isolated", NU_GW, 0, 0, -1);
        expect("192.168.1.1, isolated", 0xC0A80101u, 0, 0, 0);
        expect("8.8.8.8, isolated", 0x08080808u, 0, 0, 0);
        s = n_sendto;
        int u = n_udp_open;
        udp(NU_DNS, 53);
        CHECK(n_sendto == s && n_udp_open == u, "isolated: DNS never reaches the host's resolver (host %d)", host);
    }
    g_net_restrict = 0;
    g_net_nohost = 1;
}

/* -net VALUE */
static void test_options(void)
{
    CHECK(net_option("user") && g_net && g_net_nohost && !g_net_restrict, "user: no host access, the LAN open");
    CHECK(net_option("user,host") && !g_net_nohost, "user,host opens the host");
    CHECK(net_option("user,nohost") && g_net_nohost, "user,nohost: the default, still accepted");
    CHECK(net_option("user,restrict=internet") && g_net_restrict && g_net_nohost, "restrict=internet");
    CHECK(net_option("user,host,restrict=internet,model=e1000e") && !g_net_nohost && g_net_restrict && !g_net_virtio, "all combined");
    CHECK(!net_option("user,host,nohost") && !net_option("user,nohost,host"), "host and nohost together refused");
    CHECK(!net_option("user,restrict") && !net_option("user,restrict=on") && !net_option("user,restrict=lan") &&
          !net_option("user,host=1") && !net_option("user,,host"), "unknown values refused");
    CHECK(net_option("user,restrict=hostonly") && g_net_restrict == NET_RESTRICT_HOSTONLY && !g_net_nohost, "restrict=hostonly opens the host");
    CHECK(net_option("user,host,restrict=isolated") && g_net_restrict == NET_RESTRICT_ISOLATED, "restrict=isolated");
    CHECK(!net_option("user,restrict=offline") && !net_option("user,restrict=host"), "other restrict= values refused");
    CHECK(net_option("none") && !g_net && g_net_nohost && !g_net_restrict, "none: closed again");
    /* ,mac= (0.4): card 0's and a -nic card's own; bad ones refused */
    uint8_t m[6];
    net_card_mac(0, m);
    CHECK(m[0] == 0x52 && m[5] == 0x56, "the default MAC");
    CHECK(net_option("user,mac=02:aB:cd:00:11:FF"), "mac= taken");
    net_card_mac(0, m);
    CHECK(m[0] == 0x02 && m[1] == 0xab && m[2] == 0xcd && m[3] == 0 && m[4] == 0x11 && m[5] == 0xff, "card 0's MAC: %02x:%02x", m[0], m[5]);
    CHECK(nic_option("user,model=virtio,mac=52:54:00:01:02:03"), "-nic mac= taken");
    net_card_mac(1, m);
    CHECK(m[3] == 1 && m[4] == 2 && m[5] == 3, "card 1's MAC");
    CHECK(!net_option("user,mac=01:00:5e:00:00:01") && !net_option("user,mac=00:00:00:00:00:00") && !net_option("user,mac=52:54:00:01:02") &&
          !net_option("user,mac=52-54-00-01-02-03") && !net_option("user,mac=52:54:00:01:02:0g") && !net_option("user,mac=") &&
          !net_option("user,mac=52:54:00:01:02:03,mac=52:54:00:01:02:04") && !net_option("user,mac=52:54:00:01:02:033"),
          "multicast, zero, short, wrong separators, bad hex, empty, twice, long: refused");
    CHECK(net_option("none"), "none again");
    net_card_mac(0, m);
    CHECK(m[5] == 0x56, "none: the default MAC again");
    g_net = 1; g_net_virtio = 0;
}

/* The host-socket limits (net_user.h, "How many connections"). */
static uint32_t fake_fs;   /* descriptors a "shared folder" holds */
static uint32_t fake_fs_count(void) { return fake_fs; }
static uint32_t live_tcp(void) { return nu.tcp.live; }
static void limits_reset(uint32_t tcp_max, uint32_t connecting_max, uint32_t rate, uint32_t burst, uint32_t udp_max)
{
    net_backend_reset();   /* closes everything */
    nu.tcp_max = tcp_max; nu.connecting_max = connecting_max; nu.conn_rate = rate; nu.conn_burst = burst; nu.udp_max = udp_max;
    nu.conn_credit = (uint64_t)burst * 1000000000ull; nu.conn_t = host_ns();
}
static void test_limits(void)
{
    g_net_nohost = 1; g_net_restrict = 0;
    const uint32_t out = 0x08080808u;
    connect_ok = 1;
    CHECK(nu.tcp_max == NU_TCP_MAX && nu.udp_max == NU_UDP_MAX && nu.connecting_max == NU_CONNECTING_MAX &&
          nu.conn_rate == NU_CONN_RATE && nu.conn_burst == NU_CONN_BURST, "the defaults are set at start");

    /* the rate: a burst of 5, then 10 a second */
    limits_reset(1000, 1000, 10, 5, 100);
    int c = n_connect;
    for (int i = 0; i < 8; i++) syn(out, 80);
    CHECK(n_connect - c == 5 && live_tcp() == 5, "rate: a burst of 5 passes, 3 held (%d connected)", n_connect - c);
    tn_now += 300000000ull;   /* 0.3 s: 3 more */
    c = n_connect;
    for (int i = 0; i < 5; i++) syn(out, 80);
    CHECK(n_connect - c == 3, "rate: 0.3 s at 10/s lets 3 more through (%d)", n_connect - c);
    tn_now += 10000000000ull;   /* long idle: the burst is full again, no more */
    c = n_connect;
    for (int i = 0; i < 9; i++) syn(out, 80);
    CHECK(n_connect - c == 5, "rate: after a long pause the burst again, not more (%d)", n_connect - c);
    CHECK(nus.slowed > 0, "held SYNs are counted");

    /* connects in progress: at most 3 (the stub's connects never finish) */
    limits_reset(1000, 3, 1000, 1000, 100);
    c = n_connect;
    for (int i = 0; i < 6; i++) syn(out, 443);
    CHECK(n_connect - c == 3 && nu.tcp_connecting == 3, "connecting: 3 at once, the rest held (%d, %u)", n_connect - c, nu.tcp_connecting);
    net_backend_reset();
    CHECK(nu.tcp_connecting == 0 && live_tcp() == 0, "reset: no connection left, counter back to 0 (%u)", nu.tcp_connecting);

    /* the TCP cap: 4 */
    limits_reset(4, 1000, 1000, 1000, 100);
    c = n_connect;
    for (int i = 0; i < 4; i++) syn(out, 22);
    CHECK(live_tcp() == 4, "cap: 4 open");
    uint32_t first_iss = 0, iss_same = 0, n_iss = 0, isss[4];
    NU_FOR_TCP(k) if (k->used && n_iss < 4) isss[n_iss++] = k->iss;
    for (uint32_t i = 0; i < n_iss; i++) for (uint32_t j = i + 1; j < n_iss; j++) if (isss[i] == isss[j]) iss_same++;
    first_iss = n_iss ? isss[0] : 0;
    CHECK(n_iss == 4 && !iss_same, "ISNs: 4 connections, all different (first %08x)", first_iss);
    syn(out, 22);
    CHECK(n_connect - c == 4 && live_tcp() == 4, "cap: the 5th is refused while all are busy (%d)", n_connect - c);
    tn_now += NU_EVICT_IDLE_NS + 1;
    syn(out, 22);
    CHECK(n_connect - c == 5 && live_tcp() == 4 && nus.evicted >= 1, "cap: once quiet, the oldest is reset for the new one (%d, %u)",
          n_connect - c, live_tcp());
    net_backend_reset();

    /* the UDP cap: 3 sockets */
    limits_reset(1000, 1000, 1000, 1000, 3);
    int o = n_udp_open, s = n_sendto;
    for (int i = 0; i < 3; i++) { udp_sport = (uint16_t)(6000 + i); udp(out, 53); tn_now += 1000000; }
    CHECK(nu.udp.live == 3 && n_udp_open - o == 3, "UDP: 3 sockets");
    udp_sport = 6100; udp(out, 53);
    CHECK(nu.udp.live == 3 && n_udp_open - o == 4 && n_sendto - s == 4 && nu.udp_evicted == 1, "UDP: the 4th closes the quietest (live %u)",
          nu.udp.live);
    o = n_udp_open;
    udp_sport = 6001; udp(out, 53);   /* still open: the quietest was 6000 */
    CHECK(n_udp_open == o, "UDP: a flow that was not the quietest keeps its socket");
    udp_sport = 5000;

    /* the descriptor budget shared with virtio-fs (fd_budget.h): 2 more
     * than the NAT holds now; a shared folder holding 1 of them */
    limits_reset(1000, 1000, 1000, 1000, 100);
    g_fd_budget = fd_budget_used() + 2;
    c = n_connect;
    for (int i = 0; i < 3; i++) syn(out, 25);
    CHECK(n_connect - c == 2 && live_tcp() == 2 && nu.budget_refused >= 1, "budget: 2 TCP, the 3rd refused (%d)", n_connect - c);
    tn_now += NU_EVICT_IDLE_NS + 1;
    syn(out, 25);
    CHECK(n_connect - c == 3 && live_tcp() == 2, "budget: once quiet, the oldest goes for the new one (%u)", live_tcp());
    o = n_udp_open;
    udp_sport = 7000; udp(out, 53);
    CHECK(n_udp_open == o && nu.udp.live == 0, "budget: no UDP socket while TCP holds it all");
    net_backend_reset();
    fd_budget_add(fake_fs_count);
    fake_fs = 1;
    g_fd_budget = 3;
    o = n_udp_open;
    for (int i = 0; i < 3; i++) { udp_sport = (uint16_t)(7100 + i); udp(out, 53); tn_now += 1000000; }
    CHECK(n_udp_open - o == 3 && nu.udp.live == 2 && nu.udp_evicted >= 2, "budget: a share holds 1 of 3, UDP keeps 2 (%u)", nu.udp.live);
    fake_fs = 0;
    g_fd_budget = 1u << 20;
    udp_sport = 5000;
    net_backend_reset();
    connect_ok = 0;
    limits_reset(NU_TCP_MAX, NU_CONNECTING_MAX, NU_CONN_RATE, NU_CONN_BURST, NU_UDP_MAX);
}

/* --------------------------------------------------------------- DNS */
static int hook_calls;
static int hook(const char *name, uint16_t qtype, NdnsAddr *ad)
{
    hook_calls++;
    (void)qtype;
    if (!strcmp(name, "known.test")) { ad->ip4 = 0x0A000263u; ad->has4 = 1; return 1; }
    if (!strcmp(name, "known6.test")) { memset(ad->ip6, 0, 16); ad->ip6[0] = 0x20; ad->ip6[1] = 0x01; ad->ip6[15] = 9; ad->has6 = 1; return 1; }
    if (!strcmp(name, "noaddr.test")) return 2;
    return 0;
}
static uint32_t query(uint8_t *q, const char *name, uint16_t qtype, uint8_t flags2)
{
    memset(q, 0, 12);
    q[0] = 0x12; q[1] = 0x34; q[2] = flags2; q[5] = 1;
    uint32_t n = 12;
    for (const char *s = name; *s; ) {
        size_t l = strcspn(s, ".");
        q[n++] = (uint8_t)l; memcpy(q + n, s, l); n += (uint32_t)l;
        s += l; if (*s) s++;
    }
    q[n++] = 0; q[n++] = (uint8_t)(qtype >> 8); q[n++] = (uint8_t)qtype; q[n++] = 0; q[n++] = 1;
    return n;
}
static void test_dns(void)
{
    uint8_t q[1600], a[1600];
    uint32_t n = query(q, "Example.COM", 1, 0x01), k;
    k = net_dns_answer(q, n, a, sizeof a);
    CHECK(k == n && a[0] == 0x12 && a[1] == 0x34 && (a[2] & 0x80) && (a[2] & 1) && (a[3] & 15) == 3 && a[5] == 1 && a[7] == 0,
          "no hook: NXDOMAIN, the question echoed (%u)", k);
    net_dns_entry = hook;
    n = query(q, "KNOWN.test", 1, 0x01);
    k = net_dns_answer(q, n, a, sizeof a);
    CHECK(k == n + 16 && (a[3] & 15) == 0 && a[7] == 1 && a[n] == 0xC0 && a[n + 1] == 0x0C && a[n + 11] == 4 &&
          a[n + 12] == 10 && a[n + 15] == 0x63, "the hook's A record (%u)", k);
    n = query(q, "known.test", 28, 0);
    k = net_dns_answer(q, n, a, sizeof a);
    CHECK(k == n && (a[3] & 15) == 0 && a[7] == 0, "AAAA of a name with only IPv4: an empty answer");
    n = query(q, "known6.test", 28, 0);
    k = net_dns_answer(q, n, a, sizeof a);
    CHECK(k == n + 28 && (a[3] & 15) == 0 && a[7] == 1 && a[n + 3] == 28 && a[n + 11] == 16 && a[n + 12] == 0x20 && a[n + 27] == 9,
          "the hook's AAAA record (%u)", k);
    n = query(q, "known6.test", 1, 0);
    k = net_dns_answer(q, n, a, sizeof a);
    CHECK(k == n && (a[3] & 15) == 0 && a[7] == 0, "A of a name with only IPv6: an empty answer");
    n = query(q, "noaddr.test", 1, 0);
    k = net_dns_answer(q, n, a, sizeof a);
    CHECK(k == n && (a[3] & 15) == 0 && a[7] == 0, "a name without an address: an empty answer");
    int calls = hook_calls;
    n = query(q, "bad\x1b[2Jname.test", 1, 0);
    k = net_dns_answer(q, n, a, sizeof a);
    CHECK(k == n && (a[3] & 15) == 3 && hook_calls == calls, "an odd name: NXDOMAIN, the hook not asked");
    /* FORMERR: two questions, a compression pointer, a label over 63, cut short */
    n = query(q, "x.test", 1, 0); q[5] = 2;
    CHECK(net_dns_answer(q, n, a, sizeof a) == 12 && (a[3] & 15) == 1, "two questions: FORMERR");
    n = query(q, "x.test", 1, 0); q[12] = 0xC0; q[13] = 0x0C;
    CHECK(net_dns_answer(q, n, a, sizeof a) == 12 && (a[3] & 15) == 1, "a pointer in the question: FORMERR");
    memset(q, 0, 12); q[5] = 1; q[12] = 64; memset(q + 13, 'a', 64); q[77] = 0; memset(q + 78, 0, 4);
    CHECK(net_dns_answer(q, 82, a, sizeof a) == 12 && (a[3] & 15) == 1, "a 64-byte label: FORMERR");
    n = query(q, "x.test", 1, 0);
    CHECK(net_dns_answer(q, n - 3, a, sizeof a) == 12 && (a[3] & 15) == 1, "cut short: FORMERR");
    /* a 254-character name */
    memset(q, 0, 12); q[5] = 1; n = 12;
    for (int i = 0; i < 4; i++) { q[n++] = 63; memset(q + n, 'b', 63); n += 63; }
    q[n++] = 0; q[n++] = 0; q[n++] = 1; q[n++] = 0; q[n++] = 1;
    CHECK(net_dns_answer(q, n, a, sizeof a) == 12 && (a[3] & 15) == 1, "a 255-character name: FORMERR");
    /* NOTIMP: another opcode; no answer at all: a response, too short, too long, too little room */
    n = query(q, "x.test", 1, 2 << 3);
    CHECK(net_dns_answer(q, n, a, sizeof a) == 12 && (a[3] & 15) == 4, "opcode 2: NOTIMP");
    n = query(q, "x.test", 1, 0x80);
    CHECK(net_dns_answer(q, n, a, sizeof a) == 0, "a response: no answer");
    CHECK(net_dns_answer(q, 11, a, sizeof a) == 0, "11 bytes: no answer");
    CHECK(net_dns_answer(q, NDNS_QUERY_MAX + 1, a, sizeof a) == 0, "over NDNS_QUERY_MAX: no answer");
    n = query(q, "x.test", 1, 0);
    CHECK(net_dns_answer(q, n, a, NDNS_ANSWER_MIN - 1) == 0, "too little room: no answer");
    /* every length of a query, every byte value at one place: never more than the bounds */
    for (uint32_t len = 0; len < 300; len++)
        for (int v = 0; v < 256; v += 17) {
            n = query(q, "abc.example.test", 1, 0);
            memset(q + n, (uint8_t)v, sizeof q - n);
            if (len >= 12 && len < n) q[len] = (uint8_t)v;
            k = net_dns_answer(q, len, a, NDNS_ANSWER_MIN);
            CHECK(k <= NDNS_ANSWER_MIN && (k == 0 || k >= 12), "len %u: %u", len, k);
        }
    net_dns_entry = NULL;
}

int main(void)
{
    g_net = 1; g_net_virtio = 0;   /* these drive the e1000e (virtio-net is the default since 2026-12-18) */
    CHECK(g_net_nohost == 1, "no host access before any option: the variable starts closed");
    net_backend_reset();
    CHECK(nu.ready, "NAT not ready");

    /* a non-loopback IPv4 address of this machine, if it has one, outside
     * the NAT's own 10.0.2.0/24 (a machine that is itself a vslop guest
     * has 10.0.2.15, which the NAT never forwards) */
    uint32_t lan = 0;
    struct ifaddrs *ifs = NULL, *i;
    if (getifaddrs(&ifs) == 0)
        for (i = ifs; i && !lan; i = i->ifa_next)
            if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET) {
                uint32_t a = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
                if ((a >> 24) != 127 && (a & 0xFFFFFF00u) != NU_NET) lan = a;
            }
    /* AUD-23: host_addr_is_local() asks with connect() now (the sandbox
     * refuses bind()): every interface address is still local */
    int nif = 0;
    for (i = ifs; i; i = i->ifa_next)
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && (i->ifa_flags & IFF_UP)) {   /* a down link has no local route */
            uint32_t a = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
            CHECK(host_addr_is_local(a) == 1, "%08x (interface %s) should be local", a, i->ifa_name);
            nif++;
        }
    CHECK(nif > 0, "no IPv4 interface address at all");
    if (ifs) freeifaddrs(ifs);
    const uint32_t outside = 0xC0000207u;   /* 192.0.2.7, TEST-NET-1: never local */
    CHECK(host_addr_is_local(0xC6336401u) == 0, "198.51.100.1 (TEST-NET-2) should not be local");
    CHECK(host_addr_is_local(0x08080808u) == 0, "8.8.8.8 should not be local");

    CHECK(host_addr_is_local(0x7F000001u) == 1, "127.0.0.1 should be local");
    CHECK(host_addr_is_local(outside) == 0, "192.0.2.7 should not be local");
    if (lan) CHECK(host_addr_is_local(lan) == 1, "%08x (an interface address) should be local", lan);

    /* with ,host: 10.0.2.2 is the host's loopback, everything else goes out */
    g_net_nohost = 0;
    expect("10.0.2.2", NU_GW, 1, 1, -1);
    CHECK(last_ip == 0x7F000001u, "10.0.2.2 maps to 127.0.0.1, not %08x", last_ip);
    expect("127.0.0.1", 0x7F000001u, 0, 0, 1);   /* net_user.h refuses 127/8 for TCP and UDP */
    expect("outside", outside, 1, 1, 1);
    if (lan) expect("LAN address", lan, 1, 1, 1);

    /* the default: no host access */
    g_net_nohost = 1;
    expect("10.0.2.2 nohost", NU_GW, 0, 0, -1);
    expect("127.0.0.1 nohost", 0x7F000001u, 0, 0, 0);
    expect("outside nohost", outside, 1, 1, 1);
    if (lan) expect("LAN address nohost", lan, 0, 0, 0);
    else printf("note: no non-loopback address here; the LAN case was not tested\n");
    expect("0.0.0.0 nohost", 0, 0, 0, -1);
    /* DNS through 10.0.2.3 still works, even though the resolver is on the host */
    int s = n_sendto;
    udp(NU_DNS, 53);
    CHECK(n_sendto == s + 1 && last_ip == 0x7F000035u, "DNS through 10.0.2.3 should reach the host's resolver");
    /* AUD-24: only the guest's own address (10.0.2.15) is served; 0.0.0.0
     * only for DHCP. Another source never reaches the host. */
    static const uint32_t spoof[] = { 0x0A000263u, 0xC0A80105u, 0 };   /* 10.0.2.99, 192.168.1.5, 0.0.0.0 */
    for (unsigned k = 0; k < sizeof spoof / sizeof spoof[0]; k++) {
        int s0 = n_sendto, p0 = n_ping, c0 = n_connect;
        frame_src_set = 1; frame_src = spoof[k];
        udp(outside, 9999);
        udp(NU_DNS, 53);
        echo(outside);
        syn(outside, 5555);
        frame_src_set = 0;
        CHECK(n_sendto == s0 && n_ping == p0 && n_connect == c0, "source %08x: UDP %d, ping %d, TCP %d reached the host (none should)",
              spoof[k], n_sendto - s0, n_ping - p0, n_connect - c0);
    }
    s = n_sendto;
    udp(outside, 9999);
    CHECK(n_sendto == s + 1, "from 10.0.2.15 UDP still goes out");
    /* ping to 10.0.2.2 is the NAT's own answer: never reaches the host */
    int p = n_ping;
    echo(NU_GW);
    CHECK(n_ping == p, "ping to 10.0.2.2 must not reach the host");

    /* the cache: an answer is kept briefly, then asked again */
    int hits = 0;
    for (int k = 0; k < NH_CACHE; k++) if (nh_cache[k].t && nh_cache[k].ip == outside) hits++;
    CHECK(hits == 1, "192.0.2.7 should be cached once, is %d times", hits);
    for (int k = 0; k < NH_CACHE; k++) if (nh_cache[k].ip == outside) nh_cache[k].local = 1;   /* poison it */
    CHECK(nu_nohost_blocks(outside) == 1, "a cached answer should be used");
    tn_now += NH_TTL_NS + 1;
    CHECK(nu_nohost_blocks(outside) == 0, "an expired answer must be asked again");

    test_restrict();
    test_options();
    test_limits();
    test_dns();

    /* host_posix.c's local sockets (-control/-serial pipe:): every one made
     * is noted for removal at exit, not only the first 4 (AUD-25). The
     * removal itself runs at exit: test_nohost.sh checks the folder. */
    {
        const char *dir = getenv("NOHOST_SOCKDIR");
        if (dir) {
            int made = 0;
            for (int k = 0; k < 9; k++) {
                char name[300], where[400], err[300];
                snprintf(name, sizeof name, "%s/s%d.sock", dir, k);
                intptr_t ls = host_local_listen(name, where, sizeof where, err, sizeof err);
                CHECK(ls >= 0, "local socket %s: %s", name, err);
                if (ls >= 0) made++;
            }
            int noted = 0;
            while (host_local_path(noted)) noted++;
            CHECK(noted == made && made == 9, "%d of %d local sockets noted for removal at exit", noted, made);
        }
    }

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("%d checks; ok: the default refuses 10.0.2.2, 127/8 and %s, ,host opens them; restrict=internet; limits (rate, connecting, TCP and UDP caps, ISNs)\n", checks,
           lan ? "this machine's LAN address" : "(no LAN address here)");
    return 0;
}
