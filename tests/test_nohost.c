// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * test_nohost.c - `-net user,nohost` (src/net_nohost.h) without a hypervisor:
 * the NAT (src/net_user.h) is handed guest frames - TCP SYNs, UDP datagrams,
 * ICMP echo requests - and a stub platform records what reaches the host's
 * sockets. host_addr_is_local() is the real one from src/host_posix.h.
 *
 * Checked, without and with nohost:
 *  - TCP to 10.0.2.2 (the host's 127.0.0.1), to a LAN address of this
 *    machine, to 127.0.0.1 itself, and to an outside address
 *  - UDP to the same, and DNS to 10.0.2.3 (always allowed)
 *  - ping to this machine's LAN address and to an outside address
 *  - the address cache: the same answer twice, and an expired entry asked again
 */
#define _GNU_SOURCE
#include <ifaddrs.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LOCK()   ((void)0)
#define UNLOCK() ((void)0)
typedef int atom_t;
static inline atom_t tn_xchg(volatile atom_t *p, atom_t v) { atom_t o = *p; *p = v; return o; }
#define ATOM_XCHG(p, v) tn_xchg((p), (v))
typedef struct { uint16_t Selector; uint64_t Base; } SegReg;
typedef int HostFile;

#include "../src/vslop_core.h"
#include "../src/host_fs_posix.h"   /* -share (dev_virtiofs.h) */
#include "../src/host_posix.h"

static void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "test_nohost: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
static void kick(void) { }
static uint64_t tn_now = 1000000000ull;
static uint64_t host_ns(void) { return tn_now += 1000; }
static void host_time(HostTime *t) { HostTime h = { 2026, 12, 17, 4, 12, 34, 56 }; *t = h; }
static void host_sleep_ms(uint32_t ms) { (void)ms; }
static int host_open(HostFile *f, const char *path, int rw, int *ro) { (void)f; (void)path; (void)rw; (void)ro; return 0; }
static uint64_t host_size(HostFile f) { (void)f; return 0; }
static int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
static int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
static void host_close(HostFile f) { (void)f; }
static int host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx) { (void)dir; (void)fn; (void)ctx; return -1; }
static int host_path_exists(const char *path) { (void)path; return 0; }
static int host_save_file(const char *path, const void *p, uint32_t n) { (void)path; (void)p; (void)n; return 1; }
static Regs tn_regs;
static void vm_create(void) { g_apic = 1; }
static void vm_destroy(void) { }
/* snapshots' per-vCPU state (vslop_snap.h): not used by this test */
static int cpu_state_get(int cpu, struct CpuState *s) { (void)cpu; (void)s; return 0; }
static int cpu_state_set(int cpu, const struct CpuState *s) { (void)cpu; (void)s; return 0; }
static void hv_msi(uint64_t addr, uint32_t data) { (void)addr; (void)data; }
static void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; (void)addr; (void)data; }
static void regs_get(struct Regs *r) { *r = tn_regs; }
static void regs_set(const struct Regs *r) { tn_regs = *r; }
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

/* What reached the host: the last address and how many calls. */
static int n_connect, n_sendto, n_ping;
static uint32_t last_ip;
static int host_net_init(void) { return 1; }
static intptr_t host_tcp_connect(uint32_t ip, uint16_t port) { (void)port; n_connect++; last_ip = ip; return -1; }
static intptr_t host_udp_open(void) { return 7; }
static int host_sock_send(intptr_t s, const void *p, int n) { (void)s; (void)p; (void)n; return -1; }
static int host_sock_recv(intptr_t s, void *p, int n) { (void)s; (void)p; (void)n; return -1; }
static int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port)
{ (void)s; (void)p; (void)port; n_sendto++; last_ip = ip; return n; }
static int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
static void host_sock_shutdown(intptr_t s) { (void)s; }
static void host_sock_close(intptr_t s) { (void)s; }
static int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n) { (void)s; (void)want; memset(got, 0, (size_t)n); return 0; }
static uint32_t host_dns_server(void) { return 0x7F000035u; }   /* 127.0.0.53, as systemd-resolved */
static int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)icmp; (void)n; n_ping++; last_ip = ip; return 0; }
static int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
static int host_ping_busy(void) { return 0; }

/* ------------------------------------------------------ the guest's frames */
static uint8_t fr[1514];
static uint32_t frame(uint32_t dst, uint8_t proto, uint32_t plen)
{
    memset(fr, 0, 34);
    memcpy(fr, nu_mac, 6);
    static const uint8_t gm[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    memcpy(fr + 6, gm, 6);
    nu_put16(fr + 12, 0x0800);
    uint8_t *ip = fr + 14;
    ip[0] = 0x45; nu_put16(ip + 2, 20 + plen); ip[8] = 64; ip[9] = proto;
    nu_put32(ip + 12, NU_GUEST); nu_put32(ip + 16, dst);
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
static void udp(uint32_t dst, uint16_t port)
{
    uint8_t *u = fr + 34;
    nu_put16(u, 5000); nu_put16(u + 2, port); nu_put16(u + 4, 12); nu_put16(u + 6, 0);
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

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* One destination: does each kind of traffic reach the host? */
static void expect(const char *what, uint32_t dst, int tcp_ok, int udp_ok, int ping_ok)
{
    int c = n_connect, s = n_sendto, p = n_ping;
    syn(dst, 5555);
    CHECK((n_connect - c) == tcp_ok, "%s: TCP %s (nohost %d)", what, tcp_ok ? "should connect" : "should be refused", g_net_nohost);
    CHECK(nu.tcp.live == 0, "%s: no TCP record may stay (connect stub fails)", what);
    udp(dst, 9999);
    CHECK((n_sendto - s) == udp_ok, "%s: UDP %s (nohost %d)", what, udp_ok ? "should be sent" : "should be dropped", g_net_nohost);
    if (ping_ok >= 0) {
        echo(dst);
        CHECK((n_ping - p) == ping_ok, "%s: ping %s (nohost %d)", what, ping_ok ? "should go out" : "should be dropped", g_net_nohost);
    }
}

int main(void)
{
    g_net = 1; g_net_virtio = 0;   /* these drive the e1000e (virtio-net is the default since 2026-12-18) */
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
    if (ifs) freeifaddrs(ifs);
    const uint32_t outside = 0xC0000207u;   /* 192.0.2.7, TEST-NET-1: never local */

    CHECK(host_addr_is_local(0x7F000001u) == 1, "127.0.0.1 should be local");
    CHECK(host_addr_is_local(outside) == 0, "192.0.2.7 should not be local");
    if (lan) CHECK(host_addr_is_local(lan) == 1, "%08x (an interface address) should be local", lan);

    /* without nohost: 10.0.2.2 is the host's loopback, everything else goes out */
    g_net_nohost = 0;
    expect("10.0.2.2", NU_GW, 1, 1, -1);
    CHECK(last_ip == 0x7F000001u, "10.0.2.2 maps to 127.0.0.1, not %08x", last_ip);
    expect("127.0.0.1", 0x7F000001u, 0, 0, 1);   /* net_user.h refuses 127/8 for TCP and UDP */
    expect("outside", outside, 1, 1, 1);
    if (lan) expect("LAN address", lan, 1, 1, 1);

    /* with nohost */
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

    if (fails) { printf("%d check(s) failed\n", fails); return 1; }
    printf("ok: nohost refuses 10.0.2.2, 127/8 and %s; DNS and outside addresses pass\n",
           lan ? "this machine's LAN address" : "(no LAN address here)");
    return 0;
}
