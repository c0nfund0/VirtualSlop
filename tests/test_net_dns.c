// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_net_dns.c - DNS control in the NAT (src/net/net_dnsctl.c,
 * net_dns.c) without a hypervisor:
 *  - the hosts-file parser on good and hostile files: every bound (1 MB,
 *    10000 names, labels of 63, names of 253), bad addresses and names,
 *    NUL bytes, IPv6 lines (checked, left out), duplicates (the first
 *    wins), the line number in the error;
 *  - lookups: exact before wildcard, the longest wildcard first, a
 *    wildcard never matching its own domain, block;
 *  - through the NAT (net_user.c built here, its frames to the guest
 *    caught): the precedence hosts > sinkhole > resolver (or NXDOMAIN when
 *    isolated), AAAA and other types, block and 0.0.0.0, malformed and odd
 *    names answered here (not forwarded) once DNS control is on, nothing
 *    changed without it;
 *  - redirect=: parsing and its bounds, a guest's TCP and UDP to IP:PORT
 *    reaching 127.0.0.1:HOSTPORT with restrict=isolated and no host
 *    access, other ports still refused, replies coming back from IP:PORT;
 *  - dns-log: the file's lines for each source (hosts, sinkhole, nat,
 *    isolated, resolver with its reply matched by port and ID, no-reply
 *    after 5 s), names with odd bytes escaped (the file stays printable),
 *    the rate (a flood counted and noted, not written), the size cap (one
 *    log line), the default file in the capture folder, a link refused,
 *    `dns log`'s text and stat's line;
 *  - `dns reload`: new entries used; a broken file keeps the old ones;
 *    reloads on another thread while the "vCPU" asks (the table swapped
 *    under the device lock). The script runs the log's and the reload's
 *    threads under TSan too ("race").
 * tests/test_net_dns.sh.
 */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

/* what the NAT sends the guest, kept for the test */
static int td_out(const uint8_t *f, uint32_t n);
#define NU_TO_GUEST(f, n) td_out((f), (n))

#include "core/vslop_core.h"   /* -Isrc; linked with the machine but net_user.c, and src/host/host_fs_posix.c */
#include "net/net_user.c"      /* built here, with NU_TO_GUEST above */
#include "net/net_dns.h"
#include "net/net_dnsctl.h"
#include "net/net_dnslog.h"
#include "net/net_pcap.h"
#include "core/capture.h"
#include <dirent.h>
#define host_thread host_thread_real
#include "host/host_posix.c"   /* built here, without its host_thread() */
#undef host_thread
#include <pthread.h>
static pthread_mutex_t td_mtx;   /* the device lock: recursive, as the platforms' */
void plat_lock(void) { pthread_mutex_lock(&td_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&td_mtx); }
const int snap_plat_here = SNAP_PLAT_NONE;
/* the NAT's sends on the "vCPU"; the dns-log writer a real thread */
int host_thread(void (*fn)(void *), void *arg) { return fn == nu_sender_main ? 0 : host_thread_real(fn, arg); }

void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "test_net_dns: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
void kick(void) { }
int cpu_state_get(int cpu, struct CpuState *s) { (void)cpu; (void)s; return 0; }
int cpu_state_set(int cpu, const struct CpuState *s) { (void)cpu; (void)s; return 0; }
static uint64_t td_now = 1000000000ull;
uint64_t host_ns(void) { return td_now += 1000; }
void host_time(HostTime *t) { HostTime h = { 2026, 12, 20, 0, 12, 34, 56 }; *t = h; }
void host_sleep_ms(uint32_t ms) { (void)ms; }
/* real files: the hosts files */
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    int fd = open(path, rw ? O_RDWR : O_RDONLY);
    if (fd < 0) return 0;
    *f = fd;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat((int)f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return pread((int)f, buf, n, (off_t)off) == (ssize_t)n; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { return pwrite((int)f, buf, n, (off_t)off) == (ssize_t)n; }
void host_close(HostFile f) { close((int)f); }
int host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx) { (void)dir; (void)fn; (void)ctx; return -1; }
int host_path_exists(const char *path) { struct stat st; return lstat(path, &st) == 0; }
#include "stub_host_disk.h"   /* host_io_error, host_free_space, host_punch, ... */
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx) { (void)cb; (void)ctx; (void)path; (void)v; (void)nv; return 1; }
static Regs td_regs;
void vm_create(void) { g_apic = 1; }
void vm_destroy(void) { }
void hv_msi(uint64_t addr, uint32_t data) { (void)addr; (void)data; }
void hv_msi_pin(int pin, uint64_t addr, uint32_t data) { (void)pin; (void)addr; (void)data; }
void regs_get(struct Regs *r) { *r = td_regs; }
void regs_set(const struct Regs *r) { td_regs = *r; }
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

/* ------------------------------------------- the host side, recorded */
static int n_connect, n_sendto, n_udp_open;
static uint32_t last_ip;
static uint16_t last_port;
/* one datagram the "host" has for the guest's UDP socket */
static uint8_t rx_data[1500]; static int rx_len; static uint32_t rx_ip; static uint16_t rx_port;   /* (none: see test_redirect) */
int host_net_init(void) { return 1; }
intptr_t host_tcp_connect(uint32_t ip, uint16_t port) { n_connect++; last_ip = ip; last_port = port; return -1; }
intptr_t host_udp_open(void) { n_udp_open++; return 7; }
#include "stub_host_net6.h"   /* IPv6 sockets: none */
int host_sock_send(intptr_t s, const void *p, int n) { (void)s; (void)p; (void)n; return -1; }
int host_sock_recv(intptr_t s, void *p, int n) { (void)s; (void)p; (void)n; return -1; }
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port)
{ (void)s; (void)p; n_sendto++; last_ip = ip; last_port = port; return n; }
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port)
{
    (void)s;
    if (!rx_len || rx_len > n) return -1;
    memcpy(p, rx_data, (size_t)rx_len);
    *ip = rx_ip; *port = rx_port;
    int k = rx_len;
    rx_len = 0;
    return k;
}
void host_sock_shutdown(intptr_t s) { (void)s; }
void host_sock_close(intptr_t s) { (void)s; }
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n)
{
    int k = 0;
    for (int i = 0; i < n; i++) { got[i] = (uint8_t)(s[i] == 7 && rx_len ? want[i] & 1 : 0); k += got[i] != 0; }
    return k;
}
static uint32_t td_dns = 0x7F000035u;   /* 127.0.0.53; 0 = the host has none (offline) */
uint32_t host_dns_server(void) { return td_dns; }
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)ip; (void)icmp; (void)n; return -1; }
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
int host_ping_busy(void) { return 0; }

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ------------------------------------------- the guest */
static uint8_t out_f[2048]; static uint32_t out_n; static int out_count;
static int td_out(const uint8_t *f, uint32_t n)
{
    if (n <= sizeof out_f) { memcpy(out_f, f, n); out_n = n; }
    out_count++;
    return 1;
}
static uint8_t fr[1600];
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
static void udp_to(uint32_t dst, uint16_t sport, uint16_t dport, const uint8_t *d, uint32_t n)
{
    uint8_t *u = fr + 34;
    nu_put16(u, sport); nu_put16(u + 2, dport); nu_put16(u + 4, 8 + n); nu_put16(u + 6, 0);
    memcpy(u + 8, d, n);
    net_backend_tx(fr, frame(dst, 17, 8 + n));
}
static void syn_to(uint32_t dst, uint16_t port)
{
    static uint16_t sport = 40000;
    uint8_t *t = fr + 34;
    memset(t, 0, 20);
    nu_put16(t, sport++); nu_put16(t + 2, port); nu_put32(t + 4, 1000);
    t[12] = 5 << 4; t[13] = TH_SYN; nu_put16(t + 14, 65535);
    net_backend_tx(fr, frame(dst, 6, 20));
}
/* A query for name (dots) of type qtype. */
static uint32_t query(uint8_t *q, uint16_t id, const char *name, uint16_t qtype)
{
    memset(q, 0, 12);
    nu_put16(q, id); q[2] = 1; nu_put16(q + 4, 1);
    uint32_t i = 12;
    for (const char *p = name; *p; ) {
        size_t l = strcspn(p, ".");
        q[i++] = (uint8_t)l; memcpy(q + i, p, l); i += (uint32_t)l;
        p += l; if (*p) p++;
    }
    q[i++] = 0;
    nu_put16(q + i, qtype); nu_put16(q + i + 2, 1);
    return i + 4;
}
/* The guest asks the NAT's DNS; what came back: -1 nothing (forwarded or
 * dropped), else the RCODE, with the A record's address in *ip (*has). */
