// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_net_ip6.c - IPv6 in the NAT (src/net/net_ip6.c, net_user.c's IPv6
 * TCP and UDP, net_nohost.c's nu_net_blocks6()) without a hypervisor or a
 * card: guest frames go in through net_backend_tx(), the NAT's frames to
 * the guest are caught by NU_TO_GUEST, a stub platform records what
 * reaches the host's IPv6 sockets, and host_addr6_check() answers as the
 * test says. Checked:
 *  - nip6_parse() on hostile packets: short, wrong version, a payload
 *    length past the frame, extension header chains (allowed ones
 *    skipped; a fragment, ESP, a routing header with segments left, a
 *    second hop-by-hop, more than NIP6_EXT_MAX, a length past the end
 *    refused)
 *  - Router Solicitation -> Advertisement (multicast MAC and address, hop
 *    limit 255, prefix, RDNSS, the router lifetime with and without a
 *    host route, and 0 for hostonly/isolated); hop limit 64 ignored
 *  - Neighbor Solicitation for the NAT's three addresses (and DAD from
 *    ::), none for others; echo to the router, none beyond it
 *  - TCP: a SYN to the outside reaches host_tcp_connect6() and gets a
 *    SYN-ACK with MSS 1440 and a correct checksum; refusals get a RST and
 *    no socket; the gateway is ::1 only with ,host; no route: RST
 *  - UDP: to the outside through host_sock_sendto6(); DNS to ::3 to the
 *    IPv4 resolver; a refusal or no route: ICMPv6 unreachable carrying
 *    the packet; sources outside the card's /64 dropped
 *  - the policy table (nu_net_blocks6) for every mode
 *  - ipv6=off, and the option's parsing
 * tests/test_net_ip6.sh.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int tg_out(const uint8_t *f, uint32_t n);
#define NU_TO_GUEST(f, n) tg_out((f), (n))

#include "core/vslop_core.h"   /* -Isrc; linked with the machine but net_user.c */
#include "net/net_user.c"      /* built here, with NU_TO_GUEST above */
#include "net/net_ip6.h"
#include "net_test_hex.h"
#include "net/net_dnsctl.h"
#define host_thread host_thread_real
#define host_addr6_check host_addr6_check_real
#include "host/host_posix.c"   /* built here, without its host_thread() and host_addr6_check() */
#undef host_thread
#undef host_addr6_check
void plat_lock(void) { }
void plat_unlock(void) { }
const int snap_plat_here = SNAP_PLAT_NONE;
int host_thread(void (*fn)(void *), void *arg) { (void)fn; (void)arg; return 0; }

void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "test_net_ip6: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
void kick(void) { }
int cpu_state_get(int cpu, struct CpuState *s) { (void)cpu; (void)s; return 0; }
int cpu_state_set(int cpu, const struct CpuState *s) { (void)cpu; (void)s; return 0; }
static uint64_t t_now = 1000000000ull;
uint64_t host_ns(void) { return t_now += 1000; }
void host_time(HostTime *t) { HostTime h = { 2026, 12, 20, 0, 12, 34, 56 }; *t = h; }
void host_sleep_ms(uint32_t ms) { (void)ms; }
int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; (void)ro; return 0; }
uint64_t host_size(HostFile f) { (void)f; return 0; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
void host_close(HostFile f) { (void)f; }
int host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx) { (void)dir; (void)fn; (void)ctx; return -1; }
int host_path_exists(const char *path) { (void)path; return 0; }
#include "stub_host_disk.h"
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx) { (void)cb; (void)ctx; (void)path; (void)v; (void)nv; return 1; }
static Regs t_regs;
void vm_create(void) { g_apic = 1; }
void vm_destroy(void) { }
void hv_msi(uint64_t addr, uint32_t data) { (void)addr; (void)data; }
void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; (void)addr; (void)data; }
void regs_get(struct Regs *r) { *r = t_regs; }
void regs_set(const struct Regs *r) { t_regs = *r; }
int hv_intr_ready(void) { return 1; }
void hv_intr_inject(uint8_t vec) { (void)vec; }
void hv_intr_window(void) { }
void cpu_enter_pm32(uint32_t eip, uint32_t esi, uint32_t gdt_base, uint16_t gdt_limit) { (void)eip; (void)esi; (void)gdt_base; (void)gdt_limit; }
void *host_ram_alloc(uint64_t size) { void *p = calloc(1, (size_t)size); if (!p) die("host_ram_alloc"); return p; }
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size) { (void)id; (void)host; (void)gpa; (void)size; return 1; }

