/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_sign_svc.c - the HCS engine's module signing service
 * (src/ctl/sign_svc.c) and the module signature's PKCS#7 (src/core/
 * modsign.c), on Linux:
 *   test_sign_svc units CERT.der
 *       sgn_answer() and sgn_serve() with a stand-in key: every answer,
 *       the guest's hostile requests (unknown types, wrong lengths, a body
 *       over SGN_REQ_MAX, a bad magic, too many requests), a key that fails;
 *   test_sign_svc pkcs7 CERT.der SIG.bin > OUT.p7
 *       modsign_pkcs7() alone (tests/test_sign_svc.sh compares it with
 *       `openssl cms -sign -noattr -nocerts`);
 *   test_sign_svc serve PORT CERT.der KEY.pem N
 *       the service on 127.0.0.1:PORT for N connections, signing through
 *       `openssl pkeyutl` (the stand-in for the host's TPM key), for the
 *       guest's tools/guest-tools/linux/gpup/vslop-sign-file.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "ctl/agent_proto.h"
#include "ctl/sign_svc.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t g_cert[SGN_CERT_MAX];
static size_t g_certn;
static const char *g_key;

static int slurp(const char *path, uint8_t *b, size_t cap, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    *n = fread(b, 1, cap, f);
    int ok = !ferror(f) && *n > 0 && *n < cap;
    fclose(f);
    return ok;
}

/* ------------------------------------------------------------ stand-in keys */
static int fake_fail;
static int fake_cert(void *ctx, const uint8_t **der, size_t *n) { (void)ctx; *der = g_cert; *n = g_certn; return fake_fail != 1; }
static int fake_sign(void *ctx, const uint8_t d[32], uint8_t *sig, size_t cap, size_t *n)
{
    (void)ctx;
    if (fake_fail == 2 || cap < 256) return 0;
    for (int i = 0; i < 256; i++) sig[i] = (uint8_t)(d[i % 32] ^ i);
    *n = fake_fail == 3 ? cap + 1 : 256;   /* 3: a key claiming more than it was given */
    return 1;
}

/* openssl pkeyutl: PKCS#1 v1.5 with SHA-256's DigestInfo, as the TPM key signs */
static int ossl_sign(void *ctx, const uint8_t d[32], uint8_t *sig, size_t cap, size_t *n)
{
    (void)ctx;
    char din[] = "/tmp/vslop-sgn-dXXXXXX", cmd[600];
    int fd = mkstemp(din);
    if (fd < 0) return 0;
    int ok = write(fd, d, 32) == 32;
    close(fd);
    snprintf(cmd, sizeof cmd, "openssl pkeyutl -sign -inkey '%s' -pkeyopt digest:sha256 -in '%s'", g_key, din);
    FILE *p = ok ? popen(cmd, "r") : NULL;
    *n = p ? fread(sig, 1, cap, p) : 0;
    if (p && pclose(p)) ok = 0;
    unlink(din);
    return ok && *n > 0 && *n < cap;
}

/* ------------------------------------------------------------ a socket pair as the transport */
static int fd_read(void *io, void *p, size_t n)
{
    int fd = *(int *)io;
    uint8_t *b = p;
    while (n) {
        ssize_t k = read(fd, b, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        b += k; n -= (size_t)k;
    }
    return 1;
}
static int fd_write(void *io, const void *p, size_t n)
{
    int fd = *(int *)io;
    const uint8_t *b = p;
    while (n) {
        ssize_t k = write(fd, b, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        b += k; n -= (size_t)k;
    }
    return 1;
}

static size_t req(uint8_t *o, uint16_t type, uint32_t id, const void *rest, uint32_t rn, uint32_t claimed)
{
    agp_put_hdr(o, type, claimed);
    agp_p32(o + 8, id);
    if (rn) memcpy(o + 12, rest, rn);
    return 12u + rn;
}

/* the guest's bytes to sgn_serve(); the answers back; how many it answered */
static int serve_bytes(const SgnSigner *s, const uint8_t *in, size_t n, uint8_t *out, size_t cap, size_t *got)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return -1;
    if (write(sv[1], in, n) != (ssize_t)n) return -1;
    shutdown(sv[1], SHUT_WR);
    SgnIo io = { fd_read, fd_write, &sv[0] };
    int r = sgn_serve(&io, s);
    close(sv[0]);
    *got = 0;
    for (;;) {
        ssize_t k = read(sv[1], out + *got, cap - *got);
        if (k <= 0) break;
        *got += (size_t)k;
    }
    close(sv[1]);
    return r;
}

static void units(void)
{
    SgnSigner s = { fake_cert, fake_sign, NULL };
    static uint8_t out[SGN_ANSWER_MAX], b[64];
    uint8_t d[40];
    agp_p32(d, 7);
    agp_p32(d + 4, SGN_ALG_SHA256);
    for (int i = 0; i < 32; i++) d[8 + i] = (uint8_t)i;
    size_t n = sgn_answer(&s, SGN_SIGN_REQ, d, 40, out, sizeof out);
    CHECK(n > 16 && agp_g16(out) == AGP_MAGIC && agp_g16(out + 2) == SGN_ANSWER && agp_g32(out + 4) == n - 8 &&
          agp_g32(out + 8) == 7 && agp_g16(out + 12) == SGN_SIGN_REQ && agp_g16(out + 14) == AGP_R_OK && out[16] == 0x30,
          "a digest signed: the PKCS#7 in the answer (%zu bytes)", n);
    n = sgn_answer(&s, SGN_CERT_REQ, d, 4, out, sizeof out);
    CHECK(n == 16 + g_certn && agp_g16(out + 14) == AGP_R_OK && !memcmp(out + 16, g_cert, g_certn), "the certificate");
    CHECK(!sgn_answer(&s, 99, d, 4, out, sizeof out) && !sgn_answer(&s, AGP_HELLO, d, 4, out, sizeof out), "an unknown type: the connection ends");
    CHECK(!sgn_answer(&s, SGN_CERT_REQ, d, 4, out, SGN_ANSWER_MAX - 1), "too small an answer buffer: nothing");
    n = sgn_answer(&s, SGN_CERT_REQ, d, 3, out, sizeof out);
    CHECK(n == 16 && agp_g16(out + 14) == AGP_R_BAD && agp_g32(out + 8) == 0, "a body without an id: BAD");
    n = sgn_answer(&s, SGN_CERT_REQ, d, 8, out, sizeof out);
    CHECK(n == 16 && agp_g16(out + 14) == AGP_R_BAD && agp_g32(out + 8) == 7, "CERT with a tail: BAD");
    n = sgn_answer(&s, SGN_SIGN_REQ, d, 39, out, sizeof out);
    CHECK(n == 16 && agp_g16(out + 14) == AGP_R_BAD, "SIGN cut short: BAD");
    agp_p32(d + 4, 2);
    n = sgn_answer(&s, SGN_SIGN_REQ, d, 40, out, sizeof out);
    CHECK(n == 16 && agp_g16(out + 14) == AGP_R_UNKNOWN, "another hash: UNKNOWN");
    agp_p32(d + 4, SGN_ALG_SHA256);
    for (int f = 1; f <= 3; f++) {
        fake_fail = f;
        n = sgn_answer(&s, f == 1 ? SGN_CERT_REQ : SGN_SIGN_REQ, d, f == 1 ? 4 : 40, out, sizeof out);
        CHECK(n == 16 && agp_g16(out + 14) == AGP_R_FAILED, "a key that fails (%d): FAILED, nothing else", f);
    }
    fake_fail = 0;
    n = sgn_answer(NULL, SGN_SIGN_REQ, d, 40, out, sizeof out);
    CHECK(n == 16 && agp_g16(out + 14) == AGP_R_FAILED, "no key: FAILED");
    SgnSigner bad_cert = { fake_cert, fake_sign, NULL };
    size_t keep = g_certn;
    g_certn = 10;   /* not a certificate: modsign refuses it */
    n = sgn_answer(&bad_cert, SGN_SIGN_REQ, d, 40, out, sizeof out);
    CHECK(n == 16 && agp_g16(out + 14) == AGP_R_FAILED, "a certificate modsign cannot read: FAILED");
    g_certn = keep;

    /* over a connection */
    static uint8_t in[4096], ans[4 * SGN_ANSWER_MAX];
    size_t k = 0, got;
    k += req(in + k, SGN_CERT_REQ, 1, NULL, 0, 4);
    k += req(in + k, SGN_SIGN_REQ, 2, d + 4, 36, 40);
    int r = serve_bytes(&s, in, k, ans, sizeof ans, &got);
    CHECK(r == 2 && got > 32 && agp_g32(ans + 8) == 1 && agp_g16(ans + 14) == AGP_R_OK, "two requests on one connection: %d", r);
    k = req(in, SGN_CERT_REQ, 1, NULL, 0, 4);
    in[0] ^= 1;
    r = serve_bytes(&s, in, k, ans, sizeof ans, &got);
    CHECK(r == 0 && got == 0, "a bad magic: closed, nothing answered");
    k = req(in, SGN_SIGN_REQ, 1, d + 4, 36, SGN_REQ_MAX + 1);
    r = serve_bytes(&s, in, k, ans, sizeof ans, &got);
    CHECK(r == 0 && got == 0, "a body over SGN_REQ_MAX: closed before it is read");
    k = req(in, 7, 1, NULL, 0, 4);
    r = serve_bytes(&s, in, k, ans, sizeof ans, &got);
    CHECK(r == 0 && got == 0, "an unknown type: closed");
    k = 0;
    for (int i = 0; i < 20; i++) k += req(in + k, SGN_CERT_REQ, (uint32_t)i, NULL, 0, 4);
    r = serve_bytes(&s, in, k, ans, sizeof ans, &got);
    CHECK(r == (int)SGN_REQS_PER_CONN, "at most %u requests a connection: %d", SGN_REQS_PER_CONN, r);
    k = req(in, SGN_SIGN_REQ, 1, d + 4, 10, 40);   /* the body cut short by the guest closing */
    r = serve_bytes(&s, in, k, ans, sizeof ans, &got);
    CHECK(r == 0 && got == 0, "a body cut short: closed");
    memset(b, 0, sizeof b);
    CHECK(!modsign_pkcs7(g_cert, g_certn, b, 0, out, sizeof out) && !modsign_pkcs7(g_cert, g_certn, b, MODSIGN_MAX_SIG + 1, out, sizeof out) &&
          !modsign_pkcs7(g_cert, g_certn, b, 256, out, 100), "modsign: no signature, too long a one, too small a buffer");
    for (size_t cut = 0; cut < g_certn; cut += 7) {   /* every truncation of the certificate: refused or bounded */
        size_t pn = modsign_pkcs7(g_cert, cut, b, 64, out, sizeof out);
        CHECK(pn == 0 || pn <= sizeof out, "a truncated certificate (%zu bytes)", cut);
    }
}

static int serve(int port, int conns)
{
    SgnSigner s = { fake_cert, ossl_sign, NULL };
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 4)) { perror("listen"); return 1; }
    printf("ready\n");
    fflush(stdout);
    for (int i = 0; i < conns; i++) {
        int c = accept(ls, NULL, NULL);
        if (c < 0) break;
        SgnIo io = { fd_read, fd_write, &c };
        sgn_serve(&io, &s);
        close(c);
    }
    close(ls);
    return 0;
}

