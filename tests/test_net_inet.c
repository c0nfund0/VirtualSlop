// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_net_inet.c - internal networks (src/net/net_inet.c, -net
 * internal=NAME) without a hypervisor: the formats and the seal
 * (net_inet_proto.c, net_seal.c), then four cards of this one process as
 * members of real networks - real UDP sockets on 127.0.0.1, real member
 * files in a scratch XDG_RUNTIME_DIR, src/host/host_posix.c's folder and
 * socket code. The frames a card would hand its guest are caught
 * (INET_TO_GUEST); the device lock is a recursive mutex as on the
 * platforms.
 *
 * Checked:
 *  - ChaCha20 (RFC 8439 2.4.2), Poly1305 (2.5.2, A.3's edge cases) and
 *    the AEAD (2.8.2) against the RFC; every changed byte of AAD,
 *    ciphertext or tag refused; random vectors from Python's cryptography
 *    when tests/test_net_inet.sh can make them;
 *  - sealing: every one-bit change of a datagram, every cut and an extra
 *    byte refused; a wrong key refused; hello and frame lengths;
 *  - the member file: every cut, every byte replaced by hostile values;
 *    anything accepted is exactly what inet_member_format() writes;
 *  - names of networks and member files; the MAC table (capacity, age,
 *    multicast, forgetting a peer);
 *  - the options: internal=NAME with model=/capture=, every NAT option
 *    refused beside it, bad names;
 *  - membership: two members find each other (hellos both ways), a third
 *    network does not see them; a stale file (its port free) removed at
 *    start, a busy one kept and forgotten later; a 17th member refused;
 *  - switching: broadcast to all live peers, learnt unicast to one,
 *    lengths 14 and 9018 carried, 13 and 9019 dropped; frames only to live
 *    peers (a silent one stops getting them, comes back with a hello);
 *  - hostile datagrams: from 127.0.0.2, from an unknown port, a bad tag,
 *    another member's key, a replayed sequence, garbage: refused and
 *    counted, nothing delivered; hellos beyond the table counted;
 *  - a guest with no receive room: frames wait in the socket, the
 *    once-a-second pass drops them (counted) and keeps the hellos;
 *  - the MAC address from -uuid stable per card, random without; stat's
 *    line; the files removed at exit; folder 0700, files 0600.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>

#include "core/vslop_core.h"   /* -Isrc; linked with the machine (without net_inet.c) and src/host/host_posix.c */
#include "net/net_inet_proto.h"
#include "net_test_hex.h"

/* ---- what the card would hand its guest */
static int tn_room = 1;
static uint32_t tn_got[NET_CARDS], tn_len[NET_CARDS];
static uint8_t tn_last[NET_CARDS][INET_FRAME_MAX];
static int tn_to_guest(const uint8_t *f, uint32_t n)
{
    int c = net_cur;
    tn_got[c]++; tn_len[c] = n;
    memcpy(tn_last[c], f, n);
    return 1;
}
#define INET_TO_GUEST(f, n) tn_to_guest((f), (n))
#define INET_ROOM() tn_room
#define INET_HELLO_NS  100000000ull   /* 0.1 s instead of 1 */
#define INET_LIVE_NS   350000000ull   /* 0.35 s instead of 5 */
#define INET_FORGET_NS 900000000ull   /* 0.9 s instead of 60 */
#include "net/net_inet.c"

static pthread_mutex_t tc_mtx;
void plat_lock(void) { pthread_mutex_lock(&tc_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&tc_mtx); }
const int snap_plat_here = SNAP_PLAT_NONE;
void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "test_net_inet: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
void kick(void) { }
uint64_t host_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
void host_time(HostTime *t) { HostTime h = { 2026, 12, 20, 0, 12, 0, 0 }; *t = h; }
void host_sleep_ms(uint32_t ms) { usleep(ms * 1000u); }
/* files: real, for the member files */
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    int fd = open(path, (rw ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0) return 0;
    *f = fd;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return pread(f, buf, n, (off_t)off) == (ssize_t)n; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { return pwrite(f, buf, n, (off_t)off) == (ssize_t)n; }
void host_close(HostFile f) { close(f); }
int host_list_dir(const char *d, int (*fn)(void *ctx, const char *name), void *ctx)
{
    DIR *dd = opendir(d);
    if (!dd) return 0;
    struct dirent *e;
    while ((e = readdir(dd)) != NULL)
        if (e->d_name[0] != '.' && !fn(ctx, e->d_name)) break;
    closedir(dd);
    return 1;
}
int host_path_exists(const char *path) { struct stat st; return lstat(path, &st) == 0; }
#include "stub_host_disk.h"
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    (void)cb; (void)ctx;
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s.%d.new", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return 0;
    int ok = 1;
    for (int i = 0; i < nv; i++) ok &= write(fd, v[i].p, v[i].n) == (ssize_t)v[i].n;
    close(fd);
    if (!ok || rename(tmp, path)) { unlink(tmp); return 0; }
    return 1;
}
static Regs tn_regs;
void vm_create(void) { g_apic = 1; }
void vm_destroy(void) { }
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
void *host_ram_alloc(uint64_t size) { void *p = calloc(1, (size_t)size); if (!p) die("host_ram_alloc"); return p; }
int hv_map_ram(int id, void *host, uint64_t gpa, uint64_t size) { (void)id; (void)host; (void)gpa; (void)size; return 1; }
/* sockets: real UDP (vslop_kvm.c's), no NAT socket */
int host_net_init(void) { return 1; }
intptr_t host_tcp_connect(uint32_t ip, uint16_t port) { (void)ip; (void)port; return -1; }
intptr_t host_udp_open(void) { return -1; }
#include "stub_host_net6.h"   /* IPv6 sockets: none */
int host_sock_send(intptr_t s, const void *p, int n) { (void)s; (void)p; (void)n; return -1; }
int host_sock_recv(intptr_t s, void *p, int n) { (void)s; (void)p; (void)n; return -1; }
static struct sockaddr_in tn_sin(uint32_t ip, uint16_t port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(ip); a.sin_port = htons(port);
    return a;
}
int host_sock_sendto(intptr_t s, const void *p, int n, uint32_t ip, uint16_t port)
{
    struct sockaddr_in a = tn_sin(ip, port);
    return (int)sendto((int)s, p, (size_t)n, MSG_NOSIGNAL, (struct sockaddr *)&a, sizeof a);
}
int host_sock_recvfrom(intptr_t s, void *p, int n, uint32_t *ip, uint16_t *port)
{
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    ssize_t k = recvfrom((int)s, p, (size_t)n, 0, (struct sockaddr *)&a, &al);
    if (k < 0 || a.sin_family != AF_INET) return -1;
    *ip = ntohl(a.sin_addr.s_addr); *port = ntohs(a.sin_port);
    return (int)k;
}
void host_sock_shutdown(intptr_t s) { (void)s; }
void host_sock_close(intptr_t s) { close((int)s); }
int host_sock_poll(const intptr_t *s, const uint8_t *want, uint8_t *got, int n) { (void)s; (void)want; memset(got, 0, (size_t)n); return 0; }
uint32_t host_dns_server(void) { return 0; }
int host_ping_send(uint32_t ip, const uint8_t *icmp, int n) { (void)ip; (void)icmp; (void)n; return -1; }
int host_ping_recv(uint32_t *ip, uint8_t *icmp, int max) { (void)ip; (void)icmp; (void)max; return -1; }
int host_ping_busy(void) { return 0; }

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define unhex(s, out) do { if (!test_hex(s, out, sizeof(out))) die("invalid test vector"); } while (0)

/* ------------------------------------------------------------ primitives */
static void test_seal(void)
{
    uint8_t key[32], nonce[12] = { 0, 0, 0, 0, 0, 0, 0, 0x4a, 0, 0, 0, 0 }, out[128], want[128];
    for (int i = 0; i < 32; i++) key[i] = (uint8_t)i;
    const char *pt = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    unhex("6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0bf91b65c5524733ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d807ca0dbf500d6a6156a38e088a22b65e52bc514d16ccf806818ce91ab77937365af90bbf74a35be6b40b8eedf2785e42874d", want);
    size_t n = strlen(pt);
    seal_chacha20(key, nonce, 1, (const uint8_t *)pt, out, n);
    CHECK(!memcmp(out, want, n), "ChaCha20: RFC 8439 2.4.2's ciphertext");
    seal_chacha20(key, nonce, 1, out, out, n);
    CHECK(!memcmp(out, pt, n), "ChaCha20 in place: back to the plaintext");
    /* Poly1305: RFC 8439 2.5.2, and A.3's vectors that reach the final reduction's edges */
    uint8_t pk[32], tag[16], wt[16], msg[64];
    unhex("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b", pk);
    unhex("a8061dc1305136c6c22b8baf0c0127a9", wt);
    seal_poly1305(tag, pk, (const uint8_t *)"Cryptographic Forum Research Group", 34);
    CHECK(!memcmp(tag, wt, 16), "Poly1305: RFC 8439 2.5.2");
    static const struct { const char *key, *msg, *tag; } a3[] = {
        { "0200000000000000000000000000000000000000000000000000000000000000", "ffffffffffffffffffffffffffffffff", "03000000000000000000000000000000" },
        { "02000000000000000000000000000000ffffffffffffffffffffffffffffffff", "02000000000000000000000000000000", "03000000000000000000000000000000" },
        { "0100000000000000000000000000000000000000000000000000000000000000",
          "fffffffffffffffffffffffffffffffff0ffffffffffffffffffffffffffffff11000000000000000000000000000000", "05000000000000000000000000000000" },
        { "0100000000000000000000000000000000000000000000000000000000000000",
          "fffffffffffffffffffffffffffffffffbfefefefefefefefefefefefefefefe01010101010101010101010101010101", "00000000000000000000000000000000" },
        { "0200000000000000000000000000000000000000000000000000000000000000", "fdffffffffffffffffffffffffffffff", "faffffffffffffffffffffffffffffff" },
    };
    for (unsigned i = 0; i < sizeof a3 / sizeof a3[0]; i++) {
        unhex(a3[i].key, pk); unhex(a3[i].msg, msg); unhex(a3[i].tag, wt);
        seal_poly1305(tag, pk, msg, strlen(a3[i].msg) / 2);
        CHECK(!memcmp(tag, wt, 16), "Poly1305: RFC 8439 A.3 vector %u", i);
    }
    /* the AEAD: RFC 8439 2.8.2 */
    uint8_t ak[32], an[12], aad[12], ct[128], at[16];
    unhex("808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9f", ak);
    unhex("070000004041424344454647", an);
    unhex("50515253c0c1c2c3c4c5c6c7", aad);
    unhex("d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d63dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b3692ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc3ff4def08e4b7a9de576d26586cec64b6116", want);
    unhex("1ae10b594f09e26a7e902ecbd0600691", wt);
    seal_aead_seal(ak, an, aad, sizeof aad, (const uint8_t *)pt, n, ct, at);
    CHECK(!memcmp(ct, want, n) && !memcmp(at, wt, 16), "AEAD_CHACHA20_POLY1305: RFC 8439 2.8.2");
    memset(out, 0xa5, sizeof out);
    CHECK(seal_aead_open(ak, an, aad, sizeof aad, ct, n, at, out) && !memcmp(out, pt, n), "AEAD: opens to the plaintext");
    for (size_t i = 0; i < n + sizeof aad + 16; i += 7) {   /* any changed byte (AAD, ciphertext, tag) refused, output untouched */
        uint8_t *p = i < sizeof aad ? aad + i : i < sizeof aad + n ? ct + i - sizeof aad : at + i - sizeof aad - n;
        *p ^= 0x10;
        memset(out, 0xa5, sizeof out);
        int ok = seal_aead_open(ak, an, aad, sizeof aad, ct, n, at, out);
        *p ^= 0x10;
        CHECK(!ok && out[0] == 0xa5 && out[n - 1] == 0xa5, "AEAD: byte %zu changed: refused", i);
    }
    an[11] ^= 1;
    CHECK(!seal_aead_open(ak, an, aad, sizeof aad, ct, n, at, out), "AEAD: another nonce refused");
    /* Python's cryptography on random inputs (tests/test_net_inet.sh writes them when it has the module) */
    int nv = 0;
    static char line[8192];
    static uint8_t vk[32], vn[12], va[256], vp[1100], vc[1100], vt[16], vo[1100];
    while (fgets(line, sizeof line, stdin)) {   /* kind key nonce aad pt ct tag (hex; '-' = empty) */
        char kind[8], hk[80], hn[40], ha[600], hp[2300], hc[2300], ht[40];
        if (sscanf(line, "%7s %79s %39s %599s %2299s %2299s %39s", kind, hk, hn, ha, hp, hc, ht) != 7) die("invalid vector fields");
        int poly = !strcmp(kind, "poly");
        if ((!poly && strcmp(kind, "aead")) || strlen(hk) != 64 || strlen(ht) != 32 ||
            (poly ? strcmp(hn, "-") || strcmp(ha, "-") || strcmp(hc, "-") : strlen(hn) != 24 || strlen(hc) != strlen(hp)))
            die("invalid vector format");
        size_t la = strcmp(ha, "-") ? strlen(ha) / 2 : 0, lp = strcmp(hp, "-") ? strlen(hp) / 2 : 0;
        unhex(hk, vk);
        unhex(ht, vt);
        if (strcmp(hp, "-")) unhex(hp, vp);
        if (poly) {
            seal_poly1305(tag, vk, vp, lp);
            CHECK(!memcmp(tag, vt, 16), "Poly1305 as Python's cryptography: %zu bytes", lp);
        } else {
            uint8_t c2[1100];
            unhex(hn, vn);
            if (strcmp(ha, "-")) unhex(ha, va);
            if (strcmp(hc, "-")) unhex(hc, vc);
            seal_aead_seal(vk, vn, va, la, vp, lp, c2, tag);
            CHECK((!lp || !memcmp(c2, vc, lp)) && !memcmp(tag, vt, 16), "ChaCha20Poly1305 as Python's cryptography: aad %zu, %zu bytes", la, lp);
            CHECK(seal_aead_open(vk, vn, va, la, vc, lp, vt, vo) && (!lp || !memcmp(vo, vp, lp)), "and opens");
        }
        nv++;
    }
    if (ferror(stdin)) die("reading test vectors");
    printf("crypto: %d vectors from Python's cryptography\n", nv);
    CHECK(seal_equal((const uint8_t *)"abc", (const uint8_t *)"abc", 3) && !seal_equal((const uint8_t *)"abc", (const uint8_t *)"abd", 3), "seal_equal");
}

static void test_dgram(void)
{
    InetKey k, other;
    uint8_t key[32], key2[32], f[INET_FRAME_MAX], d[INET_DGRAM_MAX + 8], pt[INET_DGRAM_MAX];
    for (int i = 0; i < 32; i++) { key[i] = (uint8_t)(i * 7 + 1); key2[i] = (uint8_t)(i * 7 + 2); }
    inet_key_set(&k, key); inet_key_set(&other, key2);
    for (size_t i = 0; i < sizeof f; i++) f[i] = (uint8_t)(i * 13 + 5);
    uint64_t seq = 0;
    /* lengths */
    CHECK(!inet_seal(d, sizeof d, INET_T_FRAME, 1, 0, &k, f, 13) && !inet_seal(d, sizeof d, INET_T_FRAME, 1, 0, &k, f, INET_FRAME_MAX + 1), "frame of 13 / 9019 not sealed");
    CHECK(!inet_seal(d, sizeof d, INET_T_HELLO, 1, 0xabcdefu, &k, f, INET_HELLO - 1) && !inet_seal(d, sizeof d, 3, 1, 0, &k, f, 100), "hello of 47, type 3 not sealed");
    CHECK(!inet_seal(d, 100, INET_T_FRAME, 1, 0, &k, f, 100), "no room: not sealed");
    CHECK(!inet_seal(d, sizeof d, INET_T_FRAME, 1, 5, &k, f, 100) && !inet_seal(d, sizeof d, INET_T_HELLO, 1, 0x1000000u, &k, f, INET_HELLO),
          "a frame with a salt, a salt over 24 bits: not sealed");
    size_t lens[] = { 14, 60, 1514, INET_FRAME_MAX };
    for (unsigned li = 0; li < 4; li++) {
        size_t n = inet_seal(d, sizeof d, INET_T_FRAME, 1000 + li, 0, &k, f, lens[li]);
        CHECK(n == lens[li] + INET_HDR + INET_TAG, "frame %zu sealed", lens[li]);
        CHECK(inet_peek(d, n) == INET_T_FRAME, "peek");
        CHECK(inet_open(d, n, &k, pt, sizeof pt, &seq) == (int)lens[li] && seq == 1000 + li && !memcmp(pt, f, lens[li]), "frame %zu opened", lens[li]);
        CHECK(memcmp(d + INET_HDR, f, lens[li] < 16 ? lens[li] : 16), "frame %zu: not in clear", lens[li]);
        CHECK(inet_open(d, n, &other, pt, sizeof pt, &seq) < 0, "another key refused");
        CHECK(inet_open(d, n - 1, &k, pt, sizeof pt, &seq) < 0, "cut by one refused");
        d[n] = 0;
        CHECK(inet_open(d, n + 1, &k, pt, sizeof pt, &seq) < 0, "one more byte refused");
        CHECK(inet_open(d, n, &k, pt, lens[li] - 1, &seq) < 0, "too little room for the plaintext refused");
    }
    /* every bit of a 60-byte frame's datagram */
    size_t n = inet_seal(d, sizeof d, INET_T_FRAME, 77, 0, &k, f, 60);
    int bad = 0;
    for (size_t i = 0; i < n * 8; i++) {
        d[i / 8] ^= (uint8_t)(1u << (i % 8));
        memset(pt, 0xEE, 64);
        if (inet_open(d, n, &k, pt, sizeof pt, &seq) >= 0 || pt[0] != 0xEE) bad++;
        d[i / 8] ^= (uint8_t)(1u << (i % 8));
    }
    CHECK(!bad, "every one-bit change refused, nothing written (%d not)", bad);
    for (size_t c = 0; c < n; c++) if (inet_open(d, c, &k, pt, sizeof pt, &seq) >= 0) bad++;
    CHECK(!bad, "every cut refused");
    /* hello */
    n = inet_seal(d, sizeof d, INET_T_HELLO, 0x0102030405060708ull, 0xabcdefu, &k, f, INET_HELLO);
    CHECK(n == INET_HELLO + INET_HDR + INET_TAG && inet_peek(d, n) == INET_T_HELLO, "hello sealed");
    CHECK(inet_open(d, n, &k, pt, sizeof pt, &seq) == (int)INET_HELLO && seq == 0x0102030405060708ull && !memcmp(pt, f, INET_HELLO), "hello opened");
    /* the same sequence as a frame and as a hello: other nonces */
    uint8_t d2[INET_DGRAM_MAX];
    inet_seal(d2, sizeof d2, INET_T_FRAME, 0x0102030405060708ull, 0, &k, f, INET_HELLO);
    CHECK(memcmp(d + INET_HDR, d2 + INET_HDR, INET_HELLO), "frame and hello nonces differ");
    /* a hello's type byte made a frame: refused (length, and the tag covers the type) */
    d[4] = INET_T_FRAME;
    CHECK(inet_open(d, n, &k, pt, sizeof pt, &seq) < 0, "type changed: refused");
    uint8_t g[40] = "VSI1";
    CHECK(!inet_peek(g, 3) && !inet_peek(g, sizeof g), "garbage: not ours");
    g[4] = 2; g[5] = 1;
    CHECK(!inet_peek(g, sizeof g), "reserved byte set: not ours");
}

static void test_member_file(void)
{
    uint8_t key[32], k2[32];
    for (int i = 0; i < 32; i++) key[i] = (uint8_t)(0xF0 ^ i * 9);
    char good[INET_FILE_MAX], t[INET_FILE_MAX + 8], back[INET_FILE_MAX];
    size_t n = inet_member_format(good, sizeof good, 40123, key);
    uint16_t port = 0;
    CHECK(n > 0 && inet_member_parse(good, n, &port, k2) && port == 40123 && !memcmp(k2, key, 32), "member file round trip");
    CHECK(!inet_member_format(good, 50, 1, key), "no room: not formatted");
    n = inet_member_format(good, sizeof good, 40123, key);
    int bad = 0;
    for (size_t c = 0; c < n; c++) if (inet_member_parse(good, c, &port, k2)) bad++;
    CHECK(!bad, "every cut refused");
    static const char hostile[] = { 0, '\n', '\r', ' ', '0', '9', 'a', 'f', 'A', 'F', 'g', '/', '.', (char)0x80, (char)0xff, '-', '+' };
    int took = 0, wrong = 0;
    for (size_t i = 0; i < n; i++)
        for (unsigned h = 0; h < sizeof hostile; h++) {
            memcpy(t, good, n);
            t[i] = hostile[h];
            if (!inet_member_parse(t, n, &port, k2)) continue;
            took++;
            size_t bn = inet_member_format(back, sizeof back, port, k2);
            if (bn != n || memcmp(back, t, n)) wrong++;   /* accepted: must be canonical */
        }
    CHECK(took > 0 && !wrong, "every byte changed: what is taken is canonical (%d taken, %d not canonical)", took, wrong);
    memcpy(t, good, n); t[n] = '\n';
    CHECK(!inet_member_parse(t, n + 1, &port, k2), "a byte more refused");
    const char *ports[] = { "1023", "0", "65536", "99999", "01024", "", "1024 ", "+1024" };
    for (unsigned i = 0; i < sizeof ports / sizeof ports[0]; i++) {
        char kh[65];
        inet_hex(kh, key, 32);
        int m = snprintf(t, sizeof t, "vslop-internal-network 1\nport %s\nkey %s\n", ports[i], kh);
        CHECK(!inet_member_parse(t, (size_t)m, &port, k2), "port '%s' refused", ports[i]);
    }
    int m = snprintf(t, sizeof t, "vslop-internal-network 1\nport 1024\nkey %s\n", "0123456789ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef");
    CHECK(!inet_member_parse(t, (size_t)m, &port, k2), "upper-case hex refused");
    m = snprintf(t, sizeof t, "vslop-internal-network 1\r\nport 1024\nkey %064d\n", 0);
    CHECK(!inet_member_parse(t, (size_t)m, &port, k2), "CRLF refused");
    m = snprintf(t, sizeof t, "vslop-internal-network 1\nport 1024\nkey %064d\n", 0);
    CHECK(inet_member_parse(t, (size_t)m, &port, k2) && port == 1024, "port 1024 taken");
    char *big = (char *)calloc(1, 4096);
    memcpy(big, t, (size_t)m);
    CHECK(!inet_member_parse(big, 4096, &port, k2), "longer than INET_FILE_MAX refused");
    free(big);
}

static void test_names(void)
{
    const char *ok[] = { "a", "lab", "Lab-1_x.y", "0", "console", "com", "comx", "lpt", "con1", "12345678901234567890123456789012" };
    const char *no[] = { "", ".x", "x.", "..", "a/b", "a\\b", "a b", "a:b", "con", "CON", "nul.txt", "Aux", "prn.a.b", "com1", "LPT9.x",
                         "123456789012345678901234567890123", "\xc3\xa4", "a\n" };
    for (unsigned i = 0; i < sizeof ok / sizeof ok[0]; i++) CHECK(inet_name_ok(ok[i], strlen(ok[i])), "name '%s' taken", ok[i]);
    for (unsigned i = 0; i < sizeof no / sizeof no[0]; i++) CHECK(!inet_name_ok(no[i], strlen(no[i])), "name '%s' refused", no[i]);
    uint8_t id[INET_ID];
    CHECK(inet_file_name("0123456789abcdef0123456789abcdef.member", id) && id[0] == 0x01 && id[15] == 0xef, "member file name");
    const char *bad[] = { "0123456789abcdef0123456789abcdeF.member", "0123456789abcdef0123456789abcde.member", "0123456789abcdef0123456789abcdef.membe",
                          "0123456789abcdef0123456789abcdef.member.new", "x0123456789abcdef0123456789abcde.member", "notes.txt", "" };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) CHECK(!inet_file_name(bad[i], id), "file name '%s' refused", bad[i]);
}