/* ---------------------------------------------------- the host, recorded */
static int n_conn4, n_conn6, n_send6, n_send4, n_udp6;
static int conn6_result = 9, send6_result = 1;   /* what the next calls answer */
static uint8_t last6[16];
static uint32_t last4;
static uint16_t last_port;
static int addr6_answer;   /* host_addr6_check()'s answer for any address but the probe */
static int route6;         /* the host has a route to the IPv6 internet */
static int writable9;      /* fd 9 (the IPv6 connection) connected */
int host_net_init(void) { return 1; }
intptr_t host_tcp_connect(uint32_t ip, uint16_t port) { n_conn4++; last4 = ip; last_port = port; return -1; }
intptr_t host_udp_open(void) { return 7; }
intptr_t host_tcp_connect6(const uint8_t ip[16], uint16_t port) { n_conn6++; memcpy(last6, ip, 16); last_port = port; return conn6_result; }
intptr_t host_udp_open6(void) { n_udp6++; return 8; }
int host_sock_sendto6(intptr_t s, const void *p, int n, const uint8_t ip[16], uint16_t port)
{ (void)s; (void)p; n_send6++; memcpy(last6, ip, 16); last_port = port; return send6_result > 0 ? n : send6_result; }
int host_sock_recvfrom6(intptr_t s, void *p, int n, uint8_t ip[16], uint16_t *port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
int host_sock_send(intptr_t s, const void *p, int n) { (void)s; (void)p; return n; }
int host_sock_recv(intptr_t s, void *p, int n) { (void)s; (void)p; (void)n; return -1; }
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port) { (void)s; (void)p; n_send4++; last4 = ip; last_port = port; return n; }
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
void host_sock_shutdown(intptr_t s) { (void)s; }
void host_sock_close(intptr_t s) { (void)s; }
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n)
{
    int k = 0;
    for (int i = 0; i < n; i++) { got[i] = (uint8_t)(s[i] == 9 && writable9 ? want[i] & 2 : 0); if (got[i]) k++; }
    return k;
}
uint32_t host_dns_server(void) { return 0x7F000035u; }
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)ip; (void)icmp; (void)n; return -1; }
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
int host_ping_busy(void) { return 0; }
int host_addr6_check(const uint8_t ip[16])
{
    if (ip[0] == 0x20 && ip[1] == 0x01 && ip[2] == 0x48) return route6 ? 0 : NH6_NOROUTE;   /* net_ip6.c's probe */
    return addr6_answer;
}

/* ---------------------------------------------------- the guest's side */
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t out[8][1600];   /* the NAT's frames since clear() */
static uint32_t out_n[8];
static int nout;
static int tg_out(const uint8_t *f, uint32_t n)
{
    if (nout < 8 && n <= sizeof out[0]) { memcpy(out[nout], f, n); out_n[nout] = n; }
    nout++;
    return 1;
}
static void clear(void) { nout = 0; }

static const uint8_t gmac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static uint8_t G[16], GW[16], DNS6[16], LL[16];   /* the guest's global and link-local, the NAT's two */
static void a6(uint8_t a[16], const char *hex)   /* 32 hex digits */
{
    if (strlen(hex) != 32 || !test_hex(hex, a, 16)) die("invalid IPv6 test address");
}
static uint8_t fr[1600];
/* An IPv6 frame: header, `ext` extension bytes (already written at fr+54),
 * then nh's payload of plen bytes at fr + 54 + ext. Sent. */
