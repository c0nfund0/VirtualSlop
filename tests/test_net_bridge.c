// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_net_bridge.c - bridged networking (src/net/net_bridge.c, -net
 * bridge,ifname=NAME) without a hypervisor: tests/test_net_bridge.sh.
 *
 *   test_net_bridge            the options and the frame path over a
 *                              stand-in adapter: an AF_UNIX SOCK_SEQPACKET
 *                              pair (one frame per read and write, as a
 *                              tap), driven through src/host/host_posix.c's
 *                              own read and write of the tap
 *   test_net_bridge -tap NAME
 *                              a real TAP device (the .sh makes one in a
 *                              user and network namespace of its own, no
 *                              root): host_posix.c's open refuses a name
 *                              that is no device and a tun device, then
 *                              the card talks ARP and ping with the
 *                              kernel at 192.168.77.1 through it (the
 *                              .sh runs it twice: the second time
 *                              without CAP_NET_ADMIN, the tap this
 *                              user's, as the owner's setup makes it).
 * Checked (stand-in):
 *  - options: bridge,ifname= with model=, mac=, capture=, rate=; without
 *    ifname=, two ifname=, NAT options, bad names, 64 bytes refused; the
 *    card's MAC from -uuid (stable, not the NAT's default); -net none;
 *  - frames both ways, byte for byte; 14 and BRIDGE_FRAME_MAX carried,
 *    13 and BRIDGE_FRAME_MAX + 1 dropped and counted, each way;
 *  - BRIDGE_RX_BUDGET frames per poll, the rest at the next; no room in
 *    the card: frames wait in the adapter, none lost;
 *  - a full adapter queue: frames dropped and counted, never a wait;
 *  - the adapter failing: one log line, the link down, nothing more sent;
 *  - bridge_start() refusing a card it cannot open (vslop must not start),
 *    and with no platform part; stat's line.
 * The frames the card would take are caught (BRIDGE_TO_GUEST).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t tb_mtx;
void plat_lock(void) { pthread_mutex_lock(&tb_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&tb_mtx); }

static int tb_room = 1;
static uint32_t tb_got, tb_len;
static uint8_t tb_last[65536];
static int tb_to_guest(const uint8_t *f, uint32_t n) { tb_got++; tb_len = n; memcpy(tb_last, f, n); return 1; }
#define BRIDGE_TO_GUEST(f, n) tb_to_guest((f), (n))
#define BRIDGE_ROOM()         tb_room
#include "core/vslop_core.h"   /* -Isrc; linked with the machine but net_bridge.c */
#include "net/net_bridge.c"
#include "net/net_rate.h"
#include "net/net_pcap.h"
#include "host/host_posix.c"   /* the tap's open, read and write (hbr_*) */