static void test_mactab(void)
{
    InetMacTab t;
    memset(&t, 0, sizeof t);
    uint8_t m[6] = { 0x52, 0x54, 0, 1, 2, 3 }, bc[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }, z[6] = { 0 };
    inet_mac_learn(&t, m, 3, 1000);
    CHECK(inet_mac_find(&t, m, 2000) == 3, "learnt");
    inet_mac_learn(&t, m, 4, 3000);
    CHECK(inet_mac_find(&t, m, 3000) == 4 && inet_mac_count(&t, 3000) == 1, "moved to another peer, one entry");
    CHECK(inet_mac_find(&t, m, 3000 + INET_MAC_AGE_NS) == -1, "aged out");
    inet_mac_learn(&t, bc, 1, 1); inet_mac_learn(&t, z, 1, 1);
    uint8_t mc[6] = { 0x01, 0x00, 0x5e, 0, 0, 1 };
    inet_mac_learn(&t, mc, 1, 1);
    CHECK(inet_mac_find(&t, bc, 2) == -1 && inet_mac_find(&t, mc, 2) == -1 && inet_mac_count(&t, 3000) == 1, "broadcast, zero, multicast not learnt");
    for (unsigned i = 0; i < INET_MACS + 10; i++) { m[5] = (uint8_t)i; m[4] = 9; inet_mac_learn(&t, m, i % 7, 10000 + i); }
    CHECK(inet_mac_count(&t, 20000) == INET_MACS, "full table: %u", inet_mac_count(&t, 20000));
    m[5] = 0;
    CHECK(inet_mac_find(&t, m, 20000) == -1, "the oldest replaced");
    m[5] = INET_MACS + 9;
    CHECK(inet_mac_find(&t, m, 20000) == (int)((INET_MACS + 9) % 7), "the newest there");
    inet_mac_forget(&t, 2);
    int left2 = 0;
    for (unsigned i = 0; i < INET_MACS; i++) left2 += t.e[i].used && t.e[i].peer == 2;
    CHECK(!left2, "a peer's addresses forgotten");
    inet_mac_forget(&t, -1);
    CHECK(inet_mac_count(&t, 20000) == 0, "all forgotten");
}