static void send6(const uint8_t src[16], const uint8_t dst[16], uint8_t first_nh, uint8_t hlim, uint32_t ext, uint32_t plen)
{
    memcpy(fr, nu_mac, 6); memcpy(fr + 6, gmac, 6); nu_put16(fr + 12, 0x86DD);
    uint8_t *ip = fr + 14;
    ip[0] = 0x60; ip[1] = ip[2] = ip[3] = 0;
    nu_put16(ip + 4, ext + plen); ip[6] = first_nh; ip[7] = hlim;
    memcpy(ip + 8, src, 16); memcpy(ip + 24, dst, 16);
    net_backend_tx(fr, 54 + ext + plen);
    net_backend_flush();
}
/* An upper-layer checksum over IPv6 in frame f is right */
static int csum_ok(const uint8_t *f, uint32_t n)
{
    const uint8_t *ip = f + 14;
    uint32_t pl = nu_get16(ip + 4);
    if (54 + pl > n) return 0;
    return csum_fold(csum_add(nip6_pseudo(ip + 8, ip + 24, ip[6], pl), ip + 40, pl)) == 0;
}
static void icmp_send(const uint8_t src[16], const uint8_t dst[16], uint8_t hlim, const uint8_t *msg, uint32_t n)
{
    memcpy(fr + 54, msg, n);
    send6(src, dst, 58, hlim, 0, n);
}
static void rs(uint8_t hlim)
{
    static const uint8_t m[8] = { 133, 0, 0, 0, 0, 0, 0, 0 };
    static const uint8_t all_routers[16] = { 0xFF, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 };
    icmp_send(LL, all_routers, hlim, m, 8);
}
static void ns(const uint8_t src[16], const uint8_t target[16])
{
    uint8_t m[24] = { 135 }, dst[16] = { 0xFF, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0xFF };
    memcpy(m + 8, target, 16);
    memcpy(dst + 13, target + 13, 3);
    icmp_send(src, dst, 255, m, 24);
}
static uint16_t sport = 40000;
static void syn6(const uint8_t src[16], const uint8_t dst[16], uint16_t port)
{
    uint8_t *t = fr + 54;
    memset(t, 0, 24);
    nu_put16(t, sport++); nu_put16(t + 2, port); nu_put32(t + 4, 1000);
    t[12] = 6 << 4; t[13] = TH_SYN; nu_put16(t + 14, 65535);
    t[20] = 2; t[21] = 4; nu_put16(t + 22, 1460);
    send6(src, dst, 6, 64, 0, 24);
}
static void udp6(const uint8_t src[16], const uint8_t dst[16], uint16_t port, uint32_t n)
{
    uint8_t *u = fr + 54;
    nu_put16(u, 5353); nu_put16(u + 2, port); nu_put16(u + 4, 8 + n); u[6] = u[7] = 0;
    memset(u + 8, 'q', n);
    send6(src, dst, 17, 64, 0, 8 + n);
}
/* the last frame is a TCP RST over IPv6 to the guest */
static int got_rst(void)
{
    return nout == 1 && out_n[0] >= 74 && nu_get16(out[0] + 12) == 0x86DD && out[0][20] == 6 && (out[0][54 + 13] & TH_RST) && csum_ok(out[0], out_n[0]);
}
static int got_unreach(void)
{
    return nout == 1 && out[0][20] == 58 && out[0][54] == 1 && out[0][55] == 1 && csum_ok(out[0], out_n[0]) &&
           !memcmp(out[0] + 54 + 8, fr + 14, 40) && !memcmp(out[0] + 38, G, 16);
}