static uint16_t ask_id = 100;   /* the last query's ID */
static NdnsAddr ask_ad;          /* the last answer's addresses (AAAA: ask_ad.ip6) */
static int ask(const char *name, uint16_t qtype, uint32_t *ip, int *has)
{
    uint16_t id = ++ask_id;
    uint8_t q[600];
    uint32_t n = query(q, id, name, qtype);
    int before = out_count;
    *has = 0; *ip = 0;
    udp_to(NU_DNS, 5353, 53, q, n);
    if (out_count == before) return -1;
    const uint8_t *a = out_f + 42;
    uint32_t an = out_n - 42;
    uint16_t rid; unsigned rc;
    if (nu_get16(out_f + 34) != 53 || !net_dns_reply(a, an, &rid, &rc, &ask_ad) || rid != id) return -2;
    *ip = ask_ad.ip4; *has = ask_ad.has4 || ask_ad.has6;
    return (int)rc;
}

/* ------------------------------------------- files */
static const char *dir;
static char *in_dir(const char *name)
{
    static char b[8][1024];
    static int k;
    char *p = b[k++ & 7];
    snprintf(p, sizeof b[0], "%s/%s", dir, name);
    return p;
}
static void put_file(const char *path, const char *s, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0 || write(fd, s, n) != (ssize_t)n) die("cannot write %s", path);
    close(fd);
}

