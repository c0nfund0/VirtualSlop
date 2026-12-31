/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_vnc.c - the VNC server's protocol (src/ctl/vnc.c) without sockets:
 * DES against FIPS/known vectors, the handshake with and without a
 * password (3.3, 3.7, 3.8), pixel formats, framebuffer updates (raw,
 * hextile, only what changed, DesktopSize), input messages, malformed
 * input, keysym mapping and -vnc's option rules. tests/test_vnc.sh. */
#include "control_stub.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint8_t out[1 << 20];
static size_t out_n;
static int send_ok = 1;
static int keys_n, ptr_n, qkeys_n;
static uint32_t last_ks, last_code;
static int last_down, last_x, last_y, last_b;
static int scr_w = 64, scr_h = 48;

static int t_send(VncConn *c, const void *p, size_t n)
{
    (void)c;
    if (!send_ok) return 0;
    if (out_n + n <= sizeof out) { memcpy(out + out_n, p, n); out_n += n; }
    return 1;
}
static void t_key(VncConn *c, int down, uint32_t ks) { (void)c; keys_n++; last_down = down; last_ks = ks; }
static void t_qkey(VncConn *c, int down, uint32_t ks, uint32_t code) { (void)c; qkeys_n++; last_down = down; last_ks = ks; last_code = code; }
static void t_ptr(VncConn *c, int b, int x, int y) { (void)c; ptr_n++; last_b = b; last_x = x; last_y = y; }
static void t_init(VncConn *c, int *w, int *h) { (void)c; *w = scr_w; *h = scr_h; }
static const VncOps ops = { t_send, t_key, t_qkey, t_ptr, t_init };

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static int feed(VncConn *c, const void *p, size_t n) { return vnc_feed(c, (const uint8_t *)p, n); }

/* A connection through ClientInit, version "RFB 003.00m"; returns the ServerInit offset */
static size_t open_conn(VncConn *c, const char *pw, int minor)
{
    out_n = 0;
    vnc_conn_init(c, &ops, NULL, pw);
    char v[13];
    snprintf(v, sizeof v, "RFB 003.%03d\n", minor);
    feed(c, v, 12);
    if (minor >= 7) { uint8_t t = pw ? 2 : 1; feed(c, &t, 1); }
    if (pw) {
        size_t at = out_n - 16;
        uint8_t key[8] = { 0 }, resp[16];
        for (int i = 0; i < 8 && pw[i]; i++) {
            uint8_t r = 0;
            for (int k = 0; k < 8; k++) if ((uint8_t)pw[i] & (1u << k)) r |= (uint8_t)(0x80u >> k);
            key[i] = r;
        }
        vnc_des_encrypt(key, out + at, resp);
        vnc_des_encrypt(key, out + at + 8, resp + 8);
        feed(c, resp, 16);
    }
    uint8_t shared = 1;
    size_t si = out_n;
    feed(c, &shared, 1);
    return si;
}

static void test_des(void)
{
    static const struct { const char *k, *p, *c; } v[] = {
        { "133457799BBCDFF1", "0123456789ABCDEF", "85E813540F0AB405" },   /* the classic worked example */
        { "0000000000000000", "0000000000000000", "8CA64DE9C1B123A7" },
        { "FFFFFFFFFFFFFFFF", "FFFFFFFFFFFFFFFF", "7359B2163E4EDC58" },
        { "0123456789ABCDEF", "4E6F772069732074", "3FA40E8A984D4815" },
    };
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) {
        uint8_t k[8], p[8], c[8], want[8];
        for (int j = 0; j < 8; j++) {
            unsigned a, b, d;
            sscanf(v[i].k + 2 * j, "%2x", &a); sscanf(v[i].p + 2 * j, "%2x", &b); sscanf(v[i].c + 2 * j, "%2x", &d);
            k[j] = (uint8_t)a; p[j] = (uint8_t)b; want[j] = (uint8_t)d;
        }
        vnc_des_encrypt(k, p, c);
        CHECK(!memcmp(c, want, 8), "DES vector %zu", i);
    }
}