int main(int argc, char **argv)
{
    const char *cert = argc == 6 ? argv[3] : argc >= 3 ? argv[2] : NULL;   /* serve PORT CERT ...; the others: MODE CERT */
    if (cert && !slurp(cert, g_cert, sizeof g_cert, &g_certn)) { fprintf(stderr, "cannot read %s\n", cert); return 2; }
    if (argc == 3 && !strcmp(argv[1], "units")) {
        units();
        if (fails) { printf("FAIL: %d of %d checks\n", fails, checks); return 1; }
        printf("PASS: signing service: %d checks\n", checks);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "pkcs7")) {
        static uint8_t sig[1024], out[MODSIGN_MAX_OUT];
        size_t sn, n;
        if (!slurp(argv[3], sig, sizeof sig, &sn) || !(n = modsign_pkcs7(g_cert, g_certn, sig, sn, out, sizeof out))) return 1;
        return fwrite(out, 1, n, stdout) == n ? 0 : 1;
    }
    if (argc == 6 && !strcmp(argv[1], "serve")) {
        g_key = argv[4];
        return serve(atoi(argv[2]), atoi(argv[5]));
    }
    fprintf(stderr, "usage: test_sign_svc units CERT | pkcs7 CERT SIG | serve PORT CERT KEY N\n");
    return 2;
}