/* ------------------------------------------- the parser */
static NdcHosts *parse(const char *s, uint32_t *v6, uint32_t *dups, char *err)
{
    return ndc_hosts_parse(s, strlen(s), v6, dups, err, 300);
}
static void expect_bad(const char *s, const char *why_part, const char *what)
{
    uint32_t v6, d;
    char err[300];
    NdcHosts *h = parse(s, &v6, &d, err);
    CHECK(!h && strstr(err, why_part), "%s: refused with \"%s\" (got %s: %s)", what, why_part, h ? "accepted" : "refused", err);
    ndc_hosts_free(h);
}
static void test_parser(void)
{
    uint32_t v6, d;
    NdnsAddr ad;
    char err[300];
    static const char good[] =
        "# a hosts file\r\n"
        "127.0.0.1\tlocalhost  LocalHost.Localdomain.\r\n"
        "93.184.216.34 example.com www.example.com # a comment\n"
        "\n   \t \n"
        "10.9.8.7 *.test.example\n"
        "10.9.8.8 *.deep.test.example\n"
        "10.9.8.9 exact.deep.test.example\n"
        "block ads.example.com *.tracker.example\n"
        "0.0.0.0 null.example\n"
        "::1 ip6-localhost ip6-loopback\n"
        "fe80::1%lo0 link6\n"
        "2001:db8::10.1.2.3 mapped6\n"
        "2001:DB8:0:0:1::7 example.com dual6\n"     /* example.com gets an IPv6 address too */
        "2001:db8::8 example.com\n"                 /* a second IPv6 address: a duplicate */
        "::ffff:1.2.3.4 ads.example.com\n"          /* an address for a block entry: a duplicate */
        "1.1.1.1 example.com\n"                     /* a duplicate: the first wins */
        "1.2.3.4 a_b-c.x";                          /* no newline at the end */
    NdcHosts *h = parse(good, &v6, &d, err);
    CHECK(h != NULL, "the good file: %s", err);
    if (!h) return;
    CHECK(ndc_hosts_count(h) == 15 && v6 == 1 && d == 3, "names %u (want 15), IPv6 %u (want 1), duplicates %u (want 3)", ndc_hosts_count(h), v6, d);
    CHECK(ndc_hosts_find(h, "localhost.localdomain", 21, &ad) == 1 && ad.ip4 == 0x7F000001u, "upper case and a trailing dot");
    CHECK(ndc_hosts_find(h, "example.com", 11, &ad) == 1 && ad.ip4 == 0x5DB8D822u, "the first entry wins");
    CHECK(ndc_hosts_find(h, "a.test.example", 14, &ad) == 1 && ad.ip4 == 0x0A090807u, "a wildcard");
    CHECK(ndc_hosts_find(h, "x.y.test.example", 16, &ad) == 1 && ad.ip4 == 0x0A090807u, "a wildcard, two labels deep");
    CHECK(ndc_hosts_find(h, "test.example", 12, &ad) == 0, "a wildcard does not match its own domain");
    CHECK(ndc_hosts_find(h, "z.deep.test.example", 19, &ad) == 1 && ad.ip4 == 0x0A090808u, "the longer wildcard first");
    CHECK(ndc_hosts_find(h, "exact.deep.test.example", 23, &ad) == 1 && ad.ip4 == 0x0A090809u, "an exact name before a wildcard");
    CHECK(ndc_hosts_find(h, "ads.example.com", 15, &ad) == 2, "block");
    CHECK(ndc_hosts_find(h, "q.tracker.example", 17, &ad) == 2, "a blocked wildcard");
    CHECK(ndc_hosts_find(h, "null.example", 12, &ad) == 1 && ad.ip4 == 0, "0.0.0.0");
    static const uint8_t lo6[16] = { [15] = 1 }, ex6[16] = { 0x20, 0x01, 0x0d, 0xb8, [9] = 1, [15] = 7 },
                         m6[16] = { 0x20, 0x01, 0x0d, 0xb8, [12] = 10, 1, 2, 3 };
    CHECK(ndc_hosts_find(h, "ip6-localhost", 13, &ad) == 1 && ad.has6 && !ad.has4 && !memcmp(ad.ip6, lo6, 16), "an IPv6 entry: ::1");
    CHECK(ndc_hosts_find(h, "example.com", 11, &ad) == 1 && ad.has4 && ad.has6 && !memcmp(ad.ip6, ex6, 16), "one address of each family (the first IPv6 one)");
    CHECK(ndc_hosts_find(h, "mapped6", 7, &ad) == 1 && ad.has6 && !memcmp(ad.ip6, m6, 16), "an IPv4 tail");
    CHECK(ndc_hosts_find(h, "link6", 5, &ad) == 0, "a %%zone left out");
    CHECK(ndc_hosts_find(h, "ads.example.com", 15, &ad) == 2, "block stays block");
    CHECK(ndc_hosts_find(h, "localhost", 9, &ad) == 1 && ad.has4 && !ad.has6, "an IPv4 entry has no IPv6 address");
    CHECK(ndc_hosts_find(h, "a_b-c.x", 7, &ad) == 1, "underscore and dash; no final newline");
    CHECK(ndc_hosts_find(h, "nope.example", 12, &ad) == 0 && ndc_hosts_find(NULL, "x", 1, &ad) == 0, "no entry");
    ndc_hosts_free(h);
    h = parse("", &v6, &d, err);
    CHECK(h && ndc_hosts_count(h) == 0, "an empty file: %s", err);
    ndc_hosts_free(h);

    expect_bad("1.2.3 x\n", "line 1: not an IPv4", "three numbers");
    expect_bad("# ok\n256.1.1.1 x\n", "line 2: not an IPv4", "256");
    expect_bad("1.2.3.4.5 x\n", "not an IPv4", "five numbers");
    expect_bad("0001.1.1.1 x\n", "not an IPv4", "four digits");
    expect_bad("1.2.3.4x y\n", "not an IPv4", "a letter after");
    expect_bad("-1.2.3.4 y\n", "not an IPv4", "a sign");
    expect_bad("1.2.3.4\n", "line 1: an address with no name", "no name");
    expect_bad("block # nothing\n", "an address with no name", "block alone");
    expect_bad("1.2.3.4 a..b\n", "line 1: name 1: not a host name", "an empty label");
    expect_bad("1.2.3.4 ok .a\n", "line 1: name 2: not a host name", "a leading dot");
    expect_bad("1.2.3.4 *\n", "not a host name", "a bare *");
    expect_bad("1.2.3.4 *.\n", "not a host name", "*. alone");
    expect_bad("1.2.3.4 a.*.b\n", "not a host name", "* inside");
    expect_bad("1.2.3.4 x*y\n", "not a host name", "* in a label");
    expect_bad("1.2.3.4 \x01name\n", "not a host name", "a control byte");
    expect_bad("1.2.3.4 n\xc3\xa4me\n", "not a host name", "UTF-8");
    expect_bad("1.2.3.4 a..\n", "not a host name", "two trailing dots");
    expect_bad(":::1 x\n", "not an IPv6", "three colons");
    expect_bad("1:2:3:4:5:6:7:8:9 x\n", "not an IPv6", "nine groups");
    expect_bad("1:2:3:4:5:6:7 x\n", "not an IPv6", "seven groups without ::");
    expect_bad("gggg::1 x\n", "not an IPv6", "not hex");
    expect_bad("1::2::3 x\n", "not an IPv6", "two ::");
    expect_bad("12345::1 x\n", "not an IPv6", "a group of five");
    expect_bad("fe80::1% x\n", "not an IPv6", "an empty zone");
    expect_bad("::1 bad..name\n", "not a host name", "an IPv6 line's names are checked too");
    /* NUL bytes */
    {
        static const char nul[] = "1.2.3.4 a\n5.6.7.8 b\0c\n";
        NdcHosts *x = ndc_hosts_parse(nul, sizeof nul - 1, &v6, &d, err, sizeof err);
        CHECK(!x && strstr(err, "line 2: a NUL byte"), "a NUL byte: %s", err);
        ndc_hosts_free(x);
    }
    /* lengths: a label of 63 and a name of 253 pass, 64 and 254 do not */
    {
        char b[600], lab[70], name[300];
        memset(lab, 'a', 63); lab[63] = 0;
        snprintf(b, sizeof b, "1.2.3.4 %s.x\n", lab);
        h = parse(b, &v6, &d, err);
        CHECK(h != NULL, "a 63-byte label: %s", err);
        ndc_hosts_free(h);
        memset(lab, 'a', 64); lab[64] = 0;
        snprintf(b, sizeof b, "1.2.3.4 %s.x\n", lab);
        expect_bad(b, "not a host name", "a 64-byte label");
        /* 253 = 63 + 1 + 63 + 1 + 63 + 1 + 61 */
        memset(name, 'b', 253); name[253] = 0;
        name[63] = name[127] = name[191] = '.';
        snprintf(b, sizeof b, "1.2.3.4 %s\n", name);
        h = parse(b, &v6, &d, err);
        CHECK(h != NULL && ndc_hosts_find(h, name, 253, &ad) == 1, "a 253-character name: %s", err);
        ndc_hosts_free(h);
        snprintf(b, sizeof b, "1.2.3.4 %s.\n", name);   /* the trailing dot does not count */
        h = parse(b, &v6, &d, err);
        CHECK(h != NULL, "a 253-character name with its dot: %s", err);
        ndc_hosts_free(h);
        snprintf(b, sizeof b, "1.2.3.4 %sb\n", name);
        expect_bad(b, "not a host name", "a 254-character name");
    }
    /* 10000 names, then one more; and 1 MB */
    {
        size_t cap = NDC_FILE_MAX + 16, o = 0;
        char *b = (char *)malloc(cap);
        if (!b) die("out of memory");
        for (unsigned i = 0; i < NDC_HOSTS_MAX; i++) o += (size_t)snprintf(b + o, cap - o, "10.0.%u.%u *.n%u.example\n", i >> 8, i & 255, i);
        h = ndc_hosts_parse(b, o, &v6, &d, err, sizeof err);
        CHECK(h && ndc_hosts_count(h) == NDC_HOSTS_MAX, "10000 names: %s", err);
        /* a long name against 10000 wildcards: one probe per label, found or not */
        char deep[260];
        size_t dl = 0;
        for (int i = 0; i < 100; i++) { deep[dl++] = 'a'; deep[dl++] = '.'; }
        memcpy(deep + dl, "n9999.example", 13); dl += 13; deep[dl] = 0;
        CHECK(h && ndc_hosts_find(h, deep, (uint32_t)dl, &ad) == 1 && ad.ip4 == ((10u << 24) | (39u << 8) | 15u), "a deep name under the last wildcard");
        CHECK(h && ndc_hosts_find(h, deep, (uint32_t)dl - 8, &ad) == 0, "a deep name under none");
        ndc_hosts_free(h);
        o += (size_t)snprintf(b + o, cap - o, "1.1.1.1 one.more\n");
        h = ndc_hosts_parse(b, o, &v6, &d, err, sizeof err);
        CHECK(!h && strstr(err, "line 10001: more than 10000 names"), "10001 names: %s", err);
        ndc_hosts_free(h);
        memset(b, '#', NDC_FILE_MAX + 1);
        h = ndc_hosts_parse(b, NDC_FILE_MAX, &v6, &d, err, sizeof err);
        CHECK(h && ndc_hosts_count(h) == 0, "1 MB of comment: %s", err);
        ndc_hosts_free(h);
        h = ndc_hosts_parse(b, NDC_FILE_MAX + 1, &v6, &d, err, sizeof err);
        CHECK(!h && strstr(err, "more than"), "1 MB + 1: %s", err);
        ndc_hosts_free(h);
        free(b);
    }
}