static void test_handshake(void)
{
    VncConn c;
    size_t si = open_conn(&c, NULL, 8);
    CHECK(!memcmp(out, "RFB 003.008\n", 12), "server version");
    CHECK(out[12] == 1 && out[13] == 1, "3.8: one security type, None");
    CHECK(be32(out + 14) == 0, "3.8: SecurityResult ok without auth");
    CHECK(c.st == VS_MSG, "in message state");
    CHECK(be16(out + si) == 64 && be16(out + si + 2) == 48, "ServerInit size");
    CHECK(out[si + 4] == 32 && out[si + 7] == 1, "32 bpp true colour");
    CHECK(be32(out + si + 20) == 5 && !memcmp(out + si + 24, "vslop", 5), "name");

    si = open_conn(&c, NULL, 3);
    CHECK(be32(out + 12) == 1 && c.st == VS_MSG && si == 16, "3.3: server picks None, no result");
    open_conn(&c, NULL, 7);
    CHECK(out[12] == 1 && out[13] == 1 && out_n == 14 + 24 + 5 && c.st == VS_MSG, "3.7: no SecurityResult for None");
    open_conn(&c, NULL, 889);
    CHECK(c.minor == 8 && c.st == VS_MSG, "3.889 (Apple) as 3.8");

    /* password */
    open_conn(&c, "secret", 8);
    CHECK(out[12] == 1 && out[13] == 2, "VNC auth offered");
    CHECK(be32(out + 14 + 16) == 0 && c.st == VS_MSG, "right password: ok");
    out_n = 0;
    vnc_conn_init(&c, &ops, NULL, "secret");
    feed(&c, "RFB 003.008\n", 12);
    uint8_t t = 1;
    CHECK(!feed(&c, &t, 1) && c.st == VS_CLOSED, "None refused when a password is set");
    out_n = 0;
    vnc_conn_init(&c, &ops, NULL, "secret");
    feed(&c, "RFB 003.008\n\x02", 13);
    uint8_t bad[16] = { 0 };
    CHECK(!feed(&c, bad, 16) && c.auth_failed, "wrong password refused");
    CHECK(be32(out + 14 + 16) == 1 && be32(out + 14 + 20) == 14 && !memcmp(out + 14 + 24, "wrong password", 14), "failure reason sent");
    /* AUD-21: no OS randomness for the DES challenge -> fail closed, never clock-derived bytes */
    out_n = 0;
    vnc_conn_init(&c, &ops, NULL, "secret");
    feed(&c, "RFB 003.008\n", 12);
    uint8_t t2 = 2;
    stub_random_fail = 1;
    CHECK(!feed(&c, &t2, 1) && c.st == VS_CLOSED && out_n == 14, "RNG failure: closed, no challenge sent (AUD-21)");
    stub_random_fail = 0;
    out_n = 0;
    vnc_conn_init(&c, &ops, NULL, NULL);
    CHECK(!feed(&c, "HTTP/1.1 200", 12), "not RFB: closed");
    /* the handshake byte by byte */
    out_n = 0;
    vnc_conn_init(&c, &ops, NULL, NULL);
    const char *hs = "RFB 003.008\n\x01\x01";
    for (int i = 0; i < 14; i++) feed(&c, hs + i, 1);
    CHECK(c.st == VS_MSG, "byte by byte");
}