/* ---------------------------------------------------- the parts */
static void t_parse(void)
{
    Nip6Pkt k;
    uint8_t p[200];
    memset(p, 0, sizeof p);
    p[0] = 0x60; nu_put16(p + 4, 20); p[6] = 6; p[7] = 64;
    CHECK(nip6_parse(p, 60, &k) && k.nh == 6 && k.n == 20 && k.p == p + 40, "plain TCP");
    CHECK(nip6_parse(p, 80, &k) && k.n == 20, "an Ethernet pad after the packet is ignored");
    CHECK(!nip6_parse(p, 59, &k), "payload length past the frame");
    CHECK(!nip6_parse(p, 39, &k), "shorter than a header");
    p[0] = 0x40;
    CHECK(!nip6_parse(p, 60, &k), "version 4");
    p[0] = 0x60;
    /* hop-by-hop (8) + destination options (16) + UDP */
    p[6] = 0; p[40] = 60; p[41] = 0; p[48] = 17; p[49] = 1; nu_put16(p + 4, 24 + 8);
    CHECK(nip6_parse(p, 72, &k) && k.nh == 17 && k.p == p + 64 && k.n == 8, "hop-by-hop and destination options skipped");
    p[40] = 0;
    CHECK(!nip6_parse(p, 72, &k), "a second hop-by-hop");
    p[6] = 44; p[40] = 6;
    CHECK(!nip6_parse(p, 72, &k), "a fragment header");
    p[6] = 50;
    CHECK(!nip6_parse(p, 72, &k), "ESP");
    p[6] = 59;
    CHECK(!nip6_parse(p, 72, &k), "no next header");
    p[6] = 43; p[40] = 6; p[41] = 0; p[43] = 1; nu_put16(p + 4, 8 + 20);
    CHECK(!nip6_parse(p, 68, &k), "a routing header with segments left");
    p[43] = 0;
    CHECK(nip6_parse(p, 68, &k) && k.nh == 6, "a routing header with none left: skipped");
    for (int i = 0; i < 5; i++) { p[40 + 8 * i] = 60; p[41 + 8 * i] = 0; }
    p[6] = 60; nu_put16(p + 4, 5 * 8 + 20);
    p[40 + 8 * 4] = 6;
    CHECK(!nip6_parse(p, 100, &k), "five extension headers (NIP6_EXT_MAX %u)", NIP6_EXT_MAX);
    p[40 + 8 * 3] = 6; nu_put16(p + 4, 4 * 8 + 20);
    CHECK(nip6_parse(p, 92, &k) && k.nh == 6, "four extension headers");
    p[6] = 60; p[40] = 6; p[41] = 200; nu_put16(p + 4, 30);
    CHECK(!nip6_parse(p, 70, &k), "an extension header longer than the packet");
    nu_put16(p + 4, 4);
    CHECK(!nip6_parse(p, 44, &k), "an extension header cut short");
}