const int snap_plat_here = SNAP_PLAT_NONE;
void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "test_net_bridge: ");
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
static Regs tb_regs;
void vm_create(void) { g_apic = 1; }
void vm_destroy(void) { }
int cpu_state_get(int cpu, struct CpuState *s) { (void)cpu; (void)s; return 0; }
int cpu_state_set(int cpu, const struct CpuState *s) { (void)cpu; (void)s; return 0; }
void hv_msi(uint64_t addr, uint32_t data) { (void)addr; (void)data; }
void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; (void)addr; (void)data; }
void regs_get(struct Regs *r) { *r = tb_regs; }
void regs_set(const struct Regs *r) { tb_regs = *r; }
int hv_intr_ready(void) { return 1; }
void hv_intr_inject(uint8_t vec) { (void)vec; }
void hv_intr_window(void) { }
void cpu_enter_pm32(uint32_t eip, uint32_t esi, uint32_t gdt_base, uint16_t gdt_limit) { (void)eip; (void)esi; (void)gdt_base; (void)gdt_limit; }
void *host_ram_alloc(uint64_t size) { void *p = calloc(1, (size_t)size); if (!p) die("host_ram_alloc"); return p; }
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size) { (void)id; (void)host; (void)gpa; (void)size; return 1; }
int host_net_init(void) { return 1; }
intptr_t host_tcp_connect(uint32_t ip, uint16_t port) { (void)ip; (void)port; return -1; }
intptr_t host_udp_open(void) { return -1; }
#include "stub_host_net6.h"
int host_sock_send(intptr_t s, const void *p, int n) { (void)s; (void)p; (void)n; return -1; }
int host_sock_recv(intptr_t s, void *p, int n) { (void)s; (void)p; (void)n; return -2; }
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port) { (void)s; (void)p; (void)n; (void)ip; (void)port; return -1; }
void host_sock_shutdown(intptr_t s) { (void)s; }
void host_sock_close(intptr_t s) { close((int)s); }
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n) { (void)s; (void)want; memset(got, 0, (size_t)n); return 0; }
uint32_t host_dns_server(void) { return 0x7F000035u; }
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)ip; (void)icmp; (void)n; return -1; }
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
int host_ping_busy(void) { return 0; }

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ------------------------------------------------------------ the options */
static void test_options(void)
{
    char err[300];
    NetCard c;
    CHECK(net_parse_card("bridge,ifname=vslop0", 1, &c, err, sizeof err) && bridge_on(1) && !strcmp(bridge_name(1), "vslop0") && c.virtio, "bridge,ifname=vslop0: %s", err);
    CHECK(net_parse_card("bridge,model=e1000e,ifname=Ethernet 3,mac=52:54:00:aa:bb:cc,capture=x.pcap,rate=10M", 2, &c, err, sizeof err) &&
          !strcmp(bridge_name(2), "Ethernet 3") && !c.virtio && c.has_mac && nr_get(2, NR_IN) == 10000000, "every option a bridge takes: %s", err);
    ncap_set(2, NULL, 0);
    net_cards[2] = c;   /* as nic_option() keeps it */
    CHECK(net_parse_card("bridge,ifname={4D36E972-E325-11CE-BFC1-08002BE10318}", 3, &c, err, sizeof err), "a GUID: %s", err);
    static const char *bad[] = { "bridge", "bridge,", "bridge,model=virtio", "bridge,ifname=", "bridge,ifname=a/b", "bridge,ifname=a\\b",
                                 "bridge,ifname= lead", "bridge,ifname=trail ", "bridge,ifname=a,host", "bridge,ifname=a,restrict=isolated",
                                 "bridge,ifname=a,dns=sinkhole:1.2.3.4", "bridge,ifname=a,ipv6=off", "bridge,ifname=a,ifname=b", "bridge,ifname=a\x1b[2J",
                                 "bridge,ifname=0123456789012345678901234567890123456789012345678901234567890123", "bridgex,ifname=a", "bridge,ifname=a,rate=1" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        err[0] = 0;
        int r = net_parse_card(bad[i], 3, &c, err, sizeof err);
        CHECK(!r && (err[0] || !strcmp(bad[i], "bridgex,ifname=a")), "%s refused (%s)", bad[i], err);
    }
    CHECK(net_parse_card("bridge,ifname=012345678901234567890123456789012345678901234567890123456789012", 3, &c, err, sizeof err), "63 bytes: %s", err);
    /* the MAC: from -uuid, the same each time, not 52:54:00:12:34:5X */
    for (int i = 0; i < 16; i++) g_uuid[i] = (uint8_t)(i * 17 + 1);
    net_nextra = 3;
    uint8_t m1[6], m2[6];
    net_card_mac(1, m1); net_card_mac(1, m2);
    CHECK(!memcmp(m1, m2, 6) && m1[0] == 0x52 && m1[1] == 0x54 && !m1[2] && memcmp(m1 + 3, "\x12\x34\x57", 3), "bridged MAC %02x:%02x:%02x", m1[3], m1[4], m1[5]);
    net_card_mac(2, m2);
    CHECK(!memcmp(m2, "\x52\x54\x00\xaa\xbb\xcc", 6), "mac= wins");
    net_nextra = 0;
    for (int i = 1; i < 4; i++) { bridge_set(i, NULL, 0, NULL, 0); nr_set(i, 0, 0); }
    CHECK(net_option("bridge,ifname=br-tap") && bridge_on(0) && g_net, "-net bridge");
    CHECK(net_option("none") && !bridge_on(0), "-net none: not bridged");
}

/* ------------------------------------------------- the stand-in adapter */
static int sp[2];   /* sp[0]: the "adapter" vslop holds; sp[1]: the LAN */
static int sp_fail_open;
static intptr_t sp_open(const char *name, char *err, size_t errn)
{
    if (sp_fail_open) { snprintf(err, errn, "stand-in refuses %s", name); return -1; }
    return sp[0];
}
static void sp_close(intptr_t h) { (void)h; }
static const BridgeHost sp_host = { sp_open, hbr_read, hbr_write, sp_close };
static void frame(uint8_t *f, uint32_t n, uint32_t seed) { for (uint32_t i = 0; i < n; i++) f[i] = (uint8_t)(seed + i * 13u); }
static int lan_read(uint8_t *b, uint32_t n) { ssize_t k = recv(sp[1], b, n, MSG_DONTWAIT); return k < 0 ? -1 : (int)k; }