static void test_options(void)
{
    char err[300];
    NetCard c;
    CHECK(net_parse_card("internal=lab", 1, &c, err, sizeof err) && inet_on(1), "internal=lab");
    CHECK(net_parse_card("internal=lab,model=e1000e,capture=/tmp/x.pcap,capture-max=5", 1, &c, err, sizeof err) && !c.virtio, "model, capture: %s", err);
    const char *no[] = { "internal=lab,host", "internal=lab,nohost", "internal=lab,restrict=isolated", "internal=lab,dns-hosts=/x",
                         "internal=lab,dns-log", "internal=lab,redirect=1.2.3.4:80-8080", "internal=lab,dns=sinkhole:1.2.3.4",
                         "internal=", "internal=a/b", "internal=con", "internal=.x,model=virtio", "internal=lab,capture-max=5" };
    for (unsigned i = 0; i < sizeof no / sizeof no[0]; i++) {
        err[0] = 0;
        CHECK(!net_parse_card(no[i], 1, &c, err, sizeof err) && err[0], "'%s' refused with a reason (%s)", no[i], err);
    }
    CHECK(net_parse_card("user,host", 1, &c, err, sizeof err) && !inet_on(1), "user again: not internal");
    /* mac= (0.4): taken on an internal card, and it wins over the address made from the UUID */
    uint8_t m[6], want[6] = { 0x52, 0x54, 0x00, 0xab, 0xcd, 0xef };
    CHECK(net_option("internal=lab,mac=52:54:00:AB:CD:EF,model=e1000e") && inet_on(0), "internal=lab,mac=...");
    net_card_mac(0, m);
    CHECK(!memcmp(m, want, 6), "-net internal=lab,mac=: the card has that address (%02x:%02x:%02x)", m[3], m[4], m[5]);
    err[0] = 0;
    CHECK(!net_parse_card("internal=lab,mac=01:00:5e:00:00:01", 1, &c, err, sizeof err), "a multicast mac= refused on an internal card");
    CHECK(net_option("internal=lab") && inet_on(0), "internal=lab again, no mac=");
    net_card_mac(0, m);
    CHECK(memcmp(m, want, 6) && m[0] == 0x52 && m[1] == 0x54 && m[2] == 0, "without mac=: the internal card's own address again");
    CHECK(net_option("none") && !inet_on(0), "-net none");
}