static void test_messages(void)
{
    VncConn c;
    open_conn(&c, NULL, 8);
    uint8_t key[8] = { 4, 1, 0, 0, 0, 0, 0, 'a' };
    keys_n = 0;
    feed(&c, key, 8);
    CHECK(keys_n == 1 && last_down && last_ks == 'a', "KeyEvent");
    uint8_t ptr[6] = { 5, 5, 0, 10, 0, 20 };
    feed(&c, ptr, 3); feed(&c, ptr + 3, 3);
    CHECK(ptr_n == 1 && last_b == 5 && last_x == 10 && last_y == 20, "PointerEvent split");
    /* cut text of 100000 bytes is skipped */
    uint8_t cut[8] = { 6, 0, 0, 0, 0, 1, 0x86, 0xA0 };
    feed(&c, cut, 8);
    static uint8_t junk[100000];
    memset(junk, 0xFF, sizeof junk);
    CHECK(feed(&c, junk, sizeof junk), "cut text skipped");
    feed(&c, key, 8);
    CHECK(keys_n == 2, "in step after the cut text");
    /* SetEncodings: hextile, desktop size, qemu key */
    uint8_t enc[4 + 4 * 4] = { 2, 0, 0, 4 };
    int32_t e[4] = { 7, VNC_ENC_HEXTILE, VNC_ENC_DESKTOP_SIZE, VNC_ENC_QEMU_KEY };
    for (int i = 0; i < 4; i++) { enc[4 + 4 * i] = (uint8_t)((uint32_t)e[i] >> 24); enc[5 + 4 * i] = (uint8_t)((uint32_t)e[i] >> 16);
                                  enc[6 + 4 * i] = (uint8_t)((uint32_t)e[i] >> 8); enc[7 + 4 * i] = (uint8_t)e[i]; }
    feed(&c, enc, sizeof enc);
    CHECK(c.hextile && c.desktop_size && c.qemu_key, "SetEncodings");
    uint8_t qk[12] = { 255, 0, 0, 1, 0, 0, 0, 'b', 0, 0, 0, 0x30 };
    feed(&c, qk, 12);
    CHECK(qkeys_n == 1 && last_code == 0x30 && last_ks == 'b' && last_down, "QEMU extended key event");
    /* a huge SetEncodings list is walked through */
    uint8_t big[4] = { 2, 0, 0xFF, 0xFF };
    feed(&c, big, 4);
    static uint8_t encs[65535 * 4];
    memset(encs, 0, sizeof encs);
    CHECK(feed(&c, encs, sizeof encs) && !c.hextile, "65535 encodings");
    feed(&c, key, 8);
    CHECK(keys_n == 3, "in step after the list");
    uint8_t qk2[12] = { 255, 0, 0, 1, 0, 0, 0, 'b', 0, 0, 0, 0x30 };
    CHECK(!feed(&c, qk2, 12), "QEMU message without the encoding: closed");
    open_conn(&c, NULL, 8);
    uint8_t unk = 99;
    CHECK(!feed(&c, &unk, 1) && c.st == VS_CLOSED, "unknown type closes");
    /* pixel formats */
    open_conn(&c, NULL, 8);
    uint8_t pf[20] = { 0, 0, 0, 0, 16, 16, 1, 1, 0, 31, 0, 63, 0, 31, 11, 5, 0, 0, 0, 0 };
    feed(&c, pf, 20);
    CHECK(c.pf.bpp == 16 && c.pf.big_endian && c.pf.gmax == 63, "SetPixelFormat 565 BE");
    uint8_t px[4];
    CHECK(vnc_pixel(&c.pf, 0xFF0000, px) == 2 && px[0] == 0xF8 && px[1] == 0x00, "red in 565 BE");
    CHECK(vnc_pixel(&c.pf, 0x00FF00, px) == 2 && px[0] == 0x07 && px[1] == 0xE0, "green in 565 BE");
    uint8_t pf8[20] = { 0, 0, 0, 0, 8, 8, 0, 1, 0, 7, 0, 7, 0, 3, 0, 3, 6, 0, 0, 0 };
    feed(&c, pf8, 20);
    CHECK(vnc_pixel(&c.pf, 0xFFFFFF, px) == 1 && px[0] == 0xFF, "white in BGR233");
    uint8_t cmap[20] = { 0, 0, 0, 0, 8, 8, 0, 0 };
    CHECK(!feed(&c, cmap, 20), "colour map refused");
    open_conn(&c, NULL, 8);
    uint8_t pfbad[20] = { 0, 0, 0, 0, 24, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0 };
    CHECK(!feed(&c, pfbad, 20), "24 bpp refused");
}

/* Decode a framebuffer update in out (32 bpp LE as the default) into fb */
static int decode_update(const uint8_t *p, size_t n, uint32_t *fb, int fw, int *rects, int *newsize_w)
{
    if (n < 4 || p[0] != 0) return 0;
    int nr = be16(p + 2);
    size_t at = 4;
    *rects = nr;
    for (int r = 0; r < nr; r++) {
        if (at + 12 > n) return 0;
        int x = be16(p + at), y = be16(p + at + 2), w = be16(p + at + 4), h = be16(p + at + 6);
        int32_t e = (int32_t)be32(p + at + 8);
        at += 12;
        if (e == VNC_ENC_DESKTOP_SIZE) { *newsize_w = w; continue; }
        if (e == VNC_ENC_RAW) {
            for (int j = 0; j < h; j++)
                for (int i = 0; i < w; i++, at += 4) fb[(y + j) * fw + x + i] = p[at] | p[at + 1] << 8 | (uint32_t)p[at + 2] << 16;
        } else if (e == VNC_ENC_HEXTILE) {
            for (int ty = y; ty < y + h; ty += 16)
                for (int tx = x; tx < x + w; tx += 16) {
                    int tw = x + w - tx < 16 ? x + w - tx : 16, th = y + h - ty < 16 ? y + h - ty : 16;
                    uint8_t f = p[at++];
                    if (f == 1) {
                        for (int j = 0; j < th; j++)
                            for (int i = 0; i < tw; i++, at += 4) fb[(ty + j) * fw + tx + i] = p[at] | p[at + 1] << 8 | (uint32_t)p[at + 2] << 16;
                    } else if (f == 2) {
                        uint32_t v = p[at] | p[at + 1] << 8 | (uint32_t)p[at + 2] << 16;
                        at += 4;
                        for (int j = 0; j < th; j++) for (int i = 0; i < tw; i++) fb[(ty + j) * fw + tx + i] = v;
                    } else return 0;
                }
        } else return 0;
    }
    return at == n;
}