static void t_ndp(void)
{
    clear(); route6 = 0;
    rs(255);
    CHECK(nout == 1 && out_n[0] >= 54 + 88, "RS: one RA (%d frames)", nout);
    const uint8_t *f = out[0], *ip = f + 14, *r = f + 54;
    static const uint8_t mc[6] = { 0x33, 0x33, 0, 0, 0, 1 };
    CHECK(!memcmp(f, mc, 6) && !memcmp(f + 6, nu_mac, 6), "RA: to 33:33:00:00:00:01 from the NAT's MAC");
    CHECK(ip[7] == 255 && !memcmp(ip + 8, nip6_ll_router, 16) && ip[24] == 0xFF && ip[39] == 1, "RA: fe80::2 -> ff02::1, hop limit 255");
    CHECK(r[0] == 134 && nu_get16(r + 6) == 0, "RA: router lifetime 0 without a host route (%u)", nu_get16(r + 6));
    CHECK(csum_ok(f, out_n[0]), "RA: checksum");
    CHECK(r[32] == 3 && r[34] == 64 && r[35] == 0xC0 && !memcmp(r + 48, GW, 8) && !r[63], "RA: prefix /64, on-link and autonomous");
    CHECK(r[64] == 25 && !memcmp(r + 72, DNS6, 16), "RA: RDNSS is the DNS address");
    CHECK(r[16] == 1 && !memcmp(r + 18, nu_mac, 6) && r[24] == 5 && nu_get32(r + 28) == 1500, "RA: link-layer address and MTU");
    clear(); route6 = 1; nip6_reset();
    rs(255);
    CHECK(nout == 1 && nu_get16(out[0] + 54 + 6) == 1800, "RA: lifetime 1800 with a host route");
    g_net_restrict = NET_RESTRICT_HOSTONLY;
    clear(); rs(255);
    CHECK(nout == 1 && nu_get16(out[0] + 54 + 6) == 0, "RA: hostonly: lifetime 0");
    g_net_restrict = NET_RESTRICT_ISOLATED;
    clear(); rs(255);
    CHECK(nout == 1 && nu_get16(out[0] + 54 + 6) == 0, "RA: isolated: lifetime 0");
    g_net_restrict = 0;
    clear(); rs(64);
    CHECK(nout == 0, "RS with hop limit 64: ignored");

    clear(); ns(LL, nip6_ll_router);
    CHECK(nout == 1 && out[0][54] == 136 && (out[0][58] & 0x40) && !memcmp(out[0] + 54 + 8, nip6_ll_router, 16) &&
          !memcmp(out[0] + 54 + 26, nu_mac, 6) && !memcmp(out[0] + 38, LL, 16) && csum_ok(out[0], out_n[0]), "NS fe80::2: solicited NA");
    clear(); ns(G, GW);
    CHECK(nout == 1 && out[0][54] == 136 && !memcmp(out[0] + 54 + 8, GW, 16), "NS gateway: NA");
    clear(); ns(G, DNS6);
    CHECK(nout == 1 && out[0][54] == 136, "NS DNS: NA");
    clear(); ns(G, G);
    CHECK(nout == 0, "NS for the guest's own address: no answer");
    static const uint8_t unspec[16];
    clear(); ns(unspec, G);
    CHECK(nout == 0, "DAD for the guest's address: no answer");
    clear(); ns(unspec, GW);
    CHECK(nout == 1 && !(out[0][58] & 0x40) && out[0][38] == 0xFF, "DAD for the gateway's address: NA to all nodes, not solicited");

    uint8_t echo[64] = { 128, 0, 0, 0, 0x12, 0x34, 0, 1 };
    memset(echo + 8, 'e', 56);
    clear(); icmp_send(G, GW, 64, echo, 64);
    CHECK(nout == 1 && out[0][54] == 129 && !memcmp(out[0] + 54 + 4, echo + 4, 60) && !memcmp(out[0] + 22, GW, 16) && csum_ok(out[0], out_n[0]), "echo to the gateway answered");
    clear(); icmp_send(LL, nip6_ll_router, 64, echo, 64);
    CHECK(nout == 1 && out[0][54] == 129, "echo to fe80::2 answered");
    uint8_t far[16];
    a6(far, "20010db8000000000000000000000001");
    clear(); icmp_send(G, far, 64, echo, 64);
    CHECK(nout == 0, "echo beyond the router: not answered");
}