/* ------------------------------------------------------------ the network */
static char run[512];
static char *in_net(const char *net, const char *name)
{
    static char b[8][1200];
    static int k;
    char *p = b[k++ & 7];
    snprintf(p, sizeof b[0], "%s/vslop-net/%s/%s", run, net, name);
    return p;
}
static int count_files(const char *net)
{
    char d[1100];
    snprintf(d, sizeof d, "%s/vslop-net/%s", run, net);
    DIR *dd = opendir(d);
    int n = 0;
    struct dirent *e;
    if (!dd) return -1;
    while ((e = readdir(dd)) != NULL) n += strstr(e->d_name, ".member") != NULL;
    closedir(dd);
    return n;
}
/* A UDP socket of the test's own on 127.0.0.1 (ip), bound to any port. */
static int tsock(uint32_t ip, uint16_t *port)
{
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in a = tn_sin(ip, 0);
    socklen_t al = sizeof a;
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) || getsockname(s, (struct sockaddr *)&a, &al)) die("test socket");
    if (port) *port = ntohs(a.sin_port);
    return s;
}
/* a member file the test writes itself */
static void fake_member(const char *net, int idx, uint16_t port)
{
    uint8_t key[32];
    char body[INET_FILE_MAX], name[64];
    for (int i = 0; i < 32; i++) key[i] = (uint8_t)(idx + i);
    size_t n = inet_member_format(body, sizeof body, port, key);
    snprintf(name, sizeof name, "%032x.member", idx + 1);
    if (!host_save_file(in_net(net, name), body, n)) die("fake member");
}
static void poll_all(int ms)
{
    uint64_t end = host_ns() + (uint64_t)ms * 1000000u;
    do {
        LOCK();
        for (int i = 0; i < net_ncards(); i++) { net_select(i); inet_poll(i); }
        net_select(0);
        UNLOCK();
        usleep(2000);
    } while (host_ns() < end);
}
static void poll_only(int card, int ms)
{
    uint64_t end = host_ns() + (uint64_t)ms * 1000000u;
    do { LOCK(); net_select(card); inet_poll(card); net_select(0); UNLOCK(); usleep(2000); } while (host_ns() < end);
}
static unsigned live_of(int card)
{
    unsigned n = 0;
    uint64_t now = host_ns();
    for (unsigned i = 0; i < INET_PEERS_MAX; i++) n += (unsigned)inet_live(&ic[card].peer[i], now);
    return n;
}
static void tx(int card, const uint8_t *f, uint32_t n) { LOCK(); net_select(card); net_backend_tx(f, n); net_select(0); UNLOCK(); }
static void frame(uint8_t *f, uint32_t n, const uint8_t dst[6], const uint8_t src[6], uint8_t tag)
{
    memset(f, tag, n);
    memcpy(f, dst, 6); memcpy(f + 6, src, 6);
    f[12] = 0x08; f[13] = 0x00;
}
static void reset_state(void)
{
    LOCK();
    inet_exit();
    for (int c = 0; c < NET_CARDS; c++) if (ic[c].open) host_sock_close(ic[c].s);
    memset(ic, 0, sizeof ic);   /* the names too: net_option() again */
    UNLOCK();
}