/* ------------------------------------------- options */
static void test_options(void)
{
    NetCard c;
    char err[300];
    CHECK(net_parse_card("user,dns=sinkhole:10.1.2.3,redirect=10.1.2.3:80-8080,redirect=10.1.2.3:53-5353", 0, &c, err, sizeof err),
          "sinkhole and two redirects: %s", err);
    {   /* a sinkhole of each family, straight into the card's settings */
        NdcCfg dc;
        memset(&dc, 0, sizeof dc);
        static const char p4[] = "dns=sinkhole:10.1.2.3", p6[] = "dns=sinkhole:2001:db8::66";
        CHECK(ndc_parse_opt(&dc, 0, p4, sizeof p4 - 1, err, sizeof err) == 1 && ndc_parse_opt(&dc, 0, p6, sizeof p6 - 1, err, sizeof err) == 1 &&
              dc.sink.has4 && dc.sink.has6 && dc.sink.ip4 == 0x0A010203u && dc.sink.ip6[0] == 0x20 && dc.sink.ip6[15] == 0x66,
              "a sinkhole of each family: %s", err);
    }
    CHECK(net_parse_card("user,dns=sinkhole:10.1.2.3,dns=sinkhole:2001:db8::66", 0, &c, err, sizeof err), "both on the command line: %s", err);
    CHECK(net_parse_card("user,dns=sinkhole:::", 0, &c, err, sizeof err), "an IPv6 sinkhole alone (::): %s", err);
    static const char *const bad[][2] = {
        { "user,dns=sinkhole:1.2.3.4,dns=sinkhole:1.2.3.5", "at most one of each" },
        { "user,dns=sinkhole:::1,dns=sinkhole:::2", "at most one of each" }, { "user,dns=sinkhole:fe80::1%eth0", "dns=: sinkhole:IP" },
        { "user,dns=sinkhole:1::2::3", "dns=: sinkhole:IP" },
        { "user,dns=sinkhole:", "dns=: sinkhole:IP" }, { "user,dns=sinkhole:1.2.3", "dns=: sinkhole:IP" },
        { "user,dns=resolver:1.2.3.4", "dns=: sinkhole:IP" }, { "user,dns=", "dns=: sinkhole:IP" },
        { "user,redirect=1.2.3.4:80", "IP:PORT-HOSTPORT" }, { "user,redirect=1.2.3.4-80", "IP:PORT-HOSTPORT" },
        { "user,redirect=1.2.3.4:0-80", "IP:PORT-HOSTPORT" }, { "user,redirect=1.2.3.4:80-0", "IP:PORT-HOSTPORT" },
        { "user,redirect=1.2.3.4:65536-80", "IP:PORT-HOSTPORT" }, { "user,redirect=1.2.3.4:80-99999999999", "IP:PORT-HOSTPORT" },
        { "user,redirect=1.2.3.4:-80", "IP:PORT-HOSTPORT" }, { "user,redirect=1.2.3.4:80-", "IP:PORT-HOSTPORT" },
        { "user,redirect=1.2.3.4:8x-80", "IP:PORT-HOSTPORT" }, { "user,redirect=", "IP:PORT-HOSTPORT" },
        { "user,redirect=127.0.0.1:80-80", "not 0/8, 127/8" }, { "user,redirect=0.0.0.1:80-80", "not 0/8" },
        { "user,redirect=224.0.0.1:80-80", "multicast" }, { "user,redirect=10.0.2.2:80-80", "own 10.0.2.0/24" },
        { "user,redirect=1.2.3.4:80-81,redirect=1.2.3.4:80-82", "one address and port twice" },
        { "user,redirect=1.2.3.4:80-81,redirect=1.2.3.5:80-81", "one host port twice" },
    };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        int ok = net_parse_card(bad[i][0], 0, &c, err, sizeof err);
        CHECK(!ok && strstr(err, bad[i][1]), "%s: refused with \"%s\" (%s)", bad[i][0], bad[i][1], err);
    }
    /* card 1's own network is 10.0.3.0/24; 10.0.2.x is fine there */
    CHECK(net_parse_card("user,redirect=10.0.2.2:80-80", 1, &c, err, sizeof err), "card 1 may redirect 10.0.2.2: %s", err);
    CHECK(!net_parse_card("user,redirect=10.0.3.9:80-80", 1, &c, err, sizeof err) && strstr(err, "10.0.3.0/24"), "card 1's own network: %s", err);
    /* at most 16 */
    char m[1024];
    size_t o = (size_t)snprintf(m, sizeof m, "user");
    for (int i = 0; i < 17; i++) o += (size_t)snprintf(m + o, sizeof m - o, ",redirect=192.0.2.%d:80-%d", i + 1, 9000 + i);
    CHECK(!net_parse_card(m, 0, &c, err, sizeof err) && strstr(err, "at most 16"), "17 redirects: %s", err);
    m[strlen(m) - strlen(",redirect=192.0.2.17:80-9016")] = 0;
    CHECK(net_parse_card(m, 0, &c, err, sizeof err), "16 redirects: %s", err);
    ndc_set(0, NULL);
}