static void test_updates(void)
{
    for (int hex = 0; hex < 2; hex++) {
        VncConn c;
        open_conn(&c, NULL, 8);
        if (hex) { uint8_t enc[12] = { 2, 0, 0, 2, 0, 0, 0, 5, 0xFF, 0xFF, 0xFF, 0x21 }; feed(&c, enc, 12); }
        int w = 50, h = 37, sent;
        uint32_t *cur = calloc((size_t)w * h, 4), *prev = calloc((size_t)w * h, 4), *view = calloc((size_t)w * h, 4);
        for (int i = 0; i < w * h; i++) cur[i] = (i % 7 == 0) ? 0x123456 : 0xABCDEF;
        out_n = 0;
        CHECK(vnc_send_update(&c, cur, w, h, NULL, 0, 0, &sent) && !sent && !out_n, "no request: nothing");
        uint8_t req[10] = { 3, 0, 0, 0, 0, 0, 0, (uint8_t)w, 0, (uint8_t)h };
        feed(&c, req, 10);
        out_n = 0;
        int nr = 0, ns = 0;
        CHECK(vnc_send_update(&c, cur, w, h, NULL, 0, 0, &sent) && sent, "full update sent");
        CHECK(decode_update(out, out_n, view, w, &nr, &ns) && !memcmp(view, cur, (size_t)w * h * 4), "full update decodes (hextile %d)", hex);
        memcpy(prev, cur, (size_t)w * h * 4);
        /* incremental: one pixel changed */
        req[1] = 1;
        feed(&c, req, 10);
        out_n = 0;
        CHECK(vnc_send_update(&c, cur, w, h, prev, w, h, &sent) && !sent && !out_n, "nothing changed: nothing sent");
        cur[20 * w + 33] = 0xFF00FF;
        out_n = 0;
        CHECK(vnc_send_update(&c, cur, w, h, prev, w, h, &sent) && sent, "a change sent");
        CHECK(decode_update(out, out_n, view, w, &nr, &ns) && nr == 1 && !memcmp(view, cur, (size_t)w * h * 4), "one tile, decodes");
        CHECK(out_n < (size_t)(hex ? 4 + 12 + 1 + 16 * 16 * 4 + 1 : 4 + 12 + 16 * 16 * 4 + 1), "only the tile (%zu bytes)", out_n);
        /* a request outside the screen is clipped */
        uint8_t req2[10] = { 3, 0, 0xFF, 0, 0xFF, 0, 0xFF, 0xFF, 0xFF, 0xFF };
        feed(&c, req2, 10);
        out_n = 0;
        CHECK(vnc_send_update(&c, cur, w, h, prev, w, h, &sent) && sent && decode_update(out, out_n, view, w, &nr, &ns), "outside: whole screen");
        free(cur); free(prev); free(view);
    }
    /* resize with and without DesktopSize */
    VncConn c;
    open_conn(&c, NULL, 8);
    uint8_t enc[8] = { 2, 0, 0, 1, 0xFF, 0xFF, 0xFF, 0x21 };
    feed(&c, enc, 8);
    uint8_t req[10] = { 3, 1, 0, 0, 0, 0, 0, 64, 0, 48 };
    feed(&c, req, 10);
    uint32_t *a = calloc(80 * 60, 4), *b = calloc(64 * 48, 4), *v = calloc(80 * 60, 4);
    for (int i = 0; i < 80 * 60; i++) a[i] = (uint32_t)i * 2654435761u & 0xFFFFFF;
    int sent, nr, ns = 0;
    out_n = 0;
    CHECK(vnc_send_update(&c, a, 80, 60, b, 64, 48, &sent) && sent, "resized update");
    CHECK(decode_update(out, out_n, v, 80, &nr, &ns) && ns == 80 && !memcmp(v, a, 80 * 60 * 4), "DesktopSize first, then all of it");
    send_ok = 0;
    feed(&c, req, 10);
    CHECK(!vnc_send_update(&c, a, 80, 60, b, 64, 48, &sent) && c.st == VS_CLOSED, "send failure closes");
    send_ok = 1;
    free(a); free(b); free(v);
}