static void t_tcp(void)
{
    uint8_t far[16], ula[16], mapped[16], ll[16], tun[16], loop[16] = { [15] = 1 };
    a6(far, "20010db8000000000000000000000001");
    a6(ula, "fd000000000000000000000000000001");
    a6(mapped, "00000000000000000000ffff7f000001");
    a6(ll, "fe800000000000000000000000000001");
    a6(tun, "20020a00000100000000000000000001");
    g_net_nohost = 1; g_net_restrict = 0; addr6_answer = 0; conn6_result = 9;
    int c0 = n_conn6;
    clear(); syn6(G, far, 80);
    CHECK(n_conn6 == c0 + 1 && !memcmp(last6, far, 16) && last_port == 80 && nout == 0, "SYN to the outside: host_tcp_connect6()");
    writable9 = 1; t_now += 1000000000ull; net_poll(); writable9 = 0;
    const uint8_t *t = out[0] + 54;
    CHECK(nout == 1 && out[0][20] == 6 && (t[13] & (TH_SYN | TH_ACK)) == (TH_SYN | TH_ACK) && t[20] == 2 && nu_get16(t + 22) == NIP6_MSS &&
          !memcmp(out[0] + 22, far, 16) && !memcmp(out[0] + 38, G, 16) && csum_ok(out[0], out_n[0]), "SYN-ACK over IPv6, MSS 1440, checksum");
    CHECK(n_conn4 == 0, "no IPv4 socket for it");
    struct { const uint8_t *a; const char *why; } bad[] = {
        { ula, "a ULA with restrict=internet" }, { mapped, "IPv4-mapped" }, { ll, "link-local" }, { tun, "6to4" }, { loop, "::1" },
    };
    g_net_restrict = NET_RESTRICT_INTERNET;
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        c0 = n_conn6;
        clear(); syn6(G, bad[i].a, 80);
        CHECK(n_conn6 == c0 && got_rst(), "SYN to %s: reset, no socket", bad[i].why);
    }
    g_net_restrict = 0;
    t_now += 3000000000ull;   /* past the answers' cache (NH_TTL_NS) */
    addr6_answer = NH6_LOCAL; c0 = n_conn6;
    clear(); syn6(G, far, 81);
    CHECK(n_conn6 == c0 && got_rst(), "the host's own address without ,host: reset");
    g_net_nohost = 0; c0 = n_conn6;
    clear(); syn6(G, far, 82);
    CHECK(n_conn6 == c0 + 1, "the host's own address with ,host: connected");
    addr6_answer = 0; g_net_nohost = 1; c0 = n_conn6;
    clear(); syn6(G, GW, 8080);
    CHECK(n_conn6 == c0 && got_rst(), "the gateway without ,host: reset");
    g_net_nohost = 0;
    clear(); syn6(G, GW, 8080);
    CHECK(n_conn6 == c0 + 1 && !memcmp(last6, loop, 16) && last_port == 8080, "the gateway with ,host: this host's ::1");
    g_net_nohost = 1;
    t_now += 3000000000ull;
    addr6_answer = 0;
    conn6_result = -2; c0 = n_conn6;
    clear(); syn6(G, far, 83);
    CHECK(n_conn6 == c0 + 1 && got_rst(), "no route on the host: reset at once");
    conn6_result = 9; c0 = n_conn6;
    clear(); syn6(LL, far, 84);
    CHECK(n_conn6 == c0 && nout == 0, "TCP from a link-local source: dropped");
    uint8_t other[16];
    a6(other, "fd560000000000000000000000000099");
    clear(); syn6(other, far, 85);
    CHECK(n_conn6 == c0 && nout == 0, "TCP from outside the card's /64: dropped");
}