/* ------------------------------------------- through the NAT */
static void start(const char *opt)
{
    char err[1500];
    if (!net_option(opt)) die("-net %s refused", opt);
    if (!ndc_start(err, sizeof err)) die("ndc_start: %s", err);
    net_backend_reset();
    CHECK(nu.ready, "NAT not ready");
}
static void test_nat(void)
{
    uint32_t ip;
    int has, rc;
    const char *hosts = in_dir("hosts");
    static const char hs[] = "10.1.1.1 own.example *.wild.example\nblock blocked.example\n0.0.0.0 zero.example\n"
                             "2001:db8::1 own.example six.example\n";
    put_file(hosts, hs, sizeof hs - 1);
    char opt[1300];
    static const uint8_t own6[16] = { 0x20, 0x01, 0x0d, 0xb8, [15] = 1 }, sink6[16] = { 0x20, 0x01, 0x0d, 0xb8, [14] = 0xbe, [15] = 0xef };

    /* nothing set: every query goes to the resolver, as before */
    td_dns = 0;   /* started while the host is offline */
    start("user");
    int s = n_sendto;
    ask("own.example", 1, &ip, &has);
    CHECK(n_sendto == s, "offline boot has no upstream resolver");
    td_dns = 0xC0000235u;
    td_now += 6000000000ULL;
    net_poll();
    ask("own.example", 1, &ip, &has);
    CHECK(n_sendto == s + 1 && last_ip == td_dns, "running NAT picks up the new resolver");
    td_dns = 0;   /* the host lost its resolver for a moment: the last one is kept */
    td_now += 6000000000ULL;
    net_poll();
    s = n_sendto;
    ask("own.example", 1, &ip, &has);
    CHECK(n_sendto == s + 1 && last_ip == 0xC0000235u, "a refresh that finds no resolver keeps the last one");
    td_dns = 0x7F000035u;
    td_now += 6000000000ULL;
    net_poll();
    s = n_sendto;
    CHECK(ask("own.example", 1, &ip, &has) == -1 && n_sendto == s + 1 && last_ip == 0x7F000035u && last_port == 53, "no DNS control: forwarded");
    {   /* even a malformed one */
        uint8_t q[40]; uint32_t n = query(q, 1, "x", 1);
        nu_put16(q + 4, 2);
        s = n_sendto;
        udp_to(NU_DNS, 5353, 53, q, n);
        CHECK(n_sendto == s + 1, "no DNS control: a malformed query forwarded as before");
    }

    /* hosts + sinkhole, normal mode */
    g_net_nohost = 1;
    snprintf(opt, sizeof opt, "user,dns-hosts=%s,dns=sinkhole:192.0.2.66", hosts);
    start(opt);
    s = n_sendto;
    rc = ask("own.example", 1, &ip, &has);
    CHECK(rc == 0 && has && ip == 0x0A010101u, "hosts: own.example (rc %d)", rc);
    rc = ask("OWN.Example", 1, &ip, &has);
    CHECK(rc == 0 && has && ip == 0x0A010101u, "hosts: any case (rc %d)", rc);
    rc = ask("a.b.wild.example", 1, &ip, &has);
    CHECK(rc == 0 && has && ip == 0x0A010101u, "hosts: a wildcard (rc %d)", rc);
    rc = ask("own.example", 28, &ip, &has);
    CHECK(rc == 0 && ask_ad.has6 && !ask_ad.has4 && !memcmp(ask_ad.ip6, own6, 16), "hosts: AAAA of a name with both (rc %d)", rc);
    rc = ask("six.example", 28, &ip, &has);
    CHECK(rc == 0 && ask_ad.has6 && !memcmp(ask_ad.ip6, own6, 16), "hosts: AAAA of an IPv6 entry (rc %d)", rc);
    rc = ask("six.example", 1, &ip, &has);
    CHECK(rc == 0 && !has, "hosts: A of an IPv6 entry is an empty answer, not the sinkhole (rc %d)", rc);
    rc = ask("a.b.wild.example", 28, &ip, &has);
    CHECK(rc == 0 && !has, "hosts: AAAA of an IPv4 entry is an empty answer (rc %d)", rc);
    rc = ask("blocked.example", 1, &ip, &has);
    CHECK(rc == 3, "hosts: block = NXDOMAIN (rc %d)", rc);
    rc = ask("blocked.example", 28, &ip, &has);
    CHECK(rc == 3, "hosts: block = NXDOMAIN for AAAA too (rc %d)", rc);
    rc = ask("zero.example", 1, &ip, &has);
    CHECK(rc == 0 && has && ip == 0, "hosts: 0.0.0.0 (rc %d)", rc);
    rc = ask("anything.else", 1, &ip, &has);
    CHECK(rc == 0 && has && ip == 0xC0000242u, "sinkhole: the rest (rc %d)", rc);
    rc = ask("wild.example", 1, &ip, &has);
    CHECK(rc == 0 && has && ip == 0xC0000242u, "sinkhole: a wildcard's own domain (rc %d)", rc);
    rc = ask("anything.else", 28, &ip, &has);
    CHECK(rc == 0 && !has, "sinkhole without an IPv6 address: AAAA empty (rc %d)", rc);
    rc = ask("anything.else", 16, &ip, &has);
    CHECK(rc == 0 && !has, "sinkhole: TXT empty (rc %d)", rc);
    rc = ask("sp ace.example", 1, &ip, &has);
    CHECK(rc == 3, "an odd name: NXDOMAIN here (rc %d)", rc);
    {   /* not one question / another opcode / another class: answered here */
        uint8_t q[40]; uint32_t n = query(q, 9, "x", 1);
        nu_put16(q + 4, 2);
        int before = out_count;
        udp_to(NU_DNS, 5353, 53, q, n);
        CHECK(out_count == before + 1 && (out_f[42 + 3] & 15) == 1, "two questions: FORMERR here");
        n = query(q, 9, "x", 1);
        q[2] = 2 << 3;
        udp_to(NU_DNS, 5353, 53, q, n);
        CHECK(out_count == before + 2 && (out_f[42 + 3] & 15) == 4, "opcode 2: NOTIMP here");
        n = query(q, 9, "own.example", 1);
        nu_put16(q + n - 2, 3);   /* class CHAOS */
        udp_to(NU_DNS, 5353, 53, q, n);
        CHECK(out_count == before + 3 && (out_f[42 + 3] & 15) == 3, "class CH: NXDOMAIN here");
        q[2] = 0x80;   /* a response */
        udp_to(NU_DNS, 5353, 53, q, n);
        CHECK(out_count == before + 3, "not a query: dropped");
    }
    CHECK(n_sendto == s, "with entries or a sinkhole nothing went to the resolver (%d sent)", n_sendto - s);

    /* hosts only: names it does not know go to the resolver */
    snprintf(opt, sizeof opt, "user,dns-hosts=%s", hosts);
    start(opt);
    s = n_sendto;
    CHECK(ask("own.example", 1, &ip, &has) == 0 && ip == 0x0A010101u, "hosts only: an entry");
    CHECK(ask("other.example", 1, &ip, &has) == -1 && n_sendto == s + 1 && last_ip == 0x7F000035u, "hosts only: the rest forwarded");

    /* a sinkhole of each family: A and AAAA get theirs */
    snprintf(opt, sizeof opt, "user,dns=sinkhole:192.0.2.66,dns=sinkhole:2001:db8::beef");
    start(opt);
    rc = ask("anything.else", 28, &ip, &has);
    CHECK(rc == 0 && ask_ad.has6 && !memcmp(ask_ad.ip6, sink6, 16), "sinkhole: AAAA gets the IPv6 address (rc %d)", rc);
    rc = ask("anything.else", 1, &ip, &has);
    CHECK(rc == 0 && has && ip == 0xC0000242u, "sinkhole: A still the IPv4 one (rc %d)", rc);
    snprintf(opt, sizeof opt, "user,dns=sinkhole:2001:db8::beef");
    start(opt);
    rc = ask("anything.else", 1, &ip, &has);
    CHECK(rc == 0 && !has, "an IPv6 sinkhole alone: A empty (rc %d)", rc);

    /* isolated: hosts, sinkhole, else NXDOMAIN; never the resolver */
    snprintf(opt, sizeof opt, "user,restrict=isolated,dns-hosts=%s", hosts);
    start(opt);
    s = n_sendto;
    CHECK(ask("own.example", 1, &ip, &has) == 0 && ip == 0x0A010101u, "isolated: an entry");
    CHECK(ask("other.example", 1, &ip, &has) == 3, "isolated: the rest NXDOMAIN");
    snprintf(opt, sizeof opt, "user,restrict=isolated,dns=sinkhole:192.0.2.66");
    start(opt);
    CHECK(ask("other.example", 1, &ip, &has) == 0 && ip == 0xC0000242u, "isolated + sinkhole");
    start("user,restrict=isolated");
    CHECK(ask("other.example", 1, &ip, &has) == 3, "isolated alone: NXDOMAIN, as before");
    CHECK(n_sendto == s, "isolated: nothing to the resolver");

    /* dns reload */
    snprintf(opt, sizeof opt, "user,dns-hosts=%s", hosts);
    start(opt);
    static const char hs2[] = "10.2.2.2 own.example\n";
    put_file(hosts, hs2, sizeof hs2 - 1);
    char msg[3000];
    CHECK(ndc_reload(-1, msg, sizeof msg) && strstr(msg, "card 0: 1 names from"), "reload: %s", msg);
    CHECK(ask("own.example", 1, &ip, &has) == 0 && ip == 0x0A020202u, "reload: the new entry");
    put_file(hosts, "10.3.3.3 own.example bad..name\n", 31);
    CHECK(!ndc_reload(0, msg, sizeof msg) && strstr(msg, "kept the old entries") && strstr(msg, "line 1"), "a broken file: %s", msg);
    CHECK(ask("own.example", 1, &ip, &has) == 0 && ip == 0x0A020202u, "a broken file: the old entries stay");
    CHECK(!ndc_reload(1, msg, sizeof msg) && strstr(msg, "no network card 1"), "no card 1: %s", msg);
    start("user");
    CHECK(!ndc_reload(-1, msg, sizeof msg) && strstr(msg, "no dns-hosts"), "nothing to reload: %s", msg);
    /* a missing file refuses the start */
    {
        NetCard c; char err[1500];
        snprintf(opt, sizeof opt, "user,dns-hosts=%s", in_dir("missing"));
        net_parse_card(opt, 0, &c, err, sizeof err);
        CHECK(!ndc_start(err, sizeof err) && strstr(err, "cannot open"), "a missing hosts file: %s", err);
        ndc_set(0, NULL);
    }
}