static void test_keysyms(void)
{
    int ext;
    g_kbd_fi = 0;
    CHECK(vnc_keysym_scan('a', &ext) == 0x1E && !ext, "a");
    CHECK(vnc_keysym_scan('A', &ext) == 0x1E, "A (Shift comes from the viewer)");
    CHECK(vnc_keysym_scan('!', &ext) == 0x02, "! is Shift+1");
    CHECK(vnc_keysym_scan(' ', &ext) == 0x39, "space");
    CHECK(vnc_keysym_scan(0xff0d, &ext) == 0x1C && !ext, "Return");
    CHECK(vnc_keysym_scan(0xff52, &ext) == 0x48 && ext, "Up is E0 48");
    CHECK(vnc_keysym_scan(0xffe1, &ext) == 0x2A, "Shift_L");
    CHECK(vnc_keysym_scan(0xffea, &ext) == 0x38 && ext, "Alt_R is E0 38");
    CHECK(vnc_keysym_scan(0xffbe, &ext) == 0x3B, "F1");
    CHECK(vnc_keysym_scan(0x12345, &ext) == 0, "unknown: none");
    g_kbd_fi = 1;
    CHECK(vnc_keysym_scan(0xF6, &ext) == 0x27, "fi: o umlaut");
    CHECK(vnc_keysym_scan('+', &ext) == 0x0C, "fi: + is the key after 0");
    CHECK(vnc_keysym_scan('@', &ext) == 0x03, "fi: @ is AltGr+2");
    CHECK(vnc_keysym_scan(0x20AC, &ext) == 0x12, "fi: euro");
    g_kbd_fi = 0;
}

static void test_option(void)
{
    char err[300];
    g_vnc_on = 0;
    CHECK(vnc_parse_opt("5901", err, sizeof err) && g_vnc_on, "port");
    CHECK(vnc_parse_opt("127.0.0.1:5902", err, sizeof err), "loopback address");
    CHECK(!vnc_parse_opt("0.0.0.0:5900", err, sizeof err) && strstr(err, "password"), "other address without a password refused");
    CHECK(vnc_parse_opt("0.0.0.0:5900,password=/tmp/x", err, sizeof err), "other address with a password");
    CHECK(vnc_parse_opt("5900,password=pw.txt", err, sizeof err), "loopback with a password");
    /* AUD-10: passwordless VNC while -net user,host is refused (the guest reaches 127.0.0.1 as 10.0.2.2) */
    g_net_nohost = 0;
    CHECK(vnc_pw_required("", err, sizeof err) && strstr(err, "10.0.2.2"), "no password with ,host: required");
    CHECK(!vnc_pw_required("secret", err, sizeof err), "a password satisfies ,host");
    g_net_nohost = 1;
    CHECK(!vnc_pw_required("", err, sizeof err), "nohost default: passwordless allowed (warned at start)");
    g_net_nohost = 1;
    CHECK(!vnc_parse_opt("5900,pass=x", err, sizeof err), "unknown option refused");
    CHECK(vnc_parse_opt("5900,monitor=2", err, sizeof err), "monitor=2");
    CHECK(vnc_parse_opt("0.0.0.0:5900,monitor=4,password=/tmp/x,y", err, sizeof err), "monitor=4 then a password file with a comma");
    CHECK(!vnc_parse_opt("0.0.0.0:5900,monitor=2", err, sizeof err) && strstr(err, "password"), "monitor= does not stand in for a password");
    CHECK(!vnc_parse_opt("5900,monitor=0", err, sizeof err) && !vnc_parse_opt("5900,monitor=5", err, sizeof err) &&
          !vnc_parse_opt("5900,monitor=12", err, sizeof err) && !vnc_parse_opt("5900,monitor=", err, sizeof err) &&
          !vnc_parse_opt("5900,monitor=2,", err, sizeof err), "monitor= out of range refused");
    CHECK(vnc_parse_opt("5900,password=p,monitor=2", err, sizeof err), "after password= all is the file's name (as before)");
    CHECK(vnc_parse_opt("5900", err, sizeof err), "back to monitor 1");
    CHECK(!vnc_parse_opt("5900,password=", err, sizeof err), "empty password file refused");
    CHECK(!vnc_parse_opt("host:5900", err, sizeof err), "a name refused");
    CHECK(!vnc_parse_opt("70000", err, sizeof err), "port range");
}

int main(void)
{
    test_des();
    test_handshake();
    test_messages();
    test_updates();
    test_keysyms();
    test_option();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