static void t_udp(void)
{
    uint8_t far[16], ula[16];
    a6(far, "20010db8000000000000000000000001");
    a6(ula, "fc000000000000000000000000000001");
    g_net_nohost = 1; g_net_restrict = 0; send6_result = 1; addr6_answer = 0;
    t_now += 3000000000ull;
    int s0 = n_send6, s4 = n_send4;
    clear(); udp6(G, far, 443, 20);
    CHECK(n_send6 == s0 + 1 && !memcmp(last6, far, 16) && last_port == 443 && nout == 0, "UDP to the outside: host_sock_sendto6()");
    clear(); udp6(G, DNS6, 53, 30);
    CHECK(n_send4 == s4 + 1 && last4 == 0x7F000035u && last_port == 53, "DNS to ::3: to the host's resolver over IPv4");
    clear(); udp6(LL, DNS6, 53, 30);
    CHECK(n_send4 == s4 + 2 && last4 == 0x7F000035u, "DNS to ::3 from the link-local address (the guest's still tentative): forwarded");
    s0 = n_send6;
    clear(); udp6(LL, far, 443, 20);
    CHECK(n_send6 == s0 && nout == 0, "UDP from the link-local address to the outside: dropped");
    g_net_restrict = NET_RESTRICT_INTERNET; s0 = n_send6;
    clear(); udp6(G, ula, 53, 20);
    CHECK(n_send6 == s0 && got_unreach(), "UDP to the LAN with restrict=internet: unreachable, with the packet");
    g_net_restrict = 0; send6_result = -2;
    clear(); udp6(G, far, 443, 20);
    CHECK(got_unreach(), "UDP with no route on the host: unreachable");
    send6_result = 1;
    clear(); udp6(G, GW, 9999, 20);
    CHECK(got_unreach(), "UDP to the gateway without ,host: unreachable");
    g_net_restrict = NET_RESTRICT_ISOLATED; s0 = n_send6; s4 = n_send4;
    clear(); udp6(G, far, 443, 20);
    CHECK(n_send6 == s0 && got_unreach(), "isolated: nothing out");
    clear(); udp6(G, DNS6, 53, 30);
    CHECK(n_send4 == s4, "isolated: DNS not forwarded");
    {   /* isolated + an IPv6 sinkhole: the NAT answers AAAA from ::3 itself */
        NdcCfg dc;
        memset(&dc, 0, sizeof dc);
        char err[200];
        static const char p6[] = "dns=sinkhole:2001:db8::beef";
        CHECK(ndc_parse_opt(&dc, 0, p6, sizeof p6 - 1, err, sizeof err) == 1, "sinkhole option: %s", err);
        ndc_set(0, &dc);
        static const uint8_t qq[] = "\x12\x34\x01\x00\x00\x01\0\0\0\0\0\0\x04some\x07" "example\0\0\x1c\0\x01";
        uint8_t *u = fr + 54;
        uint32_t qn = sizeof qq - 1;
        nu_put16(u, 5353); nu_put16(u + 2, 53); nu_put16(u + 4, (uint16_t)(8 + qn)); u[6] = u[7] = 0;
        memcpy(u + 8, qq, qn);
        clear(); send6(G, DNS6, 17, 64, 0, 8 + qn);
        const uint8_t *r = nout == 1 ? out[0] : NULL, *a = r ? r + 62 : NULL;
        CHECK(r && n_send4 == s4 && out_n[0] == 62 + qn + 28 && r[20] == 17 && !memcmp(r + 22, DNS6, 16) && !memcmp(r + 38, G, 16) &&
              nu_get16(r + 54) == 53 && nu_get16(r + 56) == 5353 && csum_ok(r, out_n[0]) && a[7] == 1 && a[qn + 3] == 28 &&
              a[qn + 12] == 0x20 && a[qn + 26] == 0xbe && a[qn + 27] == 0xef, "isolated: AAAA from the sinkhole, from ::3 (%d frames)", nout);
        ndc_set(0, NULL);
    }
    g_net_restrict = 0;
    /* a datagram longer than its packet */
    s0 = n_send6;
    uint8_t *u = fr + 54;
    nu_put16(u, 5353); nu_put16(u + 2, 443); nu_put16(u + 4, 400); u[6] = u[7] = 0;
    clear(); send6(G, far, 17, 64, 0, 40);
    CHECK(n_send6 == s0 && nout == 0, "UDP length past the packet: dropped");
}