static void test_frames(void)
{
    static uint8_t f[BRIDGE_FRAME_MAX + 2], g[BRIDGE_FRAME_MAX + 2];
    char err[600];
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sp) == 0, "socketpair");
    int big = 4 << 20;
    setsockopt(sp[1], SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    setsockopt(sp[0], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    NetCard c;
    CHECK(net_parse_card("bridge,ifname=stand-in", 1, &c, err, sizeof err), "card 1");
    /* no platform part / an adapter that will not open: refused */
    bridge_host = NULL;
    CHECK(!bridge_start(err, sizeof err) && strstr(err, "no bridged networking"), "no platform part: %s", err);
    bridge_host = &sp_host;
    sp_fail_open = 1;
    CHECK(!bridge_start(err, sizeof err) && strstr(err, "bridge,ifname=stand-in: stand-in refuses stand-in"), "open refused: %s", err);
    CHECK(!bridge_active(), "nothing open");
    sp_fail_open = 0;
    CHECK(bridge_start(err, sizeof err) && bridge_active(), "started: %s", err);
    LOCK();
    /* guest -> LAN: exact, the bounds */
    uint32_t lens[] = { 14, 60, 1514, BRIDGE_FRAME_MAX };
    for (unsigned i = 0; i < 4; i++) {
        frame(f, lens[i], i);
        bridge_tx(1, f, lens[i]);
        int k = lan_read(g, sizeof g);
        CHECK(k == (int)lens[i] && !memcmp(f, g, lens[i]), "guest frame of %u bytes on the LAN: %d", lens[i], k);
    }
    bridge_tx(1, f, 13); bridge_tx(1, f, BRIDGE_FRAME_MAX + 1);
    CHECK(lan_read(g, sizeof g) < 0 && bc[1].tx_bad == 2, "13 and MAX+1 not sent (tx_bad %llu)", (unsigned long long)bc[1].tx_bad);
    /* LAN -> guest */
    for (unsigned i = 0; i < 4; i++) {
        frame(f, lens[i], 100 + i);
        send(sp[1], f, lens[i], 0);
        tb_got = 0;
        bridge_poll(1);
        CHECK(tb_got == 1 && tb_len == lens[i] && !memcmp(tb_last, f, lens[i]), "LAN frame of %u bytes to the guest", lens[i]);
    }
    send(sp[1], f, 13, 0); send(sp[1], f, BRIDGE_FRAME_MAX + 1, 0); send(sp[1], f, 60, 0);
    tb_got = 0;
    bridge_poll(1);
    CHECK(tb_got == 1 && tb_len == 60 && bc[1].rx_bad == 2, "13 and MAX+1 dropped, the next one taken (rx_bad %llu)", (unsigned long long)bc[1].rx_bad);
    /* the budget, and no room */
    for (int i = 0; i < 300; i++) { frame(f, 64, (uint32_t)i); send(sp[1], f, 64, 0); }
    tb_got = 0;
    bridge_poll(1);
    CHECK(tb_got == BRIDGE_RX_BUDGET, "one poll: %u", tb_got);
    tb_room = 0;
    bridge_poll(1);
    CHECK(tb_got == BRIDGE_RX_BUDGET, "no room: none taken");
    tb_room = 1;
    bridge_poll(1);
    frame(f, 64, 299);
    CHECK(tb_got == 300 && !memcmp(tb_last, f, 64), "the rest after the room came back: %u", tb_got);
    /* a full queue: dropped and counted, no wait */
    uint64_t t0 = host_ns(), sent = bc[1].tx;
    for (int i = 0; i < 20000 && !bc[1].tx_full; i++) bridge_tx(1, f, 1514);
    CHECK(bc[1].tx_full > 0 && bc[1].tx > sent && host_ns() - t0 < 5000000000ull, "full: %llu dropped", (unsigned long long)bc[1].tx_full);
    while (lan_read(g, sizeof g) >= 0) { }
    char st[1024];
    UNLOCK();
    bridge_stat(st, sizeof st);
    CHECK(strstr(st, "bridge card 1: stand-in, up; in 305 frames") && strstr(st, "(2 bad,") && strstr(st, "dropped: queue full"), "stat: %s", st);
    LOCK();
    /* the adapter failing: the LAN side closed (a write fails) */
    close(sp[1]);
    bridge_tx(1, f, 60);
    CHECK(bc[1].failed, "write failed: link down");
    uint64_t tx = bc[1].tx;
    bridge_tx(1, f, 60); bridge_poll(1);
    CHECK(bc[1].tx == tx, "nothing more after the failure");
    UNLOCK();
    bridge_stat(st, sizeof st);
    CHECK(strstr(st, "stand-in, failed"), "stat: %s", st);
    bridge_exit();
    CHECK(!bridge_active(), "closed at exit");
    close(sp[0]);
}

/* -------------------------------------------------------- a real tap */
static const uint8_t g_mac[6] = { 0x52, 0x54, 0x00, 0x77, 0x00, 0x02 };
static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static uint16_t ck(const uint8_t *p, uint32_t n)
{
    uint32_t s = 0;
    for (uint32_t i = 0; i + 1 < n; i += 2) s += (uint32_t)(p[i] << 8 | p[i + 1]);
    if (n & 1) s += (uint32_t)p[n - 1] << 8;
    while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)~s;
}
/* wait up to 3 s for a frame of ethertype type (and, for IPv4, protocol proto) */
static int tap_wait(int card, uint16_t type, int proto)
{
    for (int k = 0; k < 3000; k++) {
        tb_got = 0;
        LOCK(); bridge_poll(card); UNLOCK();
        if (tb_got && tb_len >= 14 && (tb_last[12] << 8 | tb_last[13]) == type && (proto < 0 || (tb_len >= 34 && tb_last[23] == proto))) return 1;
        if (!tb_got) usleep(1000);
    }
    return 0;
}
static void test_tap(const char *name)
{
    char err[600];
    intptr_t h = hbr_open("nosuch-vslop9", err, sizeof err);
    CHECK(h == -1 && strstr(err, "no such network interface") && strstr(err, "ip tuntap add"), "no such device: %s", err);
    h = hbr_open("lo", err, sizeof err);
    CHECK(h == -1 && strstr(err, "not a TAP device"), "lo refused: %s", err);
    h = hbr_open("0123456789abcdef", err, sizeof err);
    CHECK(h == -1 && strstr(err, "at most 15"), "16 characters refused: %s", err);
    NetCard c;
    char opt[100];
    snprintf(opt, sizeof opt, "bridge,ifname=%s", name);
    CHECK(net_parse_card(opt, 1, &c, err, sizeof err), "%s", opt);
    bridge_host = &host_bridge;
    CHECK(bridge_start(err, sizeof err), "open %s: %s", name, err);
    if (fails) return;
    /* ARP: who has 192.168.77.1? tell 192.168.77.2 */
    uint8_t f[98];
    memset(f, 0xFF, 6); memcpy(f + 6, g_mac, 6); put16(f + 12, 0x0806);
    uint8_t *a = f + 14;
    put16(a, 1); put16(a + 2, 0x0800); a[4] = 6; a[5] = 4; put16(a + 6, 1);
    memcpy(a + 8, g_mac, 6); memcpy(a + 14, "\xC0\xA8\x4D\x02", 4); memset(a + 18, 0, 6); memcpy(a + 24, "\xC0\xA8\x4D\x01", 4);
    memset(f + 42, 0, 18);
    LOCK(); bridge_tx(1, f, 60); UNLOCK();
    int got = tap_wait(1, 0x0806, -1);
    CHECK(got && (tb_last[20] << 8 | tb_last[21]) == 2 && !memcmp(tb_last, g_mac, 6) && !memcmp(tb_last + 28, "\xC0\xA8\x4D\x01", 4), "the kernel's ARP reply came through the tap");
    uint8_t hmac[6];
    memcpy(hmac, tb_last + 22, 6);
    /* ping 192.168.77.1 */
    memcpy(f, hmac, 6); memcpy(f + 6, g_mac, 6); put16(f + 12, 0x0800);
    uint8_t *ip = f + 14;
    memset(ip, 0, 20);
    ip[0] = 0x45; put16(ip + 2, 84); put16(ip + 4, 77); ip[8] = 64; ip[9] = 1;
    memcpy(ip + 12, "\xC0\xA8\x4D\x02", 4); memcpy(ip + 16, "\xC0\xA8\x4D\x01", 4);
    put16(ip + 10, ck(ip, 20));
    uint8_t *ic = ip + 20;
    memset(ic, 0, 64);
    ic[0] = 8; put16(ic + 4, 0x7653); put16(ic + 6, 1);
    for (int i = 8; i < 64; i++) ic[i] = (uint8_t)i;
    put16(ic + 2, ck(ic, 64));
    LOCK(); bridge_tx(1, f, 98); UNLOCK();
    got = tap_wait(1, 0x0800, 1);
    CHECK(got && tb_len >= 98 && tb_last[34] == 0 && (tb_last[38] << 8 | tb_last[39]) == 0x7653 && !memcmp(tb_last + 42, ic + 8, 56), "the echo reply came back through the tap");
    char st[512];
    bridge_stat(st, sizeof st);
    printf("%s", st);
    bridge_exit();
}

int main(int argc, char **argv)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&tb_mtx, &ma);
    signal(SIGPIPE, SIG_IGN);   /* the stand-in is a socket; a tap never raises it */
    if (argc >= 3 && !strcmp(argv[1], "-tap")) {
        test_tap(argv[2]);
        printf("tap: %d checks, %d failed\n", checks, fails);
        return fails ? 1 : 0;
    }
    test_options();
    test_frames();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