static void test_limits(void)
{
    char err[300];
    int held[16];
    uint16_t hp[16];
    /* 15 others (their ports held by the test, so not stale): the 16th joins */
    if (!net_option("internal=full")) die("net_option");
    LOCK(); net_select(0); UNLOCK();
    char d[1100];
    snprintf(d, sizeof d, "%s/vslop-net", run); mkdir(d, 0700);
    snprintf(d, sizeof d, "%s/vslop-net/full", run); mkdir(d, 0700);
    for (int i = 0; i < 16; i++) { held[i] = tsock(0x7F000001u, &hp[i]); }
    for (int i = 0; i < 15; i++) fake_member("full", i, hp[i]);
    CHECK(inet_start(err, sizeof err), "15 others: joins (%s)", err);
    CHECK(count_files("full") == 16, "our file beside theirs: %d", count_files("full"));
    reset_state();
    CHECK(count_files("full") == 15, "ours removed at exit: %d", count_files("full"));
    if (!net_option("internal=full")) die("net_option");
    fake_member("full", 15, hp[15]);
    err[0] = 0;
    CHECK(!inet_start(err, sizeof err) && strstr(err, "at most 16"), "16 others: refused (%s)", err);
    CHECK(count_files("full") == 16, "the refused one's file removed again: %d", count_files("full"));
    reset_state();
    for (int i = 0; i < 16; i++) close(held[i]);
    if (!net_option("internal=full")) die("net_option");
    /* now every one of them is stale: the next start removes them all */
    CHECK(inet_start(err, sizeof err), "stale files: joins (%s)", err);
    CHECK(count_files("full") == 1, "stale files removed at start: %d left", count_files("full"));
    reset_state();
    if (!net_option("none")) die("none");
}