static void test_redirect(void)
{
    start("user,restrict=isolated,redirect=192.0.2.80:80-18080,redirect=192.0.2.80:53-15353");
    CHECK(g_net_nohost, "no host access");
    int c = n_connect;
    syn_to(0xC0000250u, 80);
    CHECK(n_connect == c + 1 && last_ip == 0x7F000001u && last_port == 18080, "isolated: TCP to 192.0.2.80:80 reaches 127.0.0.1:18080 (%08x:%u)", last_ip, last_port);
    syn_to(0xC0000250u, 81);
    syn_to(0xC0000251u, 80);
    syn_to(NU_GW, 18080);
    CHECK(n_connect == c + 1, "isolated: other ports, addresses and the gateway still refused");
    int s = n_sendto;
    uint8_t d[4] = { 1, 2, 3, 4 };
    udp_to(0xC0000250u, 6000, 53, d, 4);
    CHECK(n_sendto == s + 1 && last_ip == 0x7F000001u && last_port == 15353, "isolated: UDP to 192.0.2.80:53 reaches 127.0.0.1:15353");
    udp_to(0xC0000250u, 6000, 54, d, 4);
    CHECK(n_sendto == s + 1, "isolated: UDP to another port refused");
    /* a reply from 127.0.0.1:15353 comes back from the address and port the
     * guest wrote to (nu_udp_poll() asks this; the card's receive room it
     * also needs is not there without a guest driver: the KVM test,
     * tests/test_net_dns_linux.sh, runs the whole way) */
    uint32_t ip = 0x7F000001u; uint16_t port = 15353;
    CHECK(ndc_redirect_from(&ip, &port) && ip == 0xC0000250u && port == 53, "ndc_redirect_from");
    ip = 0x7F000001u; port = 15354;
    CHECK(!ndc_redirect_from(&ip, &port) && ip == 0x7F000001u && port == 15354, "another port: untouched");
    ip = 0x7F000002u; port = 15353;
    CHECK(!ndc_redirect_from(&ip, &port), "127.0.0.2: not a redirect's");
    /* without restrict, the same */
    start("user,redirect=192.0.2.80:80-18080");
    c = n_connect;
    syn_to(0xC0000250u, 80);
    CHECK(n_connect == c + 1 && last_ip == 0x7F000001u && last_port == 18080, "normal mode: redirected");
    syn_to(0xC0000250u, 443);
    CHECK(n_connect == c + 2 && last_ip == 0xC0000250u && last_port == 443, "normal mode: another port goes out as usual");
    ndc_set(0, NULL);
}