static void t_policy(void)
{
    static const struct { const char *a; int none, internet, hostonly; } t[] = {
        { "20010db8000000000000000000000001", 0, 0, 1 },   /* the internet */
        { "fd000000000000000000000000000001", 0, 1, 1 },   /* ULA */
        { "fc000000000000000000000000000001", 0, 1, 1 },
        { "fe800000000000000000000000000001", 1, 1, 1 },   /* link-local */
        { "fec00000000000000000000000000001", 1, 1, 1 },   /* site-local */
        { "ff020000000000000000000000000001", 1, 1, 1 },   /* multicast */
        { "00000000000000000000000000000001", 1, 1, 1 },   /* ::1 */
        { "00000000000000000000000000000000", 1, 1, 1 },   /* :: */
        { "00000000000000000000ffffc0000207", 1, 1, 1 },   /* ::ffff:192.0.2.7 */
        { "000000000000000000000000c0000207", 1, 1, 1 },   /* ::192.0.2.7 */
        { "2002c000020700000000000000000001", 1, 1, 1 },   /* 6to4 */
        { "20010000000000000000000000000001", 1, 1, 1 },   /* Teredo */
        { "0064ff9b0000000000000000c0000207", 0, 0, 1 },   /* NAT64 of 192.0.2.7 */
        { "0064ff9b00000000000000000a000001", 0, 1, 1 },   /* NAT64 of 10.0.0.1 */
        { "0064ff9b00000000000000007f000001", 1, 1, 1 },   /* NAT64 of 127.0.0.1 */
        { "0064ff9b000100000000000000000001", 0, 1, 1 },   /* local-use NAT64 */
    };
    addr6_answer = 0; g_net_nohost = 0;
    t_now += 3000000000ull;
    for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
        uint8_t a[16];
        a6(a, t[i].a);
        g_net_restrict = 0;
        CHECK(nu_net_blocks6(a) == t[i].none, "%s: no restriction: %d", t[i].a, !t[i].none);
        g_net_restrict = NET_RESTRICT_INTERNET;
        CHECK(nu_net_blocks6(a) == t[i].internet, "%s: restrict=internet: %d", t[i].a, !t[i].internet);
        g_net_restrict = NET_RESTRICT_HOSTONLY;
        CHECK(nu_net_blocks6(a) == t[i].hostonly, "%s: hostonly", t[i].a);
        g_net_restrict = NET_RESTRICT_ISOLATED;
        CHECK(nu_net_blocks6(a) == 1, "%s: isolated", t[i].a);
    }
    uint8_t lan[16];
    a6(lan, "2001db8000000000000000000000ab01");
    t_now += 3000000000ull;   /* past the answers' cache (NH_TTL_NS) */
    addr6_answer = NH6_LAN; g_net_restrict = NET_RESTRICT_INTERNET;
    CHECK(nu_net_blocks6(lan) == 1, "an address on the host's /64: the LAN for restrict=internet");
    g_net_restrict = 0;
    CHECK(nu_net_blocks6(lan) == 0, "... and allowed without it");
    t_now += 3000000000ull;   /* past the answers' cache (NH_TTL_NS) */
    addr6_answer = -1; g_net_nohost = 1;
    CHECK(nu_net_blocks6(lan) == 1, "cannot tell whether it is the host's: refused");
    t_now += 3000000000ull;   /* past the answers' cache (NH_TTL_NS) */
    addr6_answer = 0; g_net_restrict = 0;
}

static void t_option(void)
{
    char err[300];
    NetCard c;
    CHECK(net_parse_card("user,ipv6=off", 0, &c, err, sizeof err), "user,ipv6=off");
    CHECK(!nip6_on(), "ipv6=off: off");
    int r0 = nout;
    rs(255);
    CHECK(nout == r0, "ipv6=off: an RS gets nothing");
    uint8_t far[16];
    a6(far, "20010db8000000000000000000000001");
    int c0 = n_conn6;
    syn6(G, far, 80);
    CHECK(n_conn6 == c0 && nout == r0, "ipv6=off: TCP dropped, unanswered");
    CHECK(net_parse_card("user,ipv6=on", 0, &c, err, sizeof err) && nip6_on(), "user,ipv6=on");
    CHECK(net_parse_card("user", 0, &c, err, sizeof err) && nip6_on(), "on by default");
    CHECK(!net_parse_card("user,ipv6=maybe", 0, &c, err, sizeof err), "ipv6=maybe refused");
    CHECK(!net_parse_card("internal=lab,ipv6=off", 0, &c, err, sizeof err), "ipv6= on an internal network refused");
}

int main(void)
{
    g_net = 1; g_net_virtio = 0;
    net_backend_reset();
    CHECK(nu.ready, "NAT not ready");
    nip6_addr(0, 2, GW); nip6_addr(0, 3, DNS6);
    a6(G, "fd56736c6f7000025054fffe123456aa");
    a6(LL, "fe80000000000000505400fffe123456");
    CHECK(GW[0] == 0xFD && GW[1] == 0x56 && GW[7] == 2 && GW[15] == 2, "card 0's gateway is fd56:736c:6f70:2::2");
    t_parse();
    t_ndp();
    t_tcp();
    t_udp();
    t_policy();
    t_option();
    if (fails) { printf("%d of %d checks failed\n", fails, checks); return 1; }
    printf("%d checks, 0 failed\n", checks);
    return 0;
}