static void test_network(void)
{
    char err[300];
    struct stat st;
    /* card 0, 1, 3 on lab; card 2 on other */
    if (!net_option("internal=lab") || !nic_option("internal=lab") || !nic_option("internal=other,model=e1000e") || !nic_option("internal=lab"))
        die("options");
    CHECK(net_ncards() == 4, "four cards");
    /* in lab beforehand: a stale file (its port free), a busy one (held, silent), a bad one, a stranger */
    char d[1100];
    snprintf(d, sizeof d, "%s/vslop-net/lab", run); mkdir(d, 0700);
    uint16_t freep, busyp;
    int fs = tsock(0x7F000001u, &freep); close(fs);
    int busy = tsock(0x7F000001u, &busyp);
    fake_member("lab", 100, freep);
    fake_member("lab", 101, busyp);
    static const char bad[] = "vslop-internal-network 1\nport 99999\n";
    if (!host_save_file(in_net("lab", "000000000000000000000000000000aa.member"), bad, sizeof bad - 1) ||
        !host_save_file(in_net("lab", "notes.txt"), "hi\n", 3)) die("lab fixtures");
    const char *fixtures[] = { "00000000000000000000000000000065.member", "000000000000000000000000000000aa.member", "notes.txt" };
    for (size_t i = 0; i < sizeof fixtures / sizeof fixtures[0]; i++)
        CHECK(!lstat(in_net("lab", fixtures[i]), &st) && (st.st_mode & 0777) == 0600, "%s: owner only", fixtures[i]);
    CHECK(inet_start(err, sizeof err), "inet_start: %s", err);
    CHECK(!host_path_exists(in_net("lab", "00000000000000000000000000000065.member")), "the stale file removed");
    CHECK(host_path_exists(in_net("lab", "00000000000000000000000000000066.member")), "the busy one kept");
    CHECK(host_path_exists(in_net("lab", "000000000000000000000000000000aa.member")) && host_path_exists(in_net("lab", "notes.txt")),
          "a bad file and a stranger left alone");
    snprintf(d, sizeof d, "%s/vslop-net/lab", run);
    CHECK(!lstat(d, &st) && (st.st_mode & 0777) == 0700, "the folder 0700");
    CHECK(!lstat(ic[0].file, &st) && (st.st_mode & 0777) == 0600, "our file 0600");
    CHECK(count_files("lab") == 5 && count_files("other") == 1, "files: lab %d, other %d", count_files("lab"), count_files("other"));
    /* card 0 found the busy fake; the members find each other */
    poll_all(400);
    CHECK(live_of(0) == 2 && live_of(1) == 2 && live_of(3) == 2 && live_of(2) == 0, "live: %u %u %u, other %u", live_of(0), live_of(1), live_of(3), live_of(2));
    uint8_t mac0[6], mac1[6], mac3[6], bc[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    net_card_mac(0, mac0); net_card_mac(1, mac1); net_card_mac(3, mac3);
    CHECK(mac0[0] == 0x52 && mac0[1] == 0x54 && mac0[2] == 0 && memcmp(mac0, mac1, 6) && memcmp(mac1, mac3, 6), "own MACs per card");
    static uint8_t fr[INET_FRAME_MAX + 2];
    /* broadcast from 0: 1 and 3 get it, 2 not */
    memset(tn_got, 0, sizeof tn_got);
    frame(fr, 60, bc, mac0, 0x11);
    tx(0, fr, 60);
    poll_all(30);
    CHECK(tn_got[1] == 1 && tn_got[3] == 1 && tn_got[2] == 0 && tn_got[0] == 0, "broadcast: %u %u %u %u", tn_got[0], tn_got[1], tn_got[2], tn_got[3]);
    CHECK(tn_len[1] == 60 && !memcmp(tn_last[1], fr, 60), "the same bytes arrive");
    /* 1 learnt mac0: unicast from 1 to mac0 reaches 0 only; 3 to an unknown MAC floods */
    memset(tn_got, 0, sizeof tn_got);
    uint64_t out3 = ic[1].out;
    frame(fr, 1514, mac0, mac1, 0x22);
    tx(1, fr, 1514);
    poll_all(30);
    CHECK(tn_got[0] == 1 && tn_got[3] == 0 && ic[1].out == out3 + 1, "learnt unicast: to card 0 only (%u %u, sends %llu)", tn_got[0], tn_got[3],
          (unsigned long long)(ic[1].out - out3));
    uint8_t unknown[6] = { 0x52, 0x54, 0, 9, 9, 9 };
    memset(tn_got, 0, sizeof tn_got);
    frame(fr, 100, unknown, mac3, 0x33);
    tx(3, fr, 100);
    poll_all(30);
    CHECK(tn_got[0] == 1 && tn_got[1] == 1 && tn_got[2] == 0, "unknown unicast floods");
    /* lengths */
    memset(tn_got, 0, sizeof tn_got);
    uint64_t tl = ic[0].toolong;
    frame(fr, INET_FRAME_MAX, bc, mac0, 0x44); tx(0, fr, INET_FRAME_MAX);
    frame(fr, 14, bc, mac0, 0x45); tx(0, fr, 14);
    tx(0, fr, 13);
    frame(fr, INET_FRAME_MAX + 1, bc, mac0, 0x46); tx(0, fr, INET_FRAME_MAX + 1);
    poll_all(30);
    CHECK(tn_got[1] == 2 && ic[0].toolong == tl + 2, "9018 and 14 carried, 13 and 9019 dropped (%u, %llu)", tn_got[1], (unsigned long long)(ic[0].toolong - tl));
    /* hostile datagrams to card 0 */
    memset(tn_got, 0, sizeof tn_got);
    uint64_t bad0 = ic[0].bad;
    uint16_t tp;
    int ts = tsock(0x7F000001u, &tp), ts2 = tsock(0x7F000002u, NULL);
    uint8_t dg[INET_DGRAM_MAX];
    frame(fr, 60, bc, mac1, 0x55);
    size_t dn = inet_seal(dg, sizeof dg, INET_T_FRAME, 1u << 30, 0, &ic[1].k, fr, 60);   /* card 1's key, from the test's port */
    host_sock_sendto(ts, dg, (int)dn, 0x7F000001u, ic[0].port);
    host_sock_sendto(ts2, dg, (int)dn, 0x7F000001u, ic[0].port);                       /* from 127.0.0.2 */
    host_sock_sendto(ts, "garbage", 7, 0x7F000001u, ic[0].port);
    dg[20] ^= 1;
    host_sock_sendto(ic[1].s, dg, (int)dn, 0x7F000001u, ic[0].port);                   /* card 1's port, a bad tag */
    dn = inet_seal(dg, sizeof dg, INET_T_FRAME, 1u << 30, 0, &ic[3].k, fr, 60);
    host_sock_sendto(ic[1].s, dg, (int)dn, 0x7F000001u, ic[0].port);                   /* card 1's port, card 3's key */
    dn = inet_seal(dg, sizeof dg, INET_T_FRAME, 1, 0, &ic[1].k, fr, 60);
    host_sock_sendto(ic[1].s, dg, (int)dn, 0x7F000001u, ic[0].port);                   /* card 1's port and key, an old sequence */
    uint8_t hp[INET_HELLO];
    memset(hp, 7, sizeof hp);
    dn = inet_seal(dg, sizeof dg, INET_T_HELLO, 5, 0xabcdefu, &ic[1].k, hp, sizeof hp);
    host_sock_sendto(ts, dg, (int)dn, 0x7F000001u, ic[0].port);                        /* a hello under the wrong key */
    poll_all(30);
    CHECK(tn_got[0] == 0 && ic[0].bad == bad0 + 7, "hostile datagrams: none delivered, %llu refused (want 7)", (unsigned long long)(ic[0].bad - bad0));
    /* a hello under card 0's own key from the test's port: that is a member (it read the folder) */
    unsigned known = 0;
    for (unsigned i = 0; i < INET_PEERS_MAX; i++) known += (unsigned)ic[0].peer[i].used;
    int extra[INET_PEERS_MAX + 2], nextra = 0;
    for (unsigned i = known; i < INET_PEERS_MAX + 2; i++) {
        extra[nextra] = tsock(0x7F000001u, NULL);
        hp[0] = (uint8_t)i;
        dn = inet_seal(dg, sizeof dg, INET_T_HELLO, 100 + i, 0xabcdefu, &ic[0].k, hp, sizeof hp);
        host_sock_sendto(extra[nextra++], dg, (int)dn, 0x7F000001u, ic[0].port);
    }
    poll_only(0, 20);
    unsigned now_known = 0;
    for (unsigned i = 0; i < INET_PEERS_MAX; i++) now_known += (unsigned)ic[0].peer[i].used;
    CHECK(now_known == INET_PEERS_MAX && ic[0].nopeer == 2, "hellos fill the table, 2 more counted (%u, %llu)", now_known, (unsigned long long)ic[0].nopeer);
    for (int i = 0; i < nextra; i++) close(extra[i]);
    /* a silent peer: after INET_LIVE_NS no frames to it; card 1 polls nothing meanwhile */
    poll_all(1200);   /* the fakes are forgotten (0.9 s), the busy one too */
    known = 0;
    for (unsigned i = 0; i < INET_PEERS_MAX; i++) known += (unsigned)ic[0].peer[i].used;
    CHECK(known == 2 && live_of(0) == 2, "the silent ones forgotten: %u known, %u live", known, live_of(0));
    poll_only(0, 400);
    poll_only(3, 1);
    poll_only(0, 5);
    CHECK(live_of(0) == 1, "card 1 silent: not live for card 0 (%u live)", live_of(0));
    uint64_t o0 = ic[0].out;
    frame(fr, 60, bc, mac0, 0x66);
    tx(0, fr, 60);
    CHECK(ic[0].out == o0 + 1, "broadcast to the live one only");
    poll_all(300);
    CHECK(live_of(0) == 2 && live_of(1) == 2, "card 1 back with its hellos");
    /* no room in the guest: frames wait; the once-a-second pass drops them and keeps the hellos */
    poll_all(50);
    memset(tn_got, 0, sizeof tn_got);
    tn_room = 0;
    uint64_t nr = ic[1].notready;
    frame(fr, 60, bc, mac0, 0x77);
    tx(0, fr, 60);
    LOCK(); ic[1].t_hello = host_ns(); net_select(1); inet_poll(1); net_select(0); UNLOCK();
    CHECK(tn_got[1] == 0 && ic[1].notready == nr, "no room: the frame waits");
    poll_all(300);
    CHECK(tn_got[1] == 0 && ic[1].notready == nr + 1 && live_of(1) == 2, "the pass a second dropped it (%llu), peers still live (%u)",
          (unsigned long long)(ic[1].notready - nr), live_of(1));
    tn_room = 1;
    /* reset: the learnt addresses go */
    LOCK(); net_select(1); net_backend_reset(); net_select(0); UNLOCK();
    CHECK(inet_mac_count(&ic[1].macs, host_ns()) == 0, "reset: MAC table empty");
    /* stat */
    char s[4096];
    inet_stat(s, sizeof s);
    CHECK(strstr(s, "internal card 0: network lab, 127.0.0.1:") && strstr(s, "internal card 2: network other") && strstr(s, "peers 2 live of 2 known"),
          "stat: %s", s);
    char small[40];
    inet_stat(small, sizeof small);
    CHECK(strlen(small) < sizeof small, "stat cut to its buffer");
    close(ts); close(ts2); close(busy);
    /* exit: our files go, the others stay */
    inet_exit();
    CHECK(count_files("lab") == 2 && count_files("other") == 0, "at exit: lab %d (the bad and the busy one), other %d", count_files("lab"), count_files("other"));
}

static void test_mac_uuid(void)
{
    uint8_t a[6], b[6], c[6];
    memset(ic, 0, sizeof ic);
    for (int i = 0; i < 16; i++) g_uuid[i] = (uint8_t)(i + 1);
    inet_card_mac(0, a); inet_card_mac(1, b);
    memset(ic, 0, sizeof ic);
    inet_card_mac(0, c);
    CHECK(!memcmp(a, c, 6) && memcmp(a, b, 6) && a[0] == 0x52 && a[1] == 0x54 && a[2] == 0, "-uuid: the same MAC each start, another per card");
    g_uuid[0] ^= 1;
    memset(ic, 0, sizeof ic);
    inet_card_mac(0, c);
    CHECK(memcmp(a, c, 6), "another -uuid, another MAC");
    memset(g_uuid, 0, 16);
}

int main(int argc, char **argv)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&tc_mtx, &ma);
    if (argc < 2) die("usage: test_net_inet SCRATCH");
    snprintf(run, sizeof run, "%s", argv[1]);
    if (chmod(run, 0700)) die("chmod %s", run);
    setenv("XDG_RUNTIME_DIR", run, 1);
    inet_host = &host_inet;
    g_net = 1;
    uint8_t byte;
    CHECK(!test_hex("0", &byte, 1) && !test_hex("0z", &byte, 1) && !test_hex("abcd", &byte, 1),
          "odd, non-hex and oversized inputs refused");
    test_seal();
    test_dgram();
    test_member_file();
    test_names();
    test_mactab();
    test_options();
    test_limits();
    test_network();
    test_mac_uuid();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