/* ------------------------------------------- the query log */
static char *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    static char b[2 << 20];
    *n = fread(b, 1, sizeof b - 1, f);
    b[*n] = 0;
    fclose(f);
    return b;
}
/* until the log file holds `want` (the writer is a thread) */
static char *wait_for(const char *path, const char *want)
{
    size_t n;
    char *b = NULL;
    for (int i = 0; i < 500; i++) {
        b = slurp(path, &n);
        if (b && strstr(b, want)) return b;
        usleep(10000);
    }
    return b;
}
static int printable(const char *b)
{
    for (const unsigned char *p = (const unsigned char *)b; *p; p++)
        if ((*p < 0x20 && *p != '\n') || *p > 0x7e) return 0;
    return 1;
}
static uint32_t raw_query(uint8_t *q, uint16_t id, const uint8_t *label, uint32_t ll)
{
    memset(q, 0, 12);
    nu_put16(q, id); q[2] = 1; nu_put16(q + 4, 1);
    q[12] = (uint8_t)ll; memcpy(q + 13, label, ll);
    memcpy(q + 13 + ll, "\3com\0\0\1\0\1", 9);
    return 13 + ll + 9;
}
static void test_log(void)
{
    char opt[1300], err[1500];
    const char *hosts = in_dir("log-hosts"), *f0 = in_dir("card0.log"), *f1 = in_dir("card1.log");
    static const char hs[] = "10.1.1.1 own.example\nblock blocked.example\n2001:DB8:0:0:0:0:0:1 six.example\n";
    put_file(hosts, hs, sizeof hs - 1);
    g_capture_dir = dir;
    net_cap_create = host_capture_create;
    /* bounds */
    {
        NetCard c;
        CHECK(!net_parse_card("user,dns-log-max=5", 0, &c, err, sizeof err) && strstr(err, "without dns-log"), "dns-log-max alone: %s", err);
        CHECK(!net_parse_card("user,dns-log,dns-log-max=0", 0, &c, err, sizeof err) && strstr(err, "1 to 4096"), "0 MB: %s", err);
        CHECK(!net_parse_card("user,dns-log,dns-log-max=4097", 0, &c, err, sizeof err) && strstr(err, "1 to 4096"), "4097 MB: %s", err);
        CHECK(!net_parse_card("user,dns-log,dns-log-max=99999999999999999999", 0, &c, err, sizeof err), "a huge MB");
        CHECK(!net_parse_card("user,dns-log=", 0, &c, err, sizeof err), "dns-log= with no file");
        ndc_set(0, NULL);
    }
    /* card 0: hosts + sinkhole, logged; card 1: only logged (the resolver
     * answers); card 2: isolated, the capture folder's file, 1 MB at most */
    net_nextra = 0;
    snprintf(opt, sizeof opt, "user,dns-hosts=%s,dns=sinkhole:192.0.2.66,dns-log=%s", hosts, f0);
    if (!net_option(opt)) die("-net %s", opt);
    snprintf(opt, sizeof opt, "user,dns-log=%s", f1);
    if (!nic_option(opt)) die("-nic %s", opt);
    if (!nic_option("user,restrict=isolated,dns-log,dns-log-max=1")) die("-nic 2");
    if (!ndc_start(err, sizeof err)) die("ndc_start: %s", err);
    for (int c = 0; c < 3; c++) { net_select(c); net_backend_reset(); }

    /* ---- card 0: every source the NAT answers from */
    net_select(0);
    uint32_t ip; int has;
    LOCK();
    ask("own.example", 1, &ip, &has);
    ask("blocked.example", 28, &ip, &has);
    ask("else.example", 1, &ip, &has);
    ask("else.example", 16, &ip, &has);
    ask("six.example", 28, &ip, &has);
    uint8_t q[600];
    static const uint8_t evil[] = "x\x1b]0;pwn\x07\ny z";
    uint32_t n = raw_query(q, 77, evil, sizeof evil - 1);
    udp_to(NU_DNS, 5353, 53, q, n);
    n = query(q, 78, "x", 1);
    nu_put16(q + 4, 0);
    udp_to(NU_DNS, 5353, 53, q, n);   /* no question: FORMERR */
    UNLOCK();
    char *b = wait_for(f0, "FORMERR nat");
    CHECK(b && strstr(b, "# vslop DNS log of network card 0, started 2026-12-20T12:34:56"), "the header: %s", b ? b : "(no file)");
    CHECK(b && strstr(b, "\n2026-12-20T12:34:56Z A own.example 10.1.1.1 hosts\n"), "a hosts line");
    CHECK(b && strstr(b, " AAAA blocked.example NXDOMAIN hosts\n"), "a block line");
    CHECK(b && strstr(b, " A else.example 192.0.2.66 sinkhole\n"), "a sinkhole line");
    CHECK(b && strstr(b, " TXT else.example NODATA sinkhole\n"), "an empty answer");
    CHECK(b && strstr(b, " AAAA six.example 2001:db8::1 hosts\n"), "an AAAA line");
    CHECK(b && strstr(b, " A x\\x1b\\x5d0\\x3bpwn\\x07\\x0ay\\x20z.com NXDOMAIN nat\n"), "an odd name escaped");
    CHECK(b && strstr(b, " - - FORMERR nat\n"), "a malformed query");
    CHECK(b && printable(b), "the file is printable text");
    char text[40000];
    CHECK(ndl_text(0, 4, text, sizeof text) && strstr(text, "TXT else.example") && strstr(text, "FORMERR nat") && !strstr(text, "own.example"),
          "dns log 0 4: %s", text);
    CHECK(!ndl_text(3, 3, text, sizeof text) && strstr(text, "no network card 3"), "dns log of no card: %s", text);

    /* ---- card 1: forwarded; the reply matched by the guest's port and the ID */
    net_select(1);
    LOCK();
    int s = n_sendto;
    CHECK(ask("fwd.example", 1, &ip, &has) == -1 && n_sendto == s + 1, "only logging: forwarded");
    uint8_t r[600];
    uint32_t rn = query(r, ask_id, "fwd.example", 1);
    r[2] = 0x81; r[3] = 0x80; nu_put16(r + 6, 2);
    memcpy(r + rn, "\xc0\x0c\0\5\0\1\0\0\0\x3c\0\2\xc0\x0c", 14); rn += 14;            /* a CNAME first */
    memcpy(r + rn, "\xc0\x0c\0\1\0\1\0\0\0\x3c\0\4\x5d\xb8\xd8\x22", 16); rn += 16;    /* then 93.184.216.34 */
    ndl_reply(5354, r, rn);     /* another port: not this query */
    r[1] ^= 1;
    ndl_reply(5353, r, rn);     /* another ID: not this query */
    r[1] ^= 1;
    ndl_reply(5353, r, rn);
    ndl_reply(5353, r, rn);     /* a second copy: nothing waits for it */
    CHECK(ask("fwd6.example", 28, &ip, &has) == -1, "an AAAA query forwarded");
    rn = query(r, ask_id, "fwd6.example", 28);
    r[2] = 0x81; r[3] = 0x80; nu_put16(r + 6, 2);
    memcpy(r + rn, "\xc0\x0c\0\1\0\1\0\0\0\x3c\0\4\x5d\xb8\xd8\x22", 16); rn += 16;    /* an A first (odd) */
    memcpy(r + rn, "\xc0\x0c\0\x1c\0\1\0\0\0\x3c\0\x10\x26\x06\x28\0\2\x20\0\1\x2\x48\x18\x93\x25\xc8\x19\x46", 28); rn += 28;
    ndl_reply(5353, r, rn);
    ask("gone.example", 28, &ip, &has);   /* never answered */
    n = raw_query(q, 79, evil, sizeof evil - 1);
    udp_to(NU_DNS, 5353, 53, q, n);       /* an odd name: sent on, its reply logged escaped */
    memcpy(r, q, n); r[2] = 0x81; r[3] = 0x83;
    ndl_reply(5353, r, n);
    n = query(q, 80, "x", 1);
    nu_put16(q + 4, 0);
    udp_to(NU_DNS, 5353, 53, q, n);       /* malformed: sent on as before */
    CHECK(n_sendto == s + 5, "only logging: everything forwarded (%d)", n_sendto - s);
    UNLOCK();
    td_now += 6000000000ull;   /* the resolver's time is up */
    LOCK(); net_poll(); UNLOCK();
    b = wait_for(f1, "no-reply");
    CHECK(b && strstr(b, " A fwd.example 93.184.216.34 resolver\n") && !strstr(b + (strstr(b, "fwd.example") - b) + 1, "fwd.example"),
          "the resolver's answer, once: %s", b ? b : "(no file)");
    CHECK(b && strstr(b, " AAAA gone.example no-reply resolver\n"), "no reply");
    CHECK(b && strstr(b, " AAAA fwd6.example 2606:2800:220:1:248:1893:25c8:1946 resolver\n"), "the resolver's AAAA answer");
    CHECK(b && strstr(b, " A x\\x1b\\x5d0\\x3bpwn\\x07\\x0ay\\x20z.com NXDOMAIN resolver\n"), "an odd name forwarded, escaped");
    CHECK(b && strstr(b, " - - sent-on resolver\n"), "malformed, sent on");
    CHECK(b && printable(b), "card 1's file is printable text");

    /* ---- card 0 again: a flood is counted and noted, not written */
    net_select(0);
    LOCK();
    for (int i = 0; i < 3000; i++) ask("flood.example", 1, &ip, &has);
    UNLOCK();
    td_now += 2000000000ull;
    LOCK(); net_poll(); UNLOCK();
    b = wait_for(f0, "queries not logged");
    size_t lines = 0;
    for (const char *p = b; p && (p = strstr(p, " A flood.example ")); p++) lines++;
    unsigned long long noted = 0;
    const char *nl = b ? strstr(b, "# ") : NULL;
    while (nl && !strstr(nl, "queries not logged")) nl = NULL;
    if (b && (nl = strstr(b, "queries not logged"))) { while (nl > b && nl[-1] != '#') nl--; noted = strtoull(nl + 1, NULL, 10); }
    CHECK(lines >= NDL_BURST - 10 && lines <= NDL_BURST + 50 && noted + lines == 3000, "a flood: %zu lines written, %llu noted (want about %u + the rest)",
          lines, noted, NDL_BURST);
    CHECK(ndl_text(0, 32, text, sizeof text) && strstr(text, "flood.example"), "dns log keeps the flood's last queries");

    /* ---- card 2: the capture folder's file; the size cap */
    net_select(2);
    char name[220];
    memset(name, 'n', 200); memcpy(name + 200, ".example", 9);
    name[60] = name[121] = name[182] = '.';   /* labels of at most 63 */
    for (int i = 0; i < 5000; i++) {   /* the lock taken per frame, as a vCPU does: the writer keeps up */
        td_now += 20000000ull;
        LOCK(); ask(name, 1, &ip, &has); UNLOCK();
        if (i % 100 == 99) usleep(2000);
    }
    char f2[1100] = "";
    DIR *dd = opendir(dir);
    for (struct dirent *de; dd && (de = readdir(dd)); )
        if (!strcmp(de->d_name, "vslop-20261220-123456-card2-dns.log")) snprintf(f2, sizeof f2, "%s/%s", dir, de->d_name);
    if (dd) closedir(dd);
    CHECK(f2[0], "card 2's file in the capture folder (vslop-DATE-TIME-card2-dns.log)");
    char st[16384];
    for (int i = 0; i < 500; i++) { ndl_stat(st, sizeof st); if (strstr(st, "dns-log card 2: stopped at dns-log-max") && strstr(st, "1.0 MB written")) break; usleep(10000); }
    CHECK(strstr(st, "dns-log card 2: stopped at dns-log-max") && strstr(st, "isolated"), "stat: %s", st);
    struct stat sb;
    CHECK(f2[0] && !stat(f2, &sb) && sb.st_size > 1000000 && sb.st_size <= (1 << 20), "the cap: %lld bytes", f2[0] ? (long long)sb.st_size : -1LL);
    CHECK(strstr(st, "dns-log card 0: on, ") && strstr(st, "dns-log card 1: on, ") && strstr(st, "  2026-12-20T12:34:56Z A flood.example 192.0.2.66 sinkhole"), "stat's lines: %s", st);

    /* ---- a link is not followed */
    const char *lk = in_dir("link.log");
    unlink(lk);
    if (symlink(in_dir("target.log"), lk)) die("symlink");
    snprintf(opt, sizeof opt, "user,dns-log=%s", lk);
    if (!nic_option(opt)) die("-nic 3");
    CHECK(!ndc_start(err, sizeof err) && strstr(err, "is a link"), "dns-log= naming a link: %s", err);
    CHECK(access(in_dir("target.log"), F_OK) != 0, "nothing made behind the link");
    for (int c = 0; c < 4; c++) ndc_set(c, NULL);
    net_select(0);   /* before net_nextra = 0: with one card net_select() switches nothing */
    net_nextra = 0;
}

/* `dns reload` on the control thread while the vCPU answers queries: the
 * vCPU side holds the device lock around each frame, as the platforms do */
static atom_t race_stop;
static void *race_reloader(void *arg)
{
    (void)arg;
    char msg[3000];
    for (int i = 0; i < 300 && !ATOM_LOAD(&race_stop); i++) ndc_reload(0, msg, sizeof msg);
    return NULL;
}
static void test_race(void)
{
    const char *hosts = in_dir("race-hosts");
    static const char hs[] = "10.1.1.1 own.example *.wild.example\n";
    put_file(hosts, hs, sizeof hs - 1);
    char opt[1300];
    snprintf(opt, sizeof opt, "user,restrict=isolated,dns-hosts=%s", hosts);
    start(opt);
    pthread_t t;
    if (pthread_create(&t, NULL, race_reloader, NULL)) die("pthread_create");
    int good = 0;
    for (int i = 0; i < 3000; i++) {
        uint32_t ip; int has;
        LOCK();
        int rc = ask(i & 1 ? "own.example" : "x.wild.example", 1, &ip, &has);
        UNLOCK();
        good += rc == 0 && ip == 0x0A010101u;
    }
    ATOM_XCHG(&race_stop, 1);
    pthread_join(t, NULL);
    CHECK(good == 3000, "every answer right while the table was reloaded (%d of 3000)", good);
    ndc_set(0, NULL);
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: test_net_dns SCRATCH-FOLDER [race]\n"); return 2; }
    dir = argv[1];
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&td_mtx, &ma);
    g_net = 1; g_net_virtio = 0;   /* the e1000e: its receive room is there without a guest driver */
    if (argc > 2 && !strcmp(argv[2], "race")) {   /* the threads: the log's writer, then reloads */
        test_log();
        test_race();
        printf("race: %d checks, %d failed\n", checks, fails);
        return fails != 0;
    }
    test_parser();
    test_options();
    test_nat();
    test_redirect();
    test_log();
    test_race();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
