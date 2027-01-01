// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_agent.c - the guest agent's host side without a hypervisor:
 *  - the protocol codec and file-name cleaning (src/ctl/agent_proto.c);
 *  - the virtio-serial device (src/dev/dev_virtio_serial.c) driven like
 *    Linux's virtio_console: features and configuration, the multiport
 *    handshake (DEVICE_READY -> DEVICE_ADD, PORT_READY -> PORT_NAME and
 *    PORT_OPEN), the guest opening and closing the port;
 *  - the host agent (src/ctl/agent.c) end to end over the device, with a
 *    real folder: hello, clipboard both ways (and no echo), files from
 *    the guest (names cleaned, never replaced, refused when too big,
 *    partial files deleted on errors and when the guest goes away), files
 *    to the guest through small receive buffers, hostile streams, the
 *    snapshot section and the busy check;
 *  - protocol 2 (test_proto2, test_requests): the interface list's codec
 *    and address formatting with hostile bodies (counts, lengths,
 *    families, prefixes, truncation, trailing bytes), requests and their
 *    answers by id (unasked answers, floods, an old agent, UNKNOWN,
 *    DENIED), the time sent, the automatic sync after a snapshot load and
 *    its rate limit, a clean shutdown falling back to the power button;
 *  - protocol 3 (test_proto3, test_drop): DROP_BEGIN/END's codec with
 *    hostile bodies, names Explorer would parse made harmless, a dropped
 *    batch announced to a protocol 3 guest only, its progress and its
 *    end (files missing, the guest refusing one, a reconnect in the
 *    middle), the cap on files from the guest per run;
 *  - seamless mode (test_seamless): WIN_LIST's codec with hostile bodies,
 *    lists taken only while watching, WIN_WATCH again after a reconnect,
 *    ui_seamless.h's refusals, clipping, placing and drag.
 * tests/test_agent.sh runs it under ASan and UBSan.
 */
#define _GNU_SOURCE   /* struct ucred (clip_x11.h) */
#include <fcntl.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include "control_stub.h"
#include "ui_seamless.h"
#include "../tools/guest-agent/winlist_x11.h"   /* the Linux agent's wmctrl parser */
#include "../tools/guest-agent/clip_x11.h"      /* the Linux agent's X11 clipboard client */

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static char DIRP[256];

/* ------------------------------------------------------------ protocol */
static void test_proto(void)
{
    uint8_t s[64], body[AGP_BODY_MAX];
    AgpDec d;
    size_t n = 0;
    agp_put_hdr(s, AGP_CLIP_TEXT, 3); memcpy(s + 8, "abc", 3); n = 11;
    agp_put_hdr(s + n, AGP_FILE_END, 4); agp_p32(s + n + 8, 77); n += 12;
    agp_dec_init(&d, body);
    int got = 0;
    for (size_t i = 0; i < n;) {      /* one byte at a time */
        size_t k = agp_dec_feed(&d, s + i, 1);
        i += k;
        if (d.ready) {
            if (got == 0) CHECK(d.type == AGP_CLIP_TEXT && d.len == 3 && !memcmp(d.body, "abc", 3), "first message");
            if (got == 1) CHECK(d.type == AGP_FILE_END && d.len == 4 && agp_g32(d.body) == 77, "second message");
            got++;
            agp_dec_next(&d);
        }
        if (!k && !d.ready) break;
    }
    CHECK(got == 2 && !d.bad && !agp_dec_busy(&d), "two messages byte by byte (%d)", got);
    agp_dec_init(&d, body);
    agp_put_hdr(s, AGP_CLIP_TEXT, 3); s[0] ^= 1;
    agp_dec_feed(&d, s, 11);
    CHECK(d.bad, "bad magic breaks the stream");
    CHECK(agp_dec_feed(&d, s, 11) == 0, "nothing taken after that");
    agp_dec_init(&d, body);
    agp_put_hdr(s, AGP_CLIP_TEXT, AGP_BODY_MAX + 1);
    agp_dec_feed(&d, s, 8);
    CHECK(d.bad, "oversize body refused before reading it");
    agp_dec_init(&d, body);
    agp_put_hdr(s, 0, 0);
    agp_dec_feed(&d, s, 8);
    CHECK(d.bad, "type 0 refused");

    static const struct { const char *in; const char *out; } names[] = {
        { "a.txt", "a.txt" }, { "../x", ".._x" }, { "..", NULL }, { ".", NULL }, { "...", NULL }, { "", NULL },
        { "CON", "_CON" }, { "con.txt", "_con.txt" }, { "Com1.log", "_Com1.log" }, { "LPT9", "_LPT9" },
        { "COM10", "COM10" }, { "console", "console" }, { "CON .txt", "_CON .txt" },
        { "a/b\\c:d*e?f\"g<h>i|j", "a_b_c_d_e_f_g_h_i_j" }, { " name. . ", "name" },
        { "x\xe2\x80\xaetxt.exe", "x_txt.exe" }, { "tab\there", "tab_here" }, { "\xff", NULL }, { "a\xc0\xaf", NULL },
        { "\xed\xa0\x80", NULL }, { "h\xc3\xa4ll\xc3\xb6.txt", "h\xc3\xa4ll\xc3\xb6.txt" }, { ".bashrc", ".bashrc" },
        { "C:\\Windows\\system32\\evil.dll", "C__Windows_system32_evil.dll" },
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        char o[AGP_NAME_OUT + 1];
        size_t k = agp_name_clean((const uint8_t *)names[i].in, strlen(names[i].in), o);
        if (!names[i].out) CHECK(k == 0, "name \"%s\" refused (got \"%s\")", names[i].in, k ? o : "");
        else CHECK(k && !strcmp(o, names[i].out), "name \"%s\" -> \"%s\" (got \"%s\")", names[i].in, names[i].out, k ? o : "(refused)");
    }
    char big[300], o[AGP_NAME_OUT + 1];
    memset(big, 'a', 250); memcpy(big + 250, ".txt", 5);
    size_t k = agp_name_clean((const uint8_t *)big, 254, o);
    CHECK(k == AGP_NAME_OUT && !strcmp(o + k - 4, ".txt"), "long name cut to %u bytes, extension kept (%u)", AGP_NAME_OUT, (unsigned)k);
    CHECK(agp_name_clean((const uint8_t *)big, 256, o) == 0, "over 255 bytes refused");
    for (int i = 0; i < 250; i += 2) { big[i] = (char)0xC3; big[i + 1] = (char)0xA4; }   /* two-byte characters */
    memcpy(big + 250, "z", 2);
    k = agp_name_clean((const uint8_t *)big, 251, o);
    CHECK(k && k <= AGP_NAME_OUT && agp_utf8_ok((const uint8_t *)o, k), "cut at a character boundary");
    CHECK(agp_name_clean((const uint8_t *)"a\0b", 3, o) == 0, "NUL refused");
    char v[64];
    CHECK(agp_name_variant("a.txt", 1, v, sizeof v) && !strcmp(v, "a (1).txt"), "variant a (1).txt: %s", v);
    CHECK(agp_name_variant(".bashrc", 2, v, sizeof v) && !strcmp(v, ".bashrc (2)"), "variant .bashrc (2): %s", v);
    CHECK(agp_name_variant("noext", 10, v, sizeof v) && !strcmp(v, "noext (10)"), "variant noext (10): %s", v);
    CHECK(agp_name_variant("a.tar.gz", 99, v, sizeof v) && !strcmp(v, "a.tar (99).gz"), "variant 99: %s", v);
    CHECK(!agp_name_variant("a", 100, v, sizeof v), "variant 100 refused");
    CHECK(!agp_name_variant("abc", 1, v, 6), "variant too long for the buffer");
    CHECK(agp_utf8_ok((const uint8_t *)"\xf0\x9f\x98\x80", 4) && !agp_utf8_ok((const uint8_t *)"\xf4\x90\x80\x80", 4) &&
          !agp_utf8_ok((const uint8_t *)"\xe0\x80\x80", 3), "UTF-8 checks");
}


/* ------------------------------------------------------------ protocol 2 codec */
static void ifl_sample(AgpIfList *l)
{
    memset(l, 0, sizeof *l);
    l->n = 2;
    snprintf(l->ifs[0].name, sizeof l->ifs[0].name, "eth0");
    static const uint8_t mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    memcpy(l->ifs[0].mac, mac, 6); l->ifs[0].has_mac = 1;
    l->ifs[0].naddr = 2;
    l->ifs[0].addr[0].family = 4; l->ifs[0].addr[0].prefix = 24;
    static const uint8_t v4[4] = { 10, 0, 2, 15 };
    memcpy(l->ifs[0].addr[0].a, v4, 4);
    l->ifs[0].addr[1].family = 6; l->ifs[0].addr[1].prefix = 64;
    static const uint8_t v6[16] = { 0xfe, 0xc0, 0, 0, 0, 0, 0, 0, 0x50, 0x54, 0, 0xff, 0xfe, 0x12, 0x34, 0x56 };
    memcpy(l->ifs[0].addr[1].a, v6, 16);
    snprintf(l->ifs[1].name, sizeof l->ifs[1].name, "Wi Fi;\x1b[2J\xc3\xa4");
    l->ifs[1].naddr = 1;
    l->ifs[1].addr[0].family = 4; l->ifs[1].addr[0].prefix = 8;
    static const uint8_t w4[4] = { 192, 168, 1, 200 };
    memcpy(l->ifs[1].addr[0].a, w4, 4);
}
#define SAMPLE_TEXT "eth0 52:54:00:12:34:56 10.0.2.15/24 fec0::5054:ff:fe12:3456/64; Wi_Fi__[2J__ - 192.168.1.200/8"

static void test_proto2(void)
{
    static uint8_t b[AGP_INFO_MAX + 64];
    AgpIfList l, o;
    uint32_t id = 0;
    char t[4096];
    ifl_sample(&l);
    uint32_t n = agp_put_info(b, sizeof b, 77, &l);
    CHECK(n > 5 && agp_parse_info(b, n, &id, &o) && id == 77 && o.n == 2, "interface list round trip (%u bytes)", n);
    agp_fmt_ifs(&o, t, sizeof t);
    CHECK(!strcmp(t, SAMPLE_TEXT), "formatted, the name cleaned: %s", t);
    for (uint32_t k = 0; k < n; k++) CHECK(!agp_parse_info(b, k, &id, &o), "cut to %u bytes: refused", k);
    b[n] = 0;
    CHECK(!agp_parse_info(b, n + 1, &id, &o), "a trailing byte: refused");
    /* hostile fields, one at a time; offsets in the sample's body */
    static const struct { uint32_t off; uint8_t v; const char *what; } bad[] = {
        { 4, 17, "17 interfaces" }, { 5, 0, "an empty name" }, { 5, 64, "a 64-byte name" },
        { 10, 5, "a 5-byte MAC" }, { 17, 9, "9 addresses" }, { 18, 5, "family 5" }, { 19, 33, "IPv4 prefix 33" },
        { 24, 4, "IPv6 address said to be IPv4 (lengths no longer add up)" }, { 25, 129, "IPv6 prefix 129" },
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        uint8_t c[sizeof b];
        memcpy(c, b, n);
        c[bad[i].off] = bad[i].v;
        CHECK(!agp_parse_info(c, n, &id, &o), "%s: refused", bad[i].what);
    }
    CHECK(!agp_parse_info(b, AGP_INFO_MAX + 1, &id, &o), "over AGP_INFO_MAX: refused");
    /* the largest list: 16 interfaces of 63-byte names and 8 IPv6 addresses */
    memset(&l, 0, sizeof l);
    l.n = AGP_IFS;
    for (uint32_t k = 0; k < AGP_IFS; k++) {
        memset(l.ifs[k].name, 'n', AGP_IFNAME_MAX); l.ifs[k].has_mac = 1; l.ifs[k].naddr = AGP_IF_ADDRS;
        for (uint32_t j = 0; j < AGP_IF_ADDRS; j++) { l.ifs[k].addr[j].family = 6; l.ifs[k].addr[j].prefix = 128; memset(l.ifs[k].addr[j].a, 0xAB, 16); }
    }
    n = agp_put_info(b, sizeof b, 1, &l);
    CHECK(n == AGP_INFO_MAX && agp_parse_info(b, n, &id, &o) && o.n == AGP_IFS, "the largest list (%u of %u bytes)", n, AGP_INFO_MAX);
    size_t k = agp_fmt_ifs(&o, t, 1000);
    CHECK(k < 1000 && k >= 4 && !strcmp(t + k - 4, " ...") && t[k] == 0, "cut at a whole interface: %zu bytes", k);
    CHECK(agp_put_info(b, 100, 1, &l) == 0, "agp_put_info: too small a buffer");
    /* addresses */
    static const struct { uint8_t fam, pre; uint8_t a[16]; const char *s; } ad[] = {
        { 4, 0, { 0 }, "0.0.0.0/0" }, { 4, 32, { 255, 255, 255, 255 }, "255.255.255.255/32" },
        { 6, 0, { 0 }, "::/0" }, { 6, 128, { [15] = 1 }, "::1/128" },
        { 6, 64, { 0xfe, 0x80, [15] = 1 }, "fe80::1/64" },
        { 6, 64, { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1 }, "2001:db8::1:0:0:1/64" },
        { 6, 64, { 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 4, 0, 0 }, "1:0:2:0:3:0:4:0/64" },
        { 6, 48, { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, "2001:db8::/48" },
        { 6, 96, { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 1, 2, 3, 4 }, "::ffff:102:304/96" },
    };
    for (size_t i = 0; i < sizeof ad / sizeof ad[0]; i++) {
        AgpAddr a;
        a.family = ad[i].fam; a.prefix = ad[i].pre; memcpy(a.a, ad[i].a, 16);
        agp_fmt_addr(&a, t, 64);
        CHECK(!strcmp(t, ad[i].s), "address %s (got %s)", ad[i].s, t);
    }
    memset(&l, 0, sizeof l);
    agp_fmt_ifs(&l, t, sizeof t);
    CHECK(!strcmp(t, "none"), "no interfaces: none");
    uint16_t ty, st;
    uint8_t r[9] = { 1, 0, 0, 0, 10, 0, 2, 0, 0 };
    CHECK(agp_parse_reply(r, 8, &id, &ty, &st) && id == 1 && ty == AGP_POWER && st == AGP_R_DENIED, "reply parsed");
    CHECK(!agp_parse_reply(r, 9, &id, &ty, &st) && !agp_parse_reply(r, 7, &id, &ty, &st), "reply of another length refused");
}

/* ------------------------------------------------------------ the guest driver */
#define SLOT 6
static uint64_t BAR;
static uint32_t cfg_rd(int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)SLOT << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void cfg_wr(int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)SLOT << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}
static uint64_t mr(uint32_t off, int sz) { return mmio_read(BAR + off, sz); }
static void mw(uint32_t off, int sz, uint64_t v) { mmio_write(BAR + off, sz, v); }
static uint8_t status(void) { return (uint8_t)mr(0x14, 1); }
static void g_put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g_get(uint64_t a, void *p, size_t n) { if (!gpa_read(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g16(uint64_t a, uint16_t v) { g_put(a, &v, 2); }
static uint16_t r16(uint64_t a) { uint16_t v; g_get(a, &v, 2); return v; }

enum { Q_RX0, Q_TX0, Q_CRX, Q_CTX, Q_RX1, Q_TX1, NQ };
static const uint16_t QSZ[NQ] = { 128, 128, 32, 32, 128, 128 };
static uint64_t qbase(int q) { return 0x100000u + 0x10000u * (uint64_t)q; }
static uint64_t qdesc(int q) { return qbase(q); }
static uint64_t qavail(int q) { return qbase(q) + 0x8000; }
static uint64_t qused(int q) { return qbase(q) + 0xC000; }
static uint16_t aidx[NQ], useen[NQ];

static void desc(int q, uint16_t i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next)
{
    uint8_t e[16];
    memcpy(e, &addr, 8); memcpy(e + 8, &len, 4); memcpy(e + 12, &flags, 2); memcpy(e + 14, &next, 2);
    g_put(qdesc(q) + 16u * i, e, 16);
}
static void avail_add(int q, uint16_t head)
{
    g16(qavail(q) + 4 + 2u * (aidx[q] % QSZ[q]), head);
    aidx[q]++;
    g16(qavail(q) + 2, aidx[q]);
}
static void qkick(int q) { mw(0x1800 + 4u * (uint32_t)q, 2, (uint64_t)q); }
static int used_next(int q, uint32_t *id, uint32_t *len)
{
    if (r16(qused(q) + 2) == useen[q]) return 0;
    uint8_t e[8];
    g_get(qused(q) + 4 + 8u * (useen[q] % QSZ[q]), e, 8);
    memcpy(id, e, 4); memcpy(len, e + 4, 4);
    useen[q]++;
    return 1;
}

#define CRXB 0x300000u          /* control receive buffers, 256 bytes each */
#define RXB  0x400000u          /* port 1 receive buffers, rx_size each */
#define TXB  0x800000u          /* port 1 / control transmit */
static uint32_t rx_size = 4096;
static void post_rx(int q, uint16_t i)
{
    uint64_t a = q == Q_CRX ? CRXB + 256u * i : RXB + (uint64_t)rx_size * i;
    desc(q, i, a, q == Q_CRX ? 256 : rx_size, VIRTQ_DESC_F_WRITE, 0);
    avail_add(q, i);
}

static int drv_setup(int multiport)
{
    mw(0x14, 1, 0);
    memset(aidx, 0, sizeof aidx); memset(useen, 0, sizeof useen);
    mw(0x14, 1, 1); mw(0x14, 1, 3);
    uint64_t feat = (multiport ? 2ull : 0) | VIRTIO_F_VERSION_1;
    mw(0x08, 4, 0); mw(0x0C, 4, (uint32_t)feat);
    mw(0x08, 4, 1); mw(0x0C, 4, (uint32_t)(feat >> 32));
    mw(0x14, 1, 0x0B);
    if (!(status() & 8)) return 0;
    for (int q = 0; q < NQ; q++) {
        mw(0x16, 2, (uint64_t)q);
        CHECK(mr(0x18, 2) == QSZ[q], "queue %d size %u", q, (unsigned)mr(0x18, 2));
        mw(0x18, 2, QSZ[q]);
        mw(0x20, 8, qdesc(q)); mw(0x28, 8, qavail(q)); mw(0x30, 8, qused(q));
        uint8_t z[0x4000]; memset(z, 0, sizeof z);
        g_put(qavail(q), z, 4 + 2u * QSZ[q] + 2); g_put(qused(q), z, 4 + 8u * QSZ[q] + 2);
        mw(0x1C, 2, 1);
    }
    mw(0x14, 1, 0x0F);
    if (status() != 0x0F) return 0;
    for (uint16_t i = 0; i < 8; i++) post_rx(Q_CRX, i);
    qkick(Q_CRX);
    return 1;
}

/* control messages from the driver */
static uint16_t ctx_slot;
static void ctl_send(uint32_t id, uint16_t ev, uint16_t val, uint32_t len)
{
    uint8_t m[8];
    agp_p32(m, id); agp_p16(m + 4, ev); agp_p16(m + 6, val);
    uint64_t a = TXB + 0x200000u + 16u * ctx_slot;
    g_put(a, m, 8);
    desc(Q_CTX, (uint16_t)(ctx_slot % 32), a, len, 0, 0);
    avail_add(Q_CTX, (uint16_t)(ctx_slot % 32));
    ctx_slot++;
    qkick(Q_CTX);
}
/* control messages from the device: up to max, as (id, event, value, name) */
static struct { uint32_t id; uint16_t ev, val; char name[64]; } cm[16];
static int ctl_recv(void)
{
    int n = 0;
    uint32_t id, len;
    while (n < 16 && used_next(Q_CRX, &id, &len)) {
        uint8_t b[256];
        g_get(CRXB + 256u * id, b, 256);
        cm[n].id = agp_g32(b); cm[n].ev = agp_g16(b + 4); cm[n].val = agp_g16(b + 6);
        size_t k = len > 8 ? len - 8 : 0;
        if (k > 63) k = 63;
        memcpy(cm[n].name, b + 8, k); cm[n].name[k] = 0;
        n++;
        post_rx(Q_CRX, (uint16_t)id);   /* the buffer goes back, as Linux does */
    }
    return n;
}

/* port 1 traffic */
static uint16_t tx_slot;
static void port_write(const void *p, uint32_t n)
{
    uint64_t a = TXB + (uint64_t)(tx_slot % 16) * 0x11000;
    g_put(a, p, n);
    desc(Q_TX1, (uint16_t)(tx_slot % 128), a, n, 0, 0);
    avail_add(Q_TX1, (uint16_t)(tx_slot % 128));
    tx_slot++;
    qkick(Q_TX1);
}
static void msg_write(uint16_t type, const void *b, uint32_t n)
{
    static uint8_t m[AGP_CHUNK + 64];
    agp_put_hdr(m, type, n);
    memcpy(m + 8, b, n);
    port_write(m, 8 + n);
}
static void rx_fill(void)
{
    for (uint16_t i = 0; i < 128; i++) post_rx(Q_RX1, i);
    qkick(Q_RX1);
}
/* what the host sent: decoded, buffers given back */
static uint8_t gbody[AGP_BODY_MAX];
static AgpDec gdec;
typedef struct { uint16_t type; uint32_t len; uint8_t *b; } GMsg;
static GMsg gm[256];
static int ngm;
static uint8_t gfile[1 << 20];
static uint32_t gfile_n;
static int gfile_end, gfile_start;
static uint64_t gfile_size;
static uint32_t gfile_id;
static void guest_read(void)
{
    uint32_t id, len;
    static uint8_t b[65536];
    while (used_next(Q_RX1, &id, &len)) {
        CHECK(len <= rx_size, "receive length within the buffer");
        g_get(RXB + (uint64_t)rx_size * id, b, len);
        size_t off = 0;
        while (off < len) {
            size_t k = agp_dec_feed(&gdec, b + off, len - off);
            off += k;
            CHECK(!gdec.bad, "host stream well formed");
            if (gdec.bad) return;
            if (gdec.ready) {
                if (gdec.type == AGP_FILE_DATA) {   /* collected, not kept as messages */
                    uint32_t dl = gdec.len - 4;
                    if (gfile_n + dl <= sizeof gfile) memcpy(gfile + gfile_n, gdec.body + 4, dl);
                    gfile_n += dl;
                } else if (gdec.type == AGP_FILE_START) {
                    gfile_start++; gfile_n = 0; gfile_id = agp_g32(gdec.body); gfile_size = agp_g64(gdec.body + 8);
                } else if (gdec.type == AGP_FILE_END) gfile_end++;
                size_t ml = gdec.len;   /* one copy of the length, bounded by the decoder's own limit, restated */
                if (ngm < 256 && gdec.type != AGP_FILE_DATA && ml <= AGP_BODY_MAX) {
                    gm[ngm].type = gdec.type; gm[ngm].len = (uint32_t)ml;
                    gm[ngm].b = (uint8_t *)malloc(ml + 1);
                    if (!gm[ngm].b) return;
                    memcpy(gm[ngm].b, gdec.body, ml); gm[ngm].b[ml] = 0;
                    ngm++;
                }
                agp_dec_next(&gdec);
            }
        }
        post_rx(Q_RX1, (uint16_t)id);
    }
    qkick(Q_RX1);
}
static void gm_clear(void) { for (int i = 0; i < ngm; i++) free(gm[i].b); ngm = 0; }
static GMsg *gm_find(uint16_t type)
{
    for (int i = ngm - 1; i >= 0; i--) if (gm[i].type == type) return &gm[i];
    return NULL;
}
static int pump(int rounds)
{
    for (int i = 0; i < rounds; i++) { vser_poll(); guest_read(); }
    return 0;
}

/* the handshake up to an open port */
static void handshake(void)
{
    CHECK(drv_setup(1), "driver set-up with MULTIPORT");
    ctl_send(0, 0, 1, 8);              /* DEVICE_READY */
    int n = ctl_recv();
    CHECK(n == 1 && cm[0].id == 1 && cm[0].ev == 1 && cm[0].val == 1, "DEVICE_ADD port 1 (%d msgs, ev %u id %u)", n, cm[0].ev, cm[0].id);
    rx_fill();
    ctl_send(1, 3, 1, 8);              /* PORT_READY */
    n = ctl_recv();
    CHECK(n == 2 && cm[0].ev == 7 && cm[0].id == 1 && !strcmp(cm[0].name, AGP_PORT_NAME), "PORT_NAME %s (%d msgs)", cm[0].name, n);
    CHECK(n == 2 && cm[1].ev == 6 && cm[1].id == 1 && cm[1].val == 1, "host side PORT_OPEN 1");
    CHECK(!vser_guest_open(), "not open by the guest yet");
    ctl_send(1, 6, 1, 8);              /* the guest program opens it */
    CHECK(vser_guest_open(), "open by the guest");
    agp_dec_init(&gdec, gbody);
    gm_clear();
}
static void hello(uint32_t caps)
{
    uint8_t h[16];
    agp_p16(h, 1); agp_p16(h + 2, 0); agp_p32(h + 4, caps); memcpy(h + 8, "testagnt", 8);
    msg_write(AGP_HELLO, h, 16);
    pump(2);
}

static void test_device(void)
{
    CHECK(cfg_rd(0, 2) == 0x1AF4 && cfg_rd(2, 2) == 0x1043, "1AF4:1043 at 00:06.0 (got %04X:%04X)", cfg_rd(0, 2), cfg_rd(2, 2));
    CHECK((cfg_rd(8, 4) >> 8) == 0x078000, "class 0780");
    cfg_wr(4, 2, 6);
    BAR = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    CHECK(BAR != 0, "BAR0 placed");
    mw(0x00, 4, 0); uint32_t f0 = (uint32_t)mr(0x04, 4);
    mw(0x00, 4, 1); uint32_t f1 = (uint32_t)mr(0x04, 4);
    CHECK(f0 == 2 && f1 == 1, "features: MULTIPORT + VERSION_1 (%x %x)", f0, f1);
    CHECK(mr(0x1004, 4) == 2, "max_nr_ports 2");
    CHECK(mr(0x12, 2) == NQ, "six queues");

    /* without MULTIPORT the port never appears */
    CHECK(drv_setup(0), "driver set-up without MULTIPORT");
    ctl_send(0, 0, 1, 8);
    CHECK(ctl_recv() == 0, "no DEVICE_ADD without MULTIPORT");

    handshake();
    /* hostile control messages: short, unknown ids and events, repeats */
    ctl_send(1, 3, 1, 4);              /* short: ignored */
    ctl_send(9, 3, 1, 8);              /* PORT_READY for a port that does not exist */
    ctl_send(0, 0, 1, 8);              /* DEVICE_READY again */
    ctl_send(1, 5, 0, 8);              /* RESIZE: the device's to send */
    ctl_send(1, 4, 1, 8);              /* CONSOLE_PORT */
    ctl_send(7, 6, 1, 8);              /* PORT_OPEN for another port */
    CHECK(ctl_recv() == 0, "nothing answered to repeated or bogus control messages");
    CHECK(!(status() & VIRTIO_S_NEEDS_RST), "device still running");
    /* the port restarted (Windows' vioserial: D0Exit clears HostConnected,
     * D0Entry sends PORT_READY again): the host end must say open again */
    ctl_send(1, 6, 0, 8);              /* D0Exit: the guest program's side closes */
    ctl_send(1, 3, 1, 8);              /* D0Entry: PORT_READY again */
    int nr = ctl_recv();
    CHECK(nr == 2 && cm[0].ev == 7 && cm[1].ev == 6 && cm[1].id == 1 && cm[1].val == 1,
          "a repeated PORT_READY gets PORT_NAME and PORT_OPEN 1 again (%d msgs)", nr);
    for (int i = 0; i < 40; i++) ctl_send(1, 3, 1, 8);   /* a flood with no buffers taken: bounded */
    CHECK(!(status() & VIRTIO_S_NEEDS_RST), "device still running after a PORT_READY flood");
    nr = 0;
    for (int k, i = 0; i < 20 && (k = ctl_recv()) > 0; i++) { nr += k; vser_poll(); }
    CHECK(nr >= 2 && nr <= 80, "flood answered, bounded (%d msgs)", nr);
    ctl_send(1, 6, 1, 8);
    CHECK(vser_guest_open(), "open again after the restart");
    ctl_send(1, 6, 0, 8);
    CHECK(!vser_guest_open(), "closed by the guest");
    ctl_send(1, 6, 1, 8);
    CHECK(vser_guest_open(), "reopened");
    /* data on port 0's queue: taken and thrown away */
    uint8_t junk[16] = { 0 };
    desc(Q_TX0, 0, TXB + 0x300000u, 16, 0, 0);
    g_put(TXB + 0x300000u, junk, 16);
    avail_add(Q_TX0, 0); qkick(Q_TX0);
    uint32_t id, len;
    CHECK(used_next(Q_TX0, &id, &len) && id == 0, "port 0 data given back");
    /* device reset closes the port */
    mw(0x14, 1, 0);
    CHECK(!vser_guest_open(), "reset closes the port");
}

/* ------------------------------------------------------------ the agent */
static int file_is(const char *name, const uint8_t *data, size_t n)
{
    char p[512];
    snprintf(p, sizeof p, "%s/%s", DIRP, name);
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    uint8_t *b = (uint8_t *)malloc(n + 1);
    size_t got = fread(b, 1, n + 1, f);
    fclose(f);
    int ok = got == n && !memcmp(b, data, n);
    free(b);
    return ok;
}
static int dir_count(void)
{
    DIR *d = opendir(DIRP);
    int n = 0;
    struct dirent *e;
    while (d && (e = readdir(d))) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
    if (d) closedir(d);
    return n;
}
static uint32_t done_status(uint32_t want_id)
{
    for (int i = ngm - 1; i >= 0; i--)
        if (gm[i].type == AGP_FILE_DONE && agp_g32(gm[i].b) == want_id) return agp_g32(gm[i].b + 4);
    return 0xFFFFFFFFu;
}
static void send_file(uint32_t id, const char *name, const uint8_t *data, uint64_t size, uint32_t n, int end)
{
    uint8_t h[16 + 256];
    agp_p32(h, id); agp_p32(h + 4, 0); agp_p64(h + 8, size);
    size_t nl = strlen(name);
    memcpy(h + 16, name, nl);
    msg_write(AGP_FILE_START, h, (uint32_t)(16 + nl));
    static uint8_t c[AGP_CHUNK + 4];
    for (uint32_t off = 0; off < n;) {
        uint32_t k = n - off > 30000 ? 30000 : n - off;
        agp_p32(c, id); memcpy(c + 4, data + off, k);
        msg_write(AGP_FILE_DATA, c, 4 + k);
        off += k;
    }
    if (end) { agp_p32(h, id); msg_write(AGP_FILE_END, h, 4); }
    pump(2);
}

static void test_agent(void)
{
    BAR = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    handshake();
    CHECK(!agent_connected(), "not connected before hello");
    /* messages before hello are ignored */
    msg_write(AGP_CLIP_TEXT, "early", 5);
    pump(1);
    uint32_t gen = 0;
    size_t n = 0;
    CHECK(agent_clip_from_guest(&gen, &n) == NULL, "clipboard before hello ignored");
    hello(AGP_CAP_ALL);
    CHECK(agent_connected(), "connected after hello");
    GMsg *h = gm_find(AGP_HELLO);
    CHECK(h && h->len >= 8 && agp_g16(h->b) == AGP_VERSION && agp_g32(h->b + 4) == AGP_CAP_ALL, "host hello with all caps");

    /* a guest that answers every hello (the 0.5.1 Linux agent) must not get
     * one answer per hello: that was a loop of thousands a second */
    gm_clear();
    for (int i = 0; i < 50; i++) hello(AGP_CAP_ALL);
    int hn = 0;
    for (int i = 0; i < ngm; i++) hn += gm[i].type == AGP_HELLO;
    CHECK(hn <= 1, "50 repeated hellos at once: at most one answer (got %d)", hn);
    CHECK(agent_connected(), "still connected after repeated hellos");

    /* clipboard from the guest */
    msg_write(AGP_CLIP_TEXT, "guest text \xc3\xa4", 13);
    pump(1);
    char *t = agent_clip_from_guest(&gen, &n);
    CHECK(t && n == 13 && !strcmp(t, "guest text \xc3\xa4"), "guest clipboard arrives");
    free(t);
    CHECK(agent_clip_from_guest(&gen, &n) == NULL, "only once per change");
    msg_write(AGP_CLIP_TEXT, "bad \xff", 5);
    pump(1);
    CHECK(agent_clip_from_guest(&gen, &n) == NULL, "not UTF-8: ignored");
    /* the same text coming back from the host clipboard is not echoed */
    CHECK(agent_clip_to_guest("guest text \xc3\xa4", 13) == 0, "no echo of the guest's own text");
    /* clipboard to the guest */
    gm_clear();
    CHECK(agent_clip_to_guest("host text", 9) == 1, "host text sent");
    pump(1);
    GMsg *c = gm_find(AGP_CLIP_TEXT);
    CHECK(c && c->len == 9 && !memcmp(c->b, "host text", 9), "guest gets the host text");
    msg_write(AGP_CLIP_TEXT, "host text", 9);   /* the guest agent setting it raises its own change */
    pump(1);
    CHECK(agent_clip_from_guest(&gen, &n) == NULL, "host text coming back is not taken as the guest's");
    /* only what the guest holds now is skipped, not what it once had */
    gm_clear();
    CHECK(agent_clip_to_guest("host text", 9) == 1, "the text the guest holds: nothing to do");
    pump(1);
    CHECK(gm_find(AGP_CLIP_TEXT) == NULL, "... and nothing sent");
    msg_write(AGP_CLIP_TEXT, "guest 2", 7);
    pump(1);
    free(agent_clip_from_guest(&gen, &n));
    gm_clear();
    CHECK(agent_clip_to_guest("host text", 9) == 1, "the host's older text copied again");
    pump(1);
    CHECK(gm_find(AGP_CLIP_TEXT) != NULL, "... is sent again");
    gm_clear();
    agent_clip_to_guest("guest 2", 7);
    pump(1);
    CHECK(gm_find(AGP_CLIP_TEXT) != NULL, "the guest's older text copied again on the host is sent");
    hello(AGP_CAP_ALL);   /* the guest's agent started again: its clipboard is empty */
    pump(1);
    gm_clear();
    agent_clip_to_guest("guest 2", 7);
    pump(1);
    CHECK(gm_find(AGP_CLIP_TEXT) != NULL, "the same text is sent to an agent that started again");
    CHECK(agent_clip_to_guest("\xff", 1) == -1, "non-UTF-8 host text refused");
    /* The control port's "clipboard set" with non-ASCII text, as
     * tools/vslop_ctl.py sends it (UTF-8; it used to send latin-1, so
     * a-umlaut arrived as the byte E4 and was refused). */
    {
        static CtlConn cc;
        char err[128];
        CHECK(ctl_parse_opt("5555,token=agent-test-token", err, sizeof err), "control option: %s", err);
        ctl_conn_init(&cc, stub_send, 0);
        stub_out_n = 0;
        const char *login = "agent-test-token\n";
        ctl_feed(&cc, (const uint8_t *)login, strlen(login));
        CHECK(stub_out_n && !strncmp((const char *)stub_out, "OK", 2), "control login");
        gm_clear();
        stub_out_n = 0;
        const char *l1 = "clipboard set \xc3\xa4\xc3\xb6 \xe2\x82\xac \\xc3\\xa5\\n2\n";   /* "ae oe euro" raw, then escapes */
        ctl_feed(&cc, (const uint8_t *)l1, strlen(l1));
        stub_out[stub_out_n < stub_out_cap ? stub_out_n : 0] = 0;
        CHECK(!strncmp((const char *)stub_out, "OK clipboard sent (13 bytes)", 28), "UTF-8 clipboard set: %s", (const char *)stub_out);
        pump(1);
        c = gm_find(AGP_CLIP_TEXT);
        CHECK(c && c->len == 13 && !memcmp(c->b, "\xc3\xa4\xc3\xb6 \xe2\x82\xac \xc3\xa5\n2", 13), "guest gets the UTF-8 text");
        stub_out_n = 0;
        const char *l2 = "clipboard set \xe4\n";   /* latin-1 a-umlaut: not UTF-8 */
        ctl_feed(&cc, (const uint8_t *)l2, strlen(l2));
        stub_out[stub_out_n < stub_out_cap ? stub_out_n : 0] = 0;
        CHECK(strstr((const char *)stub_out, "ERR clipboard: not UTF-8") != NULL, "latin-1 refused clearly: %s", (const char *)stub_out);
    }
    /* a 1 MiB clipboard */
    char *bigt = (char *)malloc(AGP_CLIP_MAX);
    memset(bigt, 'x', AGP_CLIP_MAX);
    gm_clear();
    CHECK(agent_clip_to_guest(bigt, AGP_CLIP_MAX) == 1, "1 MiB of text sent");
    pump(20);
    c = gm_find(AGP_CLIP_TEXT);
    CHECK(c && c->len == AGP_CLIP_MAX, "1 MiB arrives whole");
    CHECK(agent_clip_to_guest(bigt, AGP_CLIP_MAX + 1) == -1, "over 1 MiB refused");
    free(bigt);

    /* a file from the guest */
    static uint8_t data[300000];
    for (size_t i = 0; i < sizeof data; i++) data[i] = (uint8_t)(i * 13 + (i >> 11));
    gm_clear();
    send_file(10, "report.txt", data, sizeof data, sizeof data, 1);
    CHECK(done_status(10) == AGP_E_OK, "file 10 done ok (%u)", done_status(10));
    CHECK(file_is("report.txt", data, sizeof data), "report.txt on the host, same bytes");
    send_file(11, "report.txt", data, 1000, 1000, 1);
    CHECK(done_status(11) == AGP_E_OK && file_is("report (1).txt", data, 1000), "second report.txt -> report (1).txt");
    CHECK(file_is("report.txt", data, sizeof data), "first one not replaced");
    send_file(12, "../../escape.txt", data, 10, 10, 1);
    CHECK(done_status(12) == AGP_E_OK && file_is(".._.._escape.txt", data, 10), "../../escape.txt stays inside, cleaned");
    send_file(13, "CON", data, 5, 5, 1);
    CHECK(done_status(13) == AGP_E_OK && file_is("_CON", data, 5), "CON -> _CON");
    send_file(14, "empty", data, 0, 0, 1);
    CHECK(done_status(14) == AGP_E_OK && file_is("empty", data, 0), "an empty file");
    int files = dir_count();
    /* refusals */
    send_file(20, "..", data, 5, 5, 1);
    CHECK(done_status(20) == AGP_E_NAME, "name .. refused (%u)", done_status(20));
    send_file(21, "huge", data, AGENT_FILE_MAX + 1, 100, 1);
    CHECK(done_status(21) == AGP_E_TOO_BIG, "over the per-file limit refused (%u)", done_status(21));
    send_file(22, "short", data, 1000, 500, 1);
    CHECK(done_status(22) == AGP_E_PROTO, "END before the size refused (%u)", done_status(22));
    send_file(23, "long", data, 100, 500, 0);
    CHECK(done_status(23) == AGP_E_PROTO, "more data than the size refused (%u)", done_status(23));
    send_file(24, "half", data, 5000, 3000, 0);
    uint8_t idb[4];
    agp_p32(idb, 24);
    msg_write(AGP_FILE_CANCEL, idb, 4);
    pump(1);
    agp_p32(idb, 99);
    msg_write(AGP_FILE_END, idb, 4);
    pump(1);
    CHECK(done_status(99) == AGP_E_PROTO, "END of an unknown file refused");
    CHECK(dir_count() == files, "no file left by refused or cancelled transfers (%d, %d)", dir_count(), files);
    /* the guest closing the port mid-file deletes the partial file */
    send_file(25, "cut", data, 5000, 3000, 0);
    CHECK(dir_count() == files + 1, "partial file while receiving");
    const char *why = NULL;
    CHECK(agent_busy(&why), "busy while receiving");
    CHECK(!agent_mid_message(), "a file transfer is not a message for a snapshot save to wait out");
    ctl_send(1, 6, 0, 8);
    CHECK(dir_count() == files, "partial file deleted when the guest closes the port");
    CHECK(!agent_busy(&why), "not busy after");
    {   /* half a message from the guest: busy, and one a snapshot save lets the guest finish (control.c) */
        uint8_t hm[8 + 4];
        agp_put_hdr(hm, AGP_FILE_END, 4);
        agp_p32(hm + 8, 99);
        port_write(hm, 6);
        pump(1);
        CHECK(agent_busy(&why) && agent_mid_message() && strstr(why, "middle of a message"), "half a message: mid-message");
        port_write(hm + 6, 6);
        pump(1);
        CHECK(!agent_busy(&why) && !agent_mid_message(), "the rest of it: not any more");
    }
    ctl_send(1, 6, 1, 8);
    agp_dec_init(&gdec, gbody);
    hello(AGP_CAP_ALL);

    /* a file to the guest through small buffers */
    char p[512];
    snprintf(p, sizeof p, "%s/send.bin", DIRP);
    FILE *f = fopen(p, "wb");
    fwrite(data, 1, sizeof data, f);
    fclose(f);
    char err[256];
    rx_size = 1024;                    /* 128 KB of receive buffers for a 300 KB file */
    for (uint16_t i = 0; i < 128; i++) desc(Q_RX1, i, RXB + (uint64_t)rx_size * i, rx_size, VIRTQ_DESC_F_WRITE, 0);
    gm_clear(); gfile_start = gfile_end = 0; gfile_n = 0;
    CHECK(agent_send_name("send.bin", err, sizeof err), "drop send.bin queued (%s)", err);
    pump(200);
    CHECK(gfile_start == 1 && gfile_end == 1 && gfile_size == sizeof data && gfile_n == sizeof data &&
          !memcmp(gfile, data, sizeof data), "send.bin arrives whole (%d %d %u)", gfile_start, gfile_end, gfile_n);
    GMsg *s = gm_find(AGP_FILE_START);
    CHECK(s && s->len == 16 + 8 && !memcmp(s->b + 16, "send.bin", 8), "its name");
    CHECK(agent_busy(&why), "busy until the guest says done");
    uint8_t dn[8];
    agp_p32(dn, gfile_id); agp_p32(dn + 4, 0);
    msg_write(AGP_FILE_DONE, dn, 8);
    pump(1);
    CHECK(!agent_busy(&why), "done");
    /* by path, as a window drop */
    gfile_start = gfile_end = 0;
    CHECK(agent_send_path(p, err, sizeof err), "drop by path queued");
    pump(200);
    CHECK(gfile_start == 1 && gfile_end == 1 && gfile_n == sizeof data, "by path arrives");
    agp_p32(dn, gfile_id); agp_p32(dn + 4, AGP_E_NOSPACE);
    msg_write(AGP_FILE_DONE, dn, 8);
    pump(1);
    CHECK(!agent_busy(&why), "a failed DONE ends it too");
    rx_size = 4096;
    for (uint16_t i = 0; i < 128; i++) desc(Q_RX1, i, RXB + (uint64_t)rx_size * i, rx_size, VIRTQ_DESC_F_WRITE, 0);
    CHECK(!agent_send_name("../send.bin", err, sizeof err), "drop ../ refused");
    CHECK(!agent_send_name("nothere", err, sizeof err), "drop of a missing file refused");
    CHECK(!agent_send_name("", err, sizeof err), "empty name refused");
    snprintf(p, sizeof p, "%s/sub", DIRP);
    mkdir(p, 0755);
    gfile_start = 0;
    CHECK(agent_send_path(p, err, sizeof err), "a folder by path is queued...");
    pump(5);
    CHECK(gfile_start == 0 && !agent_busy(&why), "...and refused when its turn comes");
    rmdir(p);
    /* a guest that does not take files */
    hello(AGP_CAP_CLIP_TO_GUEST);
    CHECK(!agent_send_name("send.bin", err, sizeof err), "no files to a guest without the cap");
    hello(AGP_CAP_ALL);

    /* snapshot section round trip */
    SnapBuf sb = { 0 };
    snap_save_vser(&sb);
    SnapRd r = { sb.p + 12, sb.n - 12, 0, 0 };
    CHECK(sb.n > 12 && snap_load_vser(&r, 0), "snapshot section reads back");
    r.i = 0;
    CHECK(snap_load_vser(&r, 1) && vser_guest_open(), "and applies (port still open)");
    free(sb.p);
    hello(AGP_CAP_ALL);

    /* hostile streams */
    uint8_t bad[16];
    agp_put_hdr(bad, AGP_CLIP_TEXT, 4); bad[1] ^= 0x40;
    port_write(bad, 12);
    pump(1);
    CHECK(!agent_connected(), "bad magic: the session is broken");
    msg_write(AGP_CLIP_TEXT, "after", 5);
    pump(1);
    CHECK(agent_clip_from_guest(&gen, &n) == NULL, "nothing taken from a broken stream");
    ctl_send(1, 6, 0, 8); ctl_send(1, 6, 1, 8);
    agp_dec_init(&gdec, gbody);
    hello(AGP_CAP_ALL);
    CHECK(agent_connected(), "reopening the port starts a new session");
    msg_write(AGP_HELLO, "x", 1);      /* too short a hello */
    pump(1);
    CHECK(!agent_connected(), "short hello breaks the session");
    ctl_send(1, 6, 0, 8); ctl_send(1, 6, 1, 8);
    hello(AGP_CAP_ALL);
    /* a chain too long to read: two 1 MiB descriptors */
    CHECK(agent_connected(), "connected before the long chain");
    desc(Q_TX1, 0, TXB, 1u << 20, VIRTQ_DESC_F_NEXT, 1);
    desc(Q_TX1, 1, TXB, 1u << 20, 0, 0);
    avail_add(Q_TX1, 0); qkick(Q_TX1);
    CHECK(!agent_connected(), "a chain over VSER_CHAIN_MAX breaks the session, unread");
    CHECK(!(status() & VIRTIO_S_NEEDS_RST), "device still running after it");
    mw(0x14, 1, 0);                    /* device reset: session over */
    CHECK(!agent_connected(), "reset ends the session");
}


/* ------------------------------------------------------------ protocol 2 requests */
static void hello_v(uint16_t ver, uint32_t caps)
{
    uint8_t h[16];
    agp_p16(h, ver); agp_p16(h + 2, 0); agp_p32(h + 4, caps); memcpy(h + 8, "testagnt", 8);
    msg_write(AGP_HELLO, h, 16);
    pump(2);
}
static void reply(uint32_t id, uint16_t type, uint16_t st)
{
    uint8_t b[8];
    agp_p32(b, id); agp_p16(b + 4, type); agp_p16(b + 6, st);
    msg_write(AGP_REPLY, b, 8);
    pump(1);
}
static uint64_t fake_utc(void) { return 1800000000ull * 1000000000ull + 123456789ull; }
/* the host sleeping: the wall clock moves on, the awake clock does not */
static uint64_t utc_add, aw_add;
static uint64_t fake_utc_run(void) { return fake_utc() + host_ns() + utc_add; }
static uint64_t fake_awake(void) { return host_ns() + aw_add; }
static int count_type(uint16_t type) { int k = 0; for (int i = 0; i < ngm; i++) k += gm[i].type == type; return k; }
static void reconnect(uint16_t ver, uint32_t caps)
{
    ctl_send(1, 6, 0, 8); ctl_send(1, 6, 1, 8);
    agp_dec_init(&gdec, gbody);
    gm_clear();
    hello_v(ver, caps);
}

static void test_requests(void)
{
    char t[4096];
    uint32_t id = 0;
    handshake();
    /* a 0.3 agent (protocol 1): asked nothing it cannot do */
    hello_v(1, AGP_CAP_ALL);
    CHECK(agent_connected() && !gm_find(AGP_INFO_REQ), "protocol 1 agent: connected, no interface request sent");
    CHECK(agent_request(AGENT_REQ_INFO, 0, &id) == AGENT_R_OLD && agent_request(AGENT_REQ_POWER, AGP_POWER_OFF, &id) == AGENT_R_OLD &&
          agent_request(AGENT_REQ_TIME, 0, &id) == AGENT_R_OLD, "every request: update the guest tools");
    CHECK(agent_ip(t, sizeof t, 100) == AGENT_R_OLD && strstr(agent_result_text(AGENT_R_OLD), "update the guest tools"), "agent ip: too old");
    agent_status(t, sizeof t);
    CHECK(strstr(t, "update the guest tools") != NULL, "status says so: %s", t);
    uint32_t before = (uint32_t)pm_pwrbtn_presses;
    int timer = -1;
    CHECK(agent_clean_shutdown(0, &timer) == 0 && timer == 1, "clean shutdown with an old agent: the power button");
    pump(1); pm_poll();
    CHECK(!count_type(AGP_POWER), "...and nothing sent to the agent");
    CHECK((uint32_t)pm_pwrbtn_presses == before + 1, "the button pressed (%u -> %u)", before, (unsigned)pm_pwrbtn_presses);

    /* protocol 2: the interfaces asked for at hello, the time sent */
    reconnect(2, AGP_CAP_ALL | AGP_CAP_V2);
    GMsg *q = gm_find(AGP_TIME_SET);
    CHECK(q && count_type(AGP_TIME_SET) == 1 && q->len == 16, "the time sent at hello (a restarted agent fixes a clock already behind)");
    if (q) reply(agp_g32(q->b), AGP_TIME_SET, AGP_R_OK);
    q = gm_find(AGP_INFO_REQ);
    CHECK(q && q->len == 4, "interface request sent at hello");
    uint32_t qid = q ? agp_g32(q->b) : 0;
    AgpIfList l;
    ifl_sample(&l);
    static uint8_t b[AGP_INFO_MAX];
    uint32_t n = agp_put_info(b, sizeof b, qid + 1, &l);
    msg_write(AGP_INFO, b, n);                       /* not the id asked: dropped */
    pump(1);
    CHECK(agent_connected() && agent_ip(t, sizeof t, 0) != AGENT_R_OK, "an answer with another id: not taken");
    agp_p32(b, 0);
    msg_write(AGP_INFO, b, n);
    pump(1);
    CHECK(agent_ip(t, sizeof t, 0) != AGENT_R_OK, "id 0: not taken");
    gm_clear();
    agent_request(AGENT_REQ_INFO, 0, &id);
    CHECK(id == qid && !gm_find(AGP_INFO_REQ), "a second ask joins the one waiting");
    agp_p32(b, qid);
    msg_write(AGP_INFO, b, n);
    pump(1);
    CHECK(agent_result(AGENT_REQ_INFO, qid) == AGENT_R_OK, "answered");
    CHECK(agent_ip(t, sizeof t, 0) == AGENT_R_OK && !strcmp(t, SAMPLE_TEXT), "agent ip: %s", t);
    agent_status(t, sizeof t);
    CHECK(strstr(t, "guest interfaces: eth0 ") && !strstr(t, "update the guest tools"), "status lists them");
    host_sleep_ms(AGENT_IP_FRESH_MS + 10);
    gm_clear();
    CHECK(agent_ip(t, sizeof t, 0) == AGENT_R_OK && !strcmp(t, SAMPLE_TEXT), "an old list: answered at once");
    pump(1);
    CHECK(gm_find(AGP_INFO_REQ) != NULL, "...and a new one asked for");
    /* a flood of unasked answers: dropped, the list unchanged, the session up */
    memset(&l, 0, sizeof l);
    l.n = 1; snprintf(l.ifs[0].name, sizeof l.ifs[0].name, "evil");
    n = agp_put_info(b, sizeof b, qid, &l);
    for (int i = 0; i < 2000; i++) {
        if (i % 2) msg_write(AGP_INFO, b, n);
        else reply((uint32_t)i, (uint16_t)(i % 16), (uint16_t)i);
        if (i % 64 == 0) pump(1);
    }
    pump(2);
    CHECK(agent_connected() && agent_ip(t, sizeof t, 0) == AGENT_R_OK && !strcmp(t, SAMPLE_TEXT), "after 2000 unasked answers: %s", t);
    /* a malformed list breaks the session */
    agent_request(AGENT_REQ_INFO, 0, &id);   /* stale after AGENT_IP_FRESH_MS? not yet: joins nothing, asks again */
    b[4] = 17;
    msg_write(AGP_INFO, b, n);
    pump(1);
    CHECK(!agent_connected() && agent_ip(t, sizeof t, 0) != AGENT_R_OK, "17 interfaces: the session ends, the list with it");
    reconnect(2, AGP_CAP_ALL | AGP_CAP_V2);

    /* shutdown and reboot */
    gm_clear();
    CHECK(agent_request(AGENT_REQ_POWER, AGP_POWER_REBOOT, &id) == AGENT_R_SENT, "reboot asked");
    pump(1);
    q = gm_find(AGP_POWER);
    CHECK(q && q->len == 8 && agp_g32(q->b) == id && agp_g32(q->b + 4) == AGP_POWER_REBOOT, "the guest gets POWER reboot");
    uint32_t id2;
    CHECK(agent_request(AGENT_REQ_POWER, AGP_POWER_OFF, &id2) == AGENT_R_BUSY, "a second one while it waits: busy");
    reply(id, AGP_TIME_SET, AGP_R_OK);
    reply(id + 1, AGP_POWER, AGP_R_OK);
    CHECK(agent_result(AGENT_REQ_POWER, id) == AGENT_R_SENT, "answers of another type or id: still waiting");
    reply(id, AGP_POWER, AGP_R_OK);
    CHECK(agent_result(AGENT_REQ_POWER, id) == AGENT_R_OK, "answered OK");
    reply(id, AGP_POWER, AGP_R_FAILED);
    CHECK(agent_result(AGENT_REQ_POWER, id) == AGENT_R_FAILED && agent_connected(), "then failed in the guest");
    agent_request(AGENT_REQ_POWER, AGP_POWER_OFF, &id);
    reply(id, AGP_POWER, AGP_R_UNKNOWN);
    CHECK(agent_result(AGENT_REQ_POWER, id) == AGENT_R_OLD, "UNKNOWN: update the guest tools");
    agent_request(AGENT_REQ_POWER, AGP_POWER_OFF, &id);
    host_sleep_ms(AGENT_REPLY_MS + 10);
    CHECK(agent_result(AGENT_REQ_POWER, id) == AGENT_R_TIMEOUT, "no answer: timeout");
    CHECK(agent_wait(AGENT_REQ_POWER, AGP_POWER_OFF, 200) == AGENT_R_TIMEOUT, "agent_wait gives up");
    host_sleep_ms(AGENT_REPLY_MS + 10);
    pump(1);
    gm_clear();
    CHECK(agent_clean_shutdown(0, &timer) == 0 && timer == 1, "clean shutdown, the agent silent: the power button");
    pump(1); pm_poll();
    CHECK(count_type(AGP_POWER) == 1, "...after asking the agent once");
    CHECK((uint32_t)pm_pwrbtn_presses == before + 2, "the button pressed");
    host_sleep_ms(AGENT_REPLY_MS + 10);

    /* the clock */
    agent_set_clock(fake_utc);                    /* the host's clock jumped: the time sent by itself */
    gm_clear();
    pump(2);
    q = gm_find(AGP_TIME_SET);
    CHECK(q && count_type(AGP_TIME_SET) == 1, "a jump of the host's clock: the time sent by itself");
    if (q) reply(agp_g32(q->b), AGP_TIME_SET, AGP_R_OK);
    gm_clear();
    CHECK(agent_request(AGENT_REQ_TIME, 0, &id) == AGENT_R_SENT, "time-sync asked");
    pump(1);
    q = gm_find(AGP_TIME_SET);
    CHECK(q && q->len == 16 && agp_g32(q->b) == id && agp_g32(q->b + 4) == 123456789u && agp_g64(q->b + 8) == 1800000000ull,
          "the guest gets the host's time");
    reply(id, AGP_TIME_SET, AGP_R_DENIED);
    CHECK(agent_result(AGENT_REQ_TIME, id) == AGENT_R_DENIED, "DENIED (%d)", agent_result(AGENT_REQ_TIME, id));
    {   /* `agent` says so, for the manager's details pane */
        static char st[8192];
        agent_status(st, sizeof st);
        CHECK(strstr(st, "\nguest clock: not set: the guest agent is not allowed"), "agent status: the clock not set: %s", st);
        CHECK(agent_request(AGENT_REQ_TIME, 0, &id) == AGENT_R_SENT, "time-sync asked again");
        pump(1);
        reply(id, AGP_TIME_SET, AGP_R_OK);
        agent_status(st, sizeof st);
        CHECK(!strstr(st, "guest clock"), "set: no such line");
    }
    /* automatic: after a snapshot load, once; then rate-limited */
    host_sleep_ms(AGENT_TSYNC_MIN_S * 1000 + 10);
    SnapBuf sb = { 0 };
    snap_save_vser(&sb);
    SnapRd r = { sb.p + 12, sb.n - 12, 0, 0 };
    CHECK(sb.n > 12 && snap_load_vser(&r, 1), "snapshot section loads");
    free(sb.p);
    agp_dec_init(&gdec, gbody);
    gm_clear();
    pump(2);
    CHECK(!count_type(AGP_TIME_SET), "not before the agent's hello");
    hello_v(2, AGP_CAP_ALL | AGP_CAP_V2);
    pump(2);
    q = gm_find(AGP_TIME_SET);
    CHECK(count_type(AGP_TIME_SET) == 1 && q, "after a load: the time sent by itself (%d)", count_type(AGP_TIME_SET));
    if (q) reply(agp_g32(q->b), AGP_TIME_SET, AGP_R_OK);
    agent_time_sync_soon();
    pump(3);
    CHECK(count_type(AGP_TIME_SET) == 1, "a resume right after: not again within %u s", AGENT_TSYNC_MIN_S);
    host_sleep_ms(AGENT_TSYNC_MIN_S * 1000 + 10);
    pump(2);
    CHECK(count_type(AGP_TIME_SET) == 2, "...but once that has passed (%d)", count_type(AGP_TIME_SET));
    q = gm_find(AGP_TIME_SET);
    if (q) reply(agp_g32(q->b), AGP_TIME_SET, AGP_R_OK);
    /* the host woke (WM_POWERBROADCAST): sent at once, the rate limit or not */
    agent_set_awake_clock(fake_awake);
    agent_set_clock(fake_utc_run);   /* a jump itself: noticed, held back by the rate limit */
    host_sleep_ms(1100);
    pump(2);
    gm_clear();
    agent_host_woke();
    pump(2);
    q = gm_find(AGP_TIME_SET);
    CHECK(q && count_type(AGP_TIME_SET) == 1, "the host woke: the time sent within %u s of the last (%d)", AGENT_TSYNC_MIN_S, count_type(AGP_TIME_SET));
    if (q) reply(agp_g32(q->b), AGP_TIME_SET, AGP_R_OK);
    /* the sleep detector: the wall clock against the awake clock, not host_ns() */
    gm_clear();
    utc_add += 3600ull * 1000000000ull; aw_add += 3600ull * 1000000000ull;   /* both moved: awake, not asleep */
    pump(2);
    host_sleep_ms(AGENT_TSYNC_MIN_S * 1000 + 10);
    pump(2);
    CHECK(!count_type(AGP_TIME_SET), "wall and awake clocks moved together: nothing sent (%d)", count_type(AGP_TIME_SET));
    utc_add += 9ull * 3600 * 1000000000ull; aw_add += 2ull * 1000000000ull;   /* 9 h asleep, 2 s awake */
    pump(2);
    q = gm_find(AGP_TIME_SET);
    CHECK(q && count_type(AGP_TIME_SET) == 1 && fake_utc_run() / 1000000000ull - agp_g64(q->b + 8) <= 2,
          "the host slept 9 h (the wall clock moved, the awake clock not): the time sent");
    if (q) reply(agp_g32(q->b), AGP_TIME_SET, AGP_R_OK);
    agent_set_awake_clock(NULL);
    agent_set_clock(NULL);
    mw(0x14, 1, 0);
    CHECK(!agent_connected() && agent_request(AGENT_REQ_INFO, 0, &id) == AGENT_R_NOAGENT, "reset: no agent to ask");
}

/* ------------------------------------------------------------ protocol 3 */
static void test_proto3(void)
{
    uint8_t b[16];
    uint32_t bt, nf;
    agp_p32(b, 7); agp_p32(b + 4, 3);
    CHECK(agp_parse_drop(AGP_DROP_BEGIN, b, 8, &bt, &nf) && bt == 7 && nf == 3, "DROP_BEGIN 7, 3 files");
    CHECK(!agp_parse_drop(AGP_DROP_BEGIN, b, 7, &bt, &nf) && !agp_parse_drop(AGP_DROP_BEGIN, b, 9, &bt, &nf), "DROP_BEGIN of 7 or 9 bytes refused");
    CHECK(!agp_parse_drop(AGP_FILE_END, b, 8, &bt, &nf), "another type refused");
    agp_p32(b + 4, 0);
    CHECK(!agp_parse_drop(AGP_DROP_BEGIN, b, 8, &bt, &nf), "a batch of no files refused");
    CHECK(agp_parse_drop(AGP_DROP_END, b, 8, &bt, &nf) && nf == 0, "DROP_END: none received is fine");
    agp_p32(b + 4, AGP_DROP_FILES_MAX + 1);
    CHECK(!agp_parse_drop(AGP_DROP_BEGIN, b, 8, &bt, &nf) && !agp_parse_drop(AGP_DROP_END, b, 8, &bt, &nf), "over AGP_DROP_FILES_MAX refused");
    agp_p32(b + 4, 0xFFFFFFFFu);
    CHECK(!agp_parse_drop(AGP_DROP_END, b, 8, &bt, &nf), "u32 max refused");
    agp_p32(b, 0); agp_p32(b + 4, 1);
    CHECK(!agp_parse_drop(AGP_DROP_BEGIN, b, 8, &bt, &nf), "batch 0 refused");
    static const struct { const char *in, *out; } dn[] = {
        { "a.url", "a.url_" }, { "A.LNK", "A.LNK_" }, { "x.scf", "x.scf_" }, { "lib.Library-MS", "lib.Library-MS_" },
        { "s.searchConnector-ms", "s.searchConnector-ms_" }, { "desktop.ini", "desktop.ini_" }, { "DESKTOP.INI", "DESKTOP.INI_" },
        { "autorun.inf", "autorun.inf_" }, { "a.lnk.txt", "a.lnk.txt" }, { "lnk", "lnk" }, { "url.txt", "url.txt" },
        { "my desktop.ini.bak", "my desktop.ini.bak" }, { "x.urls", "x.urls" }, { ".lnk", ".lnk_" },
    };
    for (size_t i = 0; i < sizeof dn / sizeof dn[0]; i++) {
        char o[AGP_NAME_OUT + 2];
        snprintf(o, sizeof o, "%s", dn[i].in);
        size_t k = agp_name_defuse(o, sizeof o);
        CHECK(k == strlen(dn[i].out) && !strcmp(o, dn[i].out), "defuse \"%s\" -> \"%s\" (got \"%s\")", dn[i].in, dn[i].out, o);
    }
    /* a cleaned name of the longest length still fits with its '_' */
    char big[300], o[AGP_NAME_OUT + 2];
    memset(big, 'a', 250); memcpy(big + 250, ".url", 5);
    size_t k = agp_name_clean((const uint8_t *)big, 254, o);
    CHECK(k == AGP_NAME_OUT && agp_name_defuse(o, sizeof o) == AGP_NAME_OUT + 1 && !strcmp(o + AGP_NAME_OUT - 4, ".url_"), "longest .url name defused");
    snprintf(o, 7, "%s", "ab.url");
    CHECK(agp_name_defuse(o, 7) == 0, "no room for the '_': refused");
    CHECK(!strcmp(agp_err_text(AGP_E_LIMIT), "too many files"), "AGP_E_LIMIT's text");
}

static GMsg *gm_nth(uint16_t type, int k)
{
    for (int i = 0; i < ngm; i++) if (gm[i].type == type && k-- == 0) return &gm[i];
    return NULL;
}
static int gm_index(uint16_t type)
{
    for (int i = 0; i < ngm; i++) if (gm[i].type == type) return i;
    return -1;
}
/* The guest takes every file the host sends: FILE_DONE with st after each END. */
static int gfile_answered;            /* FILE_ENDs guest_take() answered */
static void guest_take(uint32_t st, int rounds)
{
    for (int r = 0; r < rounds; r++) {
        pump(20);
        if (gfile_end > gfile_answered) {
            uint8_t dn[8];
            gfile_answered = gfile_end;
            agp_p32(dn, gfile_id); agp_p32(dn + 4, st);
            msg_write(AGP_FILE_DONE, dn, 8);
            pump(1);
        }
    }
}
/* a test file, 0600 as vslop's own */
static FILE *wopen(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    return fd < 0 ? NULL : fdopen(fd, "wb");
}
static void mkfile(const char *name, size_t n, char *path, size_t cap)
{
    snprintf(path, cap, "%s/%s", DIRP, name);
    FILE *f = wopen(path);
    for (size_t i = 0; f && i < n; i++) fputc((int)(i & 0xFF), f);
    if (f) fclose(f);
}
static void test_drop(void)
{
    BAR = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    handshake();
    hello_v(3, AGP_CAP_ALL | AGP_CAP_DROP);
    CHECK(agent_connected() && agent_files_to_guest(), "a protocol 3 guest connected, files allowed");
    char p1[512], p2[512], p3[512], miss[512], err[256];
    mkfile("d1.bin", 70000, p1, sizeof p1);
    mkfile("d2.txt", 10, p2, sizeof p2);
    mkfile("d3", 0, p3, sizeof p3);
    snprintf(miss, sizeof miss, "%s/not-there", DIRP);
    AgentDropState ds;
    agent_drop_state(&ds);
    uint32_t gen0 = ds.gen;

    /* three files dropped together: one batch, announced first, ended last */
    gm_clear(); gfile_start = gfile_end = gfile_answered = 0;
    const char *three[] = { p1, p2, p3 };
    CHECK(agent_send_paths(three, 3, err, sizeof err) == 3, "three files queued (%s)", err);
    pump(4);
    CHECK(agent_drop_state(&ds) && ds.files == 3 && ds.ok == 0, "a batch of 3 going on (%d %u)", ds.active, ds.files);
    GMsg *b = gm_find(AGP_DROP_BEGIN);
    int ib = gm_index(AGP_DROP_BEGIN), is = gm_index(AGP_FILE_START);
    CHECK(b && b->len == 8 && agp_g32(b->b + 4) == 3 && ib >= 0 && ib < is, "DROP_BEGIN (3 files) before the first FILE_START");
    uint32_t batch = b ? agp_g32(b->b) : 0;
    CHECK(batch != 0, "the batch has an id");
    CHECK(!gm_find(AGP_DROP_END), "no DROP_END while files are going");
    guest_take(AGP_E_OK, 30);
    GMsg *e = gm_find(AGP_DROP_END);
    CHECK(gfile_end == 3 && e && e->len == 8 && agp_g32(e->b) == batch && agp_g32(e->b + 4) == 3, "DROP_END after the third file, 3 well (%d)", gfile_end);
    CHECK(gm_index(AGP_DROP_END) > gm_index(AGP_FILE_END), "the end after the files");
    CHECK(!agent_drop_state(&ds) && ds.gen == gen0 + 1 && ds.ok == 3 && ds.failed == 0, "the batch over: 3 of 3 (gen %u)", ds.gen);
    const char *why;
    CHECK(!agent_busy(&why), "not busy after the batch");

    /* a missing file and one the guest refuses: counted, and the end says 1 */
    gm_clear(); gfile_start = gfile_end = gfile_answered = 0;
    const char *mixed[] = { miss, p2 };
    CHECK(agent_send_paths(mixed, 2, err, sizeof err) == 2, "two queued, one missing");
    guest_take(AGP_E_NOSPACE, 10);
    e = gm_find(AGP_DROP_END);
    CHECK(e && agp_g32(e->b + 4) == 0, "DROP_END: none received well");
    CHECK(!agent_drop_state(&ds) && ds.ok == 0 && ds.failed == 2 && ds.gen == gen0 + 2, "both counted as failed (%u %u)", ds.ok, ds.failed);
    gm_clear(); gfile_start = gfile_end = gfile_answered = 0;
    CHECK(agent_send_paths(mixed, 2, err, sizeof err) == 2, "again");
    guest_take(AGP_E_OK, 10);
    e = gm_find(AGP_DROP_END);
    CHECK(e && agp_g32(e->b + 4) == 1 && !agent_drop_state(&ds) && ds.ok == 1 && ds.failed == 1, "1 of 2: the missing one failed");

    /* a single `drop` is a batch of one */
    gm_clear(); gfile_start = gfile_end = gfile_answered = 0;
    CHECK(agent_send_name("d2.txt", err, sizeof err), "drop d2.txt (%s)", err);
    guest_take(AGP_E_OK, 10);
    b = gm_find(AGP_DROP_BEGIN); e = gm_find(AGP_DROP_END);
    CHECK(b && agp_g32(b->b + 4) == 1 && e && agp_g32(e->b + 4) == 1, "one file: DROP_BEGIN 1 and DROP_END 1");

    /* more than fit in the queue: the first AGENT_QUEUE taken, one batch */
    {
        static const char *many[AGENT_QUEUE + 5];
        for (int i = 0; i < AGENT_QUEUE + 5; i++) many[i] = p3;
        gm_clear(); gfile_start = gfile_end = gfile_answered = 0;
        CHECK(agent_send_paths(many, AGENT_QUEUE + 5, err, sizeof err) == AGENT_QUEUE && strstr(err, "at most"), "%d of %d queued: %s", AGENT_QUEUE, AGENT_QUEUE + 5, err);
        guest_take(AGP_E_OK, 200);
        e = gm_find(AGP_DROP_END);
        CHECK(gfile_end == AGENT_QUEUE && e && agp_g32(e->b + 4) == AGENT_QUEUE && count_type(AGP_DROP_BEGIN) == 1, "all %d in one batch (%d ends)", AGENT_QUEUE, gfile_end);
    }

    /* the guest goes away mid-batch: the rest goes to its next session, announced again */
    gm_clear(); gfile_start = gfile_end = gfile_answered = 0;
    rx_size = 1024;
    for (uint16_t i = 0; i < 128; i++) desc(Q_RX1, i, RXB + (uint64_t)rx_size * i, rx_size, VIRTQ_DESC_F_WRITE, 0);
    const char *two[] = { p1, p2 };
    CHECK(agent_send_paths(two, 2, err, sizeof err) == 2, "two queued");
    pump(2);
    ctl_send(1, 6, 0, 8);              /* the guest closes the port during d1.bin */
    rx_size = 4096;
    for (uint16_t i = 0; i < 128; i++) desc(Q_RX1, i, RXB + (uint64_t)rx_size * i, rx_size, VIRTQ_DESC_F_WRITE, 0);
    ctl_send(1, 6, 1, 8);
    agp_dec_init(&gdec, gbody);
    gm_clear(); gfile_start = gfile_end = gfile_answered = 0;
    hello_v(3, AGP_CAP_ALL | AGP_CAP_DROP);
    guest_take(AGP_E_OK, 10);
    b = gm_find(AGP_DROP_BEGIN); e = gm_find(AGP_DROP_END);
    CHECK(b && e && agp_g32(b->b) == batch + 5 && agp_g32(e->b + 4) == 1 && gfile_end == 1, "after the reconnect: announced again, d2 received, 1 well");
    CHECK(!agent_drop_state(&ds) && ds.failed == 1, "d1.bin counted as failed");

    /* a protocol 2 guest: no DROP messages, the files still go */
    hello_v(2, AGP_CAP_ALL | AGP_CAP_V2);
    gm_clear(); gfile_start = gfile_end = gfile_answered = 0;
    CHECK(agent_send_paths(three, 3, err, sizeof err) == 3, "three to an old guest");
    guest_take(AGP_E_OK, 30);
    CHECK(gfile_end == 3 && !gm_find(AGP_DROP_BEGIN) && !gm_find(AGP_DROP_END), "an old guest gets the files and no DROP_* (%d)", gfile_end);

    /* the guest sending the host's messages: ignored, the session goes on */
    uint8_t m[8];
    agp_p32(m, 1); agp_p32(m + 4, 1);
    msg_write(AGP_DROP_BEGIN, m, 8); msg_write(AGP_DROP_END, m, 8); msg_write(AGP_DROP_END, m, 3);
    pump(2);
    CHECK(agent_connected(), "DROP_* from the guest ignored");

    /* names Explorer would parse land harmless */
    hello_v(3, AGP_CAP_ALL | AGP_CAP_DROP);
    static const uint8_t data[16] = "0123456789abcdef";
    gm_clear();
    send_file(300, "evil.url", data, 16, 16, 1);
    send_file(301, "desktop.ini", data, 16, 16, 1);
    send_file(302, "x.LNK.", data, 16, 16, 1);
    send_file(303, "evil.url", data, 16, 16, 1);
    CHECK(done_status(300) == AGP_E_OK && file_is("evil.url_", data, 16), "evil.url -> evil.url_");
    CHECK(done_status(301) == AGP_E_OK && file_is("desktop.ini_", data, 16), "desktop.ini -> desktop.ini_");
    CHECK(done_status(302) == AGP_E_OK && file_is("x.LNK_", data, 16), "x.LNK. -> x.LNK_");
    CHECK(done_status(303) == AGP_E_OK && file_is("evil (1).url_", data, 16), "a second evil.url -> evil (1).url_");
    struct stat st;
    char q[512];
    snprintf(q, sizeof q, "%s/evil.url", DIRP);
    CHECK(stat(q, &st) != 0, "no evil.url on the host");

    /* the cap on files from the guest per run: the next ones refused */
    int refused_at = -1;
    for (int i = 0; i < (int)AGENT_RUN_FILES + 2 && refused_at < 0; i++) {
        char nm[32];
        snprintf(nm, sizeof nm, "n%d", i);
        uint8_t h[48];
        size_t nl = strlen(nm);
        agp_p32(h, 1000 + (uint32_t)i); agp_p32(h + 4, 0); agp_p64(h + 8, 0); memcpy(h + 16, nm, nl);
        msg_write(AGP_FILE_START, h, (uint32_t)(16 + nl));
        agp_p32(h, 1000 + (uint32_t)i);
        msg_write(AGP_FILE_END, h, 4);
        if (i % 64 == 0 || i > (int)AGENT_RUN_FILES - 40) {
            gm_clear();
            pump(1);
            for (int k = 0; k < ngm; k++)
                if (gm[k].type == AGP_FILE_DONE && agp_g32(gm[k].b + 4) == AGP_E_LIMIT) { refused_at = (int)agp_g32(gm[k].b) - 1000; break; }
        }
    }
    CHECK(refused_at > 0 && refused_at < (int)AGENT_RUN_FILES, "files past AGENT_RUN_FILES refused with AGP_E_LIMIT (at %d)", refused_at);
    snprintf(q, sizeof q, "%s/n%d", DIRP, refused_at);
    CHECK(stat(q, &st) != 0, "the refused file is not on the host");
    CHECK(agent_connected(), "the session goes on after the limit");
    (void)gm_nth;
    mw(0x14, 1, 0);
}

/* clip_x11.h against a server that says anything: the setup answer, then
 * messages of every type with fields that are right, near a limit or
 * random. Under ASan; the text handed over must be valid and bounded. */
static unsigned xct_texts;
static void xct_got(char *t, size_t n)
{
    CHECK(n && n <= XC_TEXT_MAX && agp_utf8_ok((const uint8_t *)t, n), "clip_x11: a bad text handed over (%zu)", n);
    t[0] = t[n - 1] = 'x';
    xct_texts++;
}
static uint32_t xct_seed = 1;
static uint32_t xct_rnd(void) { xct_seed ^= xct_seed << 13; xct_seed ^= xct_seed >> 17; xct_seed ^= xct_seed << 5; return xct_seed; }
static size_t xct_setup(uint8_t *b, unsigned vendor, unsigned formats)
{
    size_t scr = 40 + ((vendor + 3) & ~3u) + 8 * formats, n = scr + 40;
    memset(b, 0, n);
    b[0] = 1; b[28] = 1; b[29] = (uint8_t)formats;
    xc_p16(b + 6, (uint16_t)((n - 8) / 4));
    xc_p32(b + 12, 0x400000); xc_p32(b + 16, 0x1FFFFF);
    xc_p16(b + 24, (uint16_t)vendor);
    xc_p32(b + scr, 0x111);
    return n;
}
static int xct_start(XClip *c, int *sv)    /* as after xc_open(), with the other end of a socket pair */
{
    memset(c, 0, sizeof *c);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return 0;
    c->fd = sv[0];
    c->got = xct_got;
    c->in = malloc(XC_BUF);
    c->t = malloc(XC_TEXT_MAX);
    return c->in && c->t;
}
static void xct_drain(int fd) { static uint8_t b[65536]; while (recv(fd, b, sizeof b, MSG_DONTWAIT) > 0) {} }
static void clip_x11_test(void)
{
    static uint8_t b[XC_BUF + 64];
    XClip c;
    int sv[2];
    /* the setup answer: refused, cut short, lengths past its end */
    for (int i = 0; i < 6; i++) {
        size_t n = xct_setup(b, 5, 2);
        if (i == 0) b[0] = 0;
        if (i == 1) xc_p16(b + 24, 65535);
        if (i == 2) b[29] = 255;
        if (i == 3) b[28] = 0;
        if (i == 4) { xc_p16(b + 6, 2); n = 16; }
        if (i == 5) xc_p32(b + 16, 0);
        CHECK(xct_start(&c, sv), "clip_x11: start");
        xc_feed(&c, b, n);
        CHECK(c.dead, "clip_x11: setup answer %d taken", i);
        xc_close(&c);
        close(sv[1]);
    }
    static const uint8_t auth[] = { 1, 0, 0, 1, 'h', 0, 1, '7', 0, 18, 'M', 'I', 'T', '-', 'M', 'A', 'G', 'I', 'C', '-', 'C', 'O', 'O', 'K', 'I', 'E', '-', '1', 0, 3, 1, 2, 3 };
    uint8_t ck[8];
    CHECK(xc_cookie(auth, sizeof auth, "7", ck, sizeof ck) == 3 && ck[2] == 3, "clip_x11: cookie");
    CHECK(!xc_cookie(auth, sizeof auth, "8", ck, sizeof ck) && !xc_cookie(auth, sizeof auth, "7", ck, 2), "clip_x11: another display's, or too long a cookie");
    for (size_t n = 0; n < sizeof auth; n++) {
        uint8_t *cut = malloc(n ? n : 1);
        memcpy(cut, auth, n);
        CHECK(!xc_cookie(cut, n, "7", ck, sizeof ck), "clip_x11: cut cookie file (%zu)", n);
        free(cut);
    }
    unsigned died = 0;
    for (int run = 0; run < 400; run++) {
        CHECK(xct_start(&c, sv), "clip_x11: start");
        uint64_t now = 1000;
        size_t n = xct_setup(b, xct_rnd() % 40, xct_rnd() % 9);
        CHECK(xc_feed(&c, b, n) == n && !c.dead && c.root == 0x111, "clip_x11: setup");
        for (unsigned i = 0; i <= XC_ATOMS; i++) {
            memset(b, 0, 32);
            b[0] = 1;
            xc_p32(b + 8, 100 + i);
            if (!i) { b[8] = 1; b[9] = 140; b[10] = 87; }
            xc_feed(&c, b, 32);
        }
        CHECK(c.phase == XC_READY && c.changed, "clip_x11: ready");
        for (int k = 0; k < 400 && !c.dead; k++) {
            static const uint8_t types[] = { 0, 1, 1, 1, 1, 87, 28, 28, 29, 30, 31, 31, 31, 35, 12 };
            size_t len = 32;
            for (int i = 0; i < 32; i += 4) xc_p32(b + i, xct_rnd() % 3 ? xct_rnd() % 128 : xct_rnd());
            b[0] = types[xct_rnd() % sizeof types];
            xc_p16(b + 2, xct_rnd() % 8 ? c.get_seq : (uint16_t)xct_rnd());
            uint32_t win = c.win, prop = xc_prop(&c);
            if (b[0] == 1 || b[0] == 35) {
                uint32_t words = xct_rnd() % 4 ? xct_rnd() % 64 : xct_rnd() % ((XC_BUF - 32) / 4 + 1);
                if (xct_rnd() % 500 == 0) words = XC_BUF;      /* too long: the end */
                xc_p32(b + 4, words);
                if (words <= (XC_BUF - 32) / 4) { len += 4 * words; memset(b + 32, 'a', len - 32); }
                b[1] = xct_rnd() % 8 ? 8 : 32;
                if (xct_rnd() % 4 == 0) xc_p32(b + 8, c.atom[XC_INCR]);
                xc_p32(b + 12, xct_rnd() % 3 ? 0 : xct_rnd());
                xc_p32(b + 16, xct_rnd() % 8 ? 4 * words : xct_rnd() % 3 ? 0 : xct_rnd());
            } else if (b[0] == 87) xc_p32(b + 12, c.atom[XC_CLIPBOARD]);
            else if (b[0] == 28) { xc_p32(b + 4, win); xc_p32(b + 8, prop); b[16] = 0; }
            else if (b[0] == 29) { xc_p32(b + 8, win); xc_p32(b + 12, c.atom[XC_CLIPBOARD]); }
            else if (b[0] == 30) { xc_p32(b + 16, c.atom[XC_CLIPBOARD]); xc_p32(b + 20, 100 + xct_rnd() % 12); }
            else if (b[0] == 31) { xc_p32(b + 8, win); xc_p32(b + 16, c.atom[c.mime ? XC_MIME : XC_UTF8]); xc_p32(b + 20, xct_rnd() % 4 ? prop : 0); }
            uint8_t *m = malloc(len);                          /* exactly as long as it is, for ASan */
            memcpy(m, b, len);
            size_t used = xc_feed(&c, m, len);
            CHECK(c.dead || used == len, "clip_x11: message not used up");
            CHECK(c.tn <= XC_TEXT_MAX, "clip_x11: text too long");
            free(m);
            now += xct_rnd() % 10 ? xct_rnd() % 150 : 4000;
            if (xct_rnd() % 40 == 0) xc_set(&c, "served", 6);
            xc_tick(&c, now, 1);
            xct_drain(sv[1]);
        }
        died += (unsigned)c.dead;
        xc_close(&c);
        close(sv[1]);
    }
    CHECK(xct_texts > 100 && died > 20, "clip_x11: the hostile run reached texts (%u) and ends (%u)", xct_texts, died);
}

/* ------------------------------------------------------------ seamless */
static uint32_t wl_body(uint8_t *b, uint32_t seq, uint16_t sw, uint16_t sh, uint16_t cnt, const int32_t (*r)[4])
{
    agp_p32(b, seq); agp_p16(b + 4, sw); agp_p16(b + 6, sh); agp_p16(b + 8, cnt); agp_p16(b + 10, 0);
    for (uint32_t i = 0; i < cnt; i++)
        for (int k = 0; k < 4; k++) agp_p32(b + 12 + 16 * i + 4 * (uint32_t)k, (uint32_t)r[i][k]);
    return 12 + 16u * cnt;
}
/* where the picture lies (ui_seam_place(), ui_seam_keep()) */
static int sp_at(int x, int y, int w, int h, int ex, int ey)
{
    static const UiSeamRect mon = { 1920, 0, 1920, 1080 }, work = { 1920, 0, 1920, 1040 };   /* the right one of two, a taskbar below */
    ui_seam_place(&x, &y, w, h, &mon, &work);
    if (x != ex || y != ey) fprintf(stderr, "placed at %d,%d\n", x, y);
    return x == ex && y == ey;
}
static void test_seam_place(void)
{
    CHECK(sp_at(2100, 130, 1280, 800, 2100, 130), "it fits where it is: not moved");
    CHECK(sp_at(2100, 400, 1280, 800, 2100, 240), "its bottom below the work area: up, no further than needed");
    CHECK(sp_at(3000, -20, 1280, 800, 2560, 0), "past the right edge and the top: back on the monitor");
    CHECK(sp_at(1800, 100, 1280, 800, 1920, 100), "its left edge on the next monitor: onto its own");
    CHECK(sp_at(2000, 31, 1280, 1080, 2000, 0), "as high as the monitor: under the host's taskbar, x kept");
    CHECK(sp_at(2000, 50, 2560, 1440, 1920, 0), "larger than the monitor: from its corner");
    CHECK(sp_at(1700, -100, 2560, 1440, 1700, -100), "larger, already covering the monitor: not moved");
}
static void test_seam_keep(void)
{
    static UiSeam s;
    static const UiSeamRect scr[2] = { { 0, 0, 1920, 1080 }, { 1920, 200, 1280, 1024 } };
    int x = 300, y = 200;
    memset(&s, 0, sizeof s);
    s.n = -1;
    CHECK(!ui_seam_keep(&s, 800, 600, scr, 2, &x, &y) && x == 300 && y == 200, "on a screen: left alone");
    x = -5000; y = 100;
    CHECK(ui_seam_keep(&s, 800, 600, scr, 2, &x, &y) && x == UI_SEAM_GRIP - 800 && y == 100, "off the left: a grip stays (%d,%d)", x, y);
    x = 9000; y = 9000;
    CHECK(ui_seam_keep(&s, 800, 600, scr, 2, &x, &y) && x == 3200 - UI_SEAM_GRIP && y == 1224 - UI_SEAM_GRIP, "off the far corner: the nearer screen (%d,%d)", x, y);
    /* only the guest's windows count, not the empty guest screen around them */
    s.n = 2;
    s.r[0] = (UiSeamRect){ 600, 400, 200, 100 }; s.r[1] = (UiSeamRect){ 0, 580, 800, 20 };
    x = 1500; y = 1060;
    CHECK(ui_seam_keep(&s, 800, 600, scr, 2, &x, &y) && x == 1500 && y == 1224 - UI_SEAM_GRIP - 400, "the window up onto the second screen (%d,%d)", x, y);
    x = 1500; y = 700;
    CHECK(!ui_seam_keep(&s, 800, 600, scr, 2, &x, &y), "one window on a screen is enough");
    s.n = 1; s.r[0] = (UiSeamRect){ 10, 10, 20, 5 };
    x = -500; y = -500;
    CHECK(ui_seam_keep(&s, 800, 600, scr, 2, &x, &y) && x == -10 && y == -10, "a window smaller than the grip: all of it (%d,%d)", x, y);
    s.n = 0; x = -5000;
    CHECK(!ui_seam_keep(&s, 800, 600, scr, 2, &x, &y) && x == -5000, "no guest windows: nothing to keep");
    s.n = -1;
    CHECK(!ui_seam_keep(&s, 800, 600, scr, 0, &x, &y) && x == -5000, "no screens: left alone");
}
static void test_seam_drag(void)
{
    UiSeamDrag d;
    memset(&d, 0, sizeof d);
#define SD(ev, host, held, px, py) ui_seam_drag(&d, ev, host, held, px, py, 100, 50)
    CHECK(SD(UI_SD_DOWN, 0, 1, 500, 500) == UI_SD_PASS && SD(UI_SD_MOVE, 0, 1, 510, 500) == UI_SD_PASS && SD(UI_SD_UP, 0, 0, 510, 500) == UI_SD_PASS &&
          SD(UI_SD_OTHER, 0, 0, 0, 0) == UI_SD_PASS && SD(UI_SD_ESC, 0, 0, 0, 0) == UI_SD_PASS, "no host key: the guest's click and drag");
    CHECK(SD(UI_SD_DOWN, 1, 1, 500, 500) == UI_SD_EAT && SD(UI_SD_MOVE, 0, 1, 530, 480) == UI_SD_TO && d.x == 130 && d.y == 30, "dragged by 30,-20");
    CHECK(SD(UI_SD_OTHER, 0, 1, 0, 0) == UI_SD_EAT && d.state == UI_SEAM_DRAG, "another button or the wheel meanwhile: eaten");
    CHECK(SD(UI_SD_UP, 0, 0, 540, 500) == UI_SD_TO && d.x == 140 && d.y == 50 && !d.state, "the button-up: the last step");
    CHECK(SD(UI_SD_UP, 0, 0, 0, 0) == UI_SD_PASS, "over: the guest's again");
    SD(UI_SD_DOWN, 1, 1, 500, 500); SD(UI_SD_MOVE, 0, 1, 900, 900);
    CHECK(SD(UI_SD_ESC, 0, 1, 0, 0) == UI_SD_TO && d.x == 100 && d.y == 50, "Esc: back where it began");
    CHECK(SD(UI_SD_ESC, 0, 1, 0, 0) == UI_SD_PASS && SD(UI_SD_MOVE, 0, 1, 1, 1) == UI_SD_EAT && SD(UI_SD_UP, 0, 0, 1, 1) == UI_SD_EAT && !d.state,
          "then the rest up to the button-up eaten, the picture still");
    SD(UI_SD_DOWN, 1, 1, 500, 500);
    CHECK(SD(UI_SD_LOST, 0, 0, 0, 0) == UI_SD_PASS && d.state == UI_SEAM_WAIT && SD(UI_SD_MOVE, 0, 0, 1, 1) == UI_SD_PASS && !d.state,
          "capture lost, the button let go elsewhere: over at the next move");
    SD(UI_SD_DOWN, 1, 1, 500, 500); SD(UI_SD_LOST, 0, 0, 0, 0);
    CHECK(SD(UI_SD_DOWN, 0, 1, 5, 5) == UI_SD_PASS && !d.state, "... or at the next press, which is the guest's");
    SD(UI_SD_DOWN, 1, 1, 500, 500);
    CHECK(SD(UI_SD_MOVE, 0, 0, 900, 900) == UI_SD_PASS && !d.state, "a move without the button: the button-up was missed, no jump");
#undef SD
}
static void test_seamless(void)
{
    static uint8_t b[AGP_WINLIST_MAX + 64];
    static AgpWinList l;
    static const int32_t r3[3][4] = { { 10, 20, 300, 200 }, { -50, -50, 100, 100 }, { 1000, 700, 500, 500 } };
    uint32_t n = wl_body(b, 7, 1280, 800, 3, r3);
    CHECK(agp_parse_winlist(b, n, &l) && l.seq == 7 && l.sw == 1280 && l.sh == 800 && l.n == 3, "three windows");
    CHECK(l.r[0].x == 10 && l.r[0].y == 20 && l.r[0].w == 300 && l.r[0].h == 200, "the first as sent");
    CHECK(l.r[1].x == 0 && l.r[1].y == 0 && l.r[1].w == 50 && l.r[1].h == 50, "one partly off the top left: clipped");
    CHECK(l.r[2].x == 1000 && l.r[2].y == 700 && l.r[2].w == 280 && l.r[2].h == 100, "one past the bottom right: clipped");
    CHECK(!agp_parse_winlist(b, n - 1, &l) && !agp_parse_winlist(b, n + 1, &l), "a length that does not match the count refused");
    b[10] = 1;
    CHECK(!agp_parse_winlist(b, n, &l), "the reserved field not 0 refused");
    b[10] = 0;
    static const int32_t off[4][4] = { { 5000, 5000, 10, 10 }, { 0, 0, 0, 10 }, { -100, 5, 50, 5 },
                                       { 0x7FFFFFFF, 0x7FFFFFFF, (int32_t)0xFFFFFFFFu, (int32_t)0xFFFFFFFFu } };
    n = wl_body(b, 1, 1280, 800, 4, off);
    CHECK(agp_parse_winlist(b, n, &l) && l.n == 0, "off the screen, no area, left of it, overflowing sums: all dropped (%u)", l.n);
    static const int32_t big[1][4] = { { (int32_t)0x80000000u, (int32_t)0x80000000u, 0xFFFFFFFF, 0xFFFFFFFF } };
    n = wl_body(b, 1, 1280, 800, 1, big);
    CHECK(agp_parse_winlist(b, n, &l) && l.n == 1 && l.r[0].x == 0 && l.r[0].y == 0 && l.r[0].w == 1280 && l.r[0].h == 800,
          "from INT32_MIN, 4 GB wide and high: no wrap, clipped to the whole screen");
    n = wl_body(b, 1, 0, 800, 0, NULL);
    CHECK(!agp_parse_winlist(b, n, &l), "screen width 0 refused");
    n = wl_body(b, 1, 16385, 800, 0, NULL);
    CHECK(!agp_parse_winlist(b, n, &l), "screen wider than 16384 refused");
    n = wl_body(b, 1, 640, 480, 0, NULL);
    CHECK(agp_parse_winlist(b, n, &l) && l.n == 0, "no windows is a list");
    agp_p16(b + 8, AGP_WIN_MAX + 1);
    CHECK(!agp_parse_winlist(b, 12 + 16 * (AGP_WIN_MAX + 1), &l), "65 windows refused");
    CHECK(!agp_parse_winlist(b, 11, &l), "short body refused");
    {   /* put and parse back, 64 windows */
        static AgpWinList w, back;
        memset(&w, 0, sizeof w);
        w.seq = 9; w.sw = 1920; w.sh = 1080; w.n = AGP_WIN_MAX;
        for (uint32_t i = 0; i < w.n; i++) { w.r[i].x = (int32_t)i * 10; w.r[i].y = (int32_t)i; w.r[i].w = 100; w.r[i].h = 50; }
        uint32_t k = agp_put_winlist(b, sizeof b, &w);
        CHECK(k == AGP_WINLIST_MAX && agp_parse_winlist(b, k, &back) && back.n == AGP_WIN_MAX && back.r[63].x == 630, "64 windows round trip");
        CHECK(!agp_put_winlist(b, k - 1, &w), "put: too small a buffer");
    }

    clip_x11_test();

    /* the Linux agent's parsers (winlist_x11.h), with hostile text */
    {
        static AgpWinList w;
        int sw = 0, sh = 0;
        CHECK(wl_root_size("  Absolute upper-left X:  0\n  Width: 1920\n  Height: 1080\n", &sw, &sh) && sw == 1920 && sh == 1080, "xwininfo -root");
        CHECK(!wl_root_size("  Width: 0\n  Height: 1080\n", &sw, &sh) && !wl_root_size("  Width: 99999999999999999999\n  Height: 5\n", &sw, &sh) &&
              !wl_root_size("Height: 5", &sw, &sh) && !wl_root_size("  Width: 20000\n  Height: 10\n", &sw, &sh), "xwininfo: no, huge, missing sizes refused");
        CHECK(wl_cur_desktop("0  - DG: 1920x1080  VP: 0,0  WA: 0,0 1920x1056  Workspace 1\n1  * DG: 1920x1080  VP: 0,0  WA: 0,0 1920x1056  Workspace 2\n") == 1,
              "wmctrl -d: the current desktop");
        CHECK(wl_cur_desktop("garbage\n\n-1 * x\n") == -2 && wl_cur_desktop("") == -2, "wmctrl -d: none marked");
        const char *lg =
            "0x01e00003 -1 0    0    1920 1080 host Desktop\n"           /* the desktop window: out */
            "0x02200007 -1 0    1056 1920 24   host xfce4-panel\n"       /* a panel: in */
            "0x03a00003  1 100  50   800  600  host Terminal 0x0 1 2 3 4\n"
            "0x03a00004  0 10   10   300  300  host other workspace\n"   /* another desktop: out */
            "0x03a00005  1 -40  -40  100  100  host partly off\n"
            "0x03a00006  1 10 10 0 100 host no width\n"
            "0x03a00007  1 99999999999999999999 10 10 10 host overflow\n"
            "0x  1 1 1 1 1\n"
            "junk line\n"
            "0x03a00008  1 5 5 7 7";                                       /* no newline at the end */
        static WlWin v[AGP_WIN_MAX];
        static WlProp pr[AGP_WIN_MAX];
        uint32_t k = wl_parse_wmctrl(lg, 1, v);
        CHECK(k == 5 && v[0].sticky && v[0].id == 0x1e00003 && v[1].h == 24 && v[2].w == 800 && !v[2].sticky && v[4].w == 7,
              "wmctrl -lG: desktop, panel, window, partly off, last line (%u)", k);
        /* the same windows in the tree: placed where they are, not where wmctrl says */
        const char *tree =
            "\n  Root window id: 0x9b6 (the root window) (has no name)\n     5 children:\n"
            "     0x1e00003 \"Desktop\": (\"d\" \"D\")  1920x1080+0+0  +0+0\n"
            "     0x2200007 (has no name): ()  1920x24+0+1056  +0+1056\n"
            "     0x9 (has no name): ()  800x637+50+25  +50+25\n        1 child:\n"
            "        0x3a00003 \"T 9x9+9+9  +9+9\": (\"t\" \"T\")  800x600+0+37  +50+62\n"
            "     0x3a00003 \"again\": ()  1x1+0+0  +0+0\n"
            "     0x3a00005 \"x\": ()  100x100+-40+-40  +-40+-40\n"
            "     0x3a00008 \"bad\": ()  7x7+5+5  +5+99999999999999999999\n"
            "     0x3a00008\n     0x3a00008 \n     0x3a00008 \"bad\": ()  7x+5+5  +5+5\n     0x3a00008 +\n"
            "     0x3a00008 \"last\": ()  7x7+5+5  +5+5";
        wl_parse_tree(tree, v, k);
        CHECK(v[0].placed && v[1].y == 1056 && v[2].x == 50 && v[2].y == 62 && v[2].w == 800 && v[2].h == 600 && v[3].x == -40 &&
              v[4].placed && v[4].x == 5 && v[4].h == 7, "xwininfo -tree: the places (%ld,%ld)", v[2].x, v[2].y);
        for (uint32_t i = 0; i < k; i++) wl_parse_xprop(i == 2 ? "_NET_WM_STATE(ATOM) = \n_NET_FRAME_EXTENTS(CARDINAL) = 0, 0, 37, 0\n" : NULL, &pr[i]);
        CHECK(wl_list(v, pr, k, 1920, 1080, &w) == 4 && w.sw == 1920 && w.r[0].y == 1056 && w.r[1].x == 50 && w.r[1].y == 25 &&
              w.r[1].h == 637 && w.r[2].x == -40, "the list: the title bar is in, a whole-screen desktop out (%u)", w.n);
        {   /* the owner's desktop (2027-01-01): GNOME, two monitors, a maximized window */
            static AgpWinList g;
            WlWin gv[AGP_WIN_MAX];
            WlProp gp[4];
            uint32_t n = wl_parse_wmctrl("0x02000003 -1 0    0    1280 800  h D\n0x02000007 -1 2560 0    1280 800  h D\n"
                                         "0x0260000a  0 140  54   1210 773  h T\n0x0260000b  0 140  54   500 400  h M\n", 0, gv);
            wl_parse_tree("     0x2000003 \"D\": ()  1280x800+0+0  +0+0\n     0x2000007 \"D\": ()  1280x800+1280+0  +1280+0\n"
                          "     0x260000a \"T\": ()  1210x773+70+27  +70+27\n     0x260000b \"M\": ()  500x400+70+27  +70+27\n", gv, n);
            const char *desk = "_NET_WM_WINDOW_TYPE(ATOM) = _NET_WM_WINDOW_TYPE_DESKTOP\n_NET_FRAME_EXTENTS:  not found.\n";
            wl_parse_xprop(desk, &gp[0]); wl_parse_xprop(desk, &gp[1]);
            wl_parse_xprop("_NET_WM_WINDOW_TYPE(ATOM) = _NET_WM_WINDOW_TYPE_NORMAL\n_NET_WM_STATE(ATOM) = _NET_WM_STATE_FOCUSED\n"
                           "_GTK_FRAME_EXTENTS(CARDINAL) = 10, 10, 8, 12\n", &gp[2]);
            wl_parse_xprop("_NET_WM_STATE(ATOM) = _NET_WM_STATE_HIDDEN", &gp[3]);
            CHECK(n == 4 && wl_list(gv, gp, n, 2560, 800, &g) == 1 && g.r[0].x == 80 && g.r[0].y == 35 && g.r[0].w == 1190 && g.r[0].h == 753,
                  "GNOME, two monitors: one window in its place, its shadow cut, no desktops, none minimized (%u)", g.n);
        }
        {   /* every window closed or minimized: the whole screen, never an empty list */
            static AgpWinList g;
            WlWin gv = { .id = 1, .placed = 1, .x = 5, .y = 5, .w = 50, .h = 50 };
            WlProp gp = { .id = 1, .hidden = 1 };
            CHECK(wl_list(&gv, &gp, 1, 1280, 800, &g) == 1 && g.r[0].w == 1280 && g.r[0].h == 800 && !g.r[0].x &&
                  wl_list(&gv, &gp, 0, 1280, 800, &g) == 1 && g.r[0].h == 800, "no window to show: the whole screen");
        }
        {   /* hostile xprop text */
            WlProp q;
            wl_parse_xprop("_NET_FRAME_EXTENTS(CARDINAL) = 1, 2, 3\n_GTK_FRAME_EXTENTS(CARDINAL) = -1, 0, 0, 999999999999999999999\n"
                           "_NET_WM_STATE(STRING) = \"_NET_WM_STATE_HIDDEN\"\n_NET_WM_WINDOW_TYPE(ATOM)\n = _NET_WM_WINDOW_TYPE_DESKTOP\n", &q);
            CHECK(!q.ext[0] && !q.shadow[3] && !q.hidden && !q.desktop, "xprop: short, negative, huge, wrong types: nothing");
        }
        static char many[64 * 80 + 1];
        size_t at = 0;
        for (int i = 0; i < 70 && at + 80 < sizeof many; i++)
            at += (size_t)snprintf(many + at, sizeof many - at, "0x%08x 0 %d 0 10 10 h t\n", i, i);
        CHECK(wl_parse_wmctrl(many, 0, v) <= AGP_WIN_MAX, "wmctrl -lG: at most 64 windows");
        CHECK(wl_parse_wmctrl("", 0, v) == 0 && wl_parse_wmctrl(NULL, 0, v) == 0, "wmctrl -lG: nothing");
        wl_parse_tree(NULL, v, 0); wl_parse_tree("0x", v, 0);
        uint8_t out[AGP_WINLIST_MAX];
        uint32_t len = agp_put_winlist(out, sizeof out, &w);
        CHECK(len && agp_parse_winlist(out, len, &l) && l.n == 4 && l.r[2].x == 0 && l.r[2].w == 60, "agent's list through the host's parser: clipped");
    }

    /* ui_seamless.h */
    CHECK(ui_seam_refuse(0, 0, 0, 0, 0, 0) && ui_seam_refuse(1, 0, 1, 1, 800, 600) && ui_seam_refuse(1, 1, 0, 1, 800, 600) &&
          ui_seam_refuse(1, 1, 1, 0, 800, 600) && ui_seam_refuse(1, 1, 1, 1, 0, 0) && !ui_seam_refuse(1, 1, 1, 1, 800, 600),
          "seamless refused without the agent, a connected one, one that can, a tablet or a picture");
    {
        static AgpWinList w;
        static UiSeam a, c;
        memset(&w, 0, sizeof w);
        w.n = 2; w.sw = 2560; w.sh = 1440;
        w.r[0] = (AgpRect){ 100, 100, 400, 300 }; w.r[1] = (AgpRect){ 1800, 1000, 700, 400 };
        ui_seam_fit(&w, 1920, 1080, &a);
        CHECK(a.n == 2 && a.r[1].x == 1800 && a.r[1].w == 120 && a.r[1].h == 80, "clipped to the monitor (%d %d %d)", a.n, a.r[1].w, a.r[1].h);
        ui_seam_fit(&w, 1920, 1080, &c);
        CHECK(a.hash == c.hash, "the same list: the same hash");
        w.r[0].x = 101;
        ui_seam_fit(&w, 1920, 1080, &c);
        CHECK(a.hash != c.hash, "a window moved: another hash");
        w.r[1].x = 1920;
        ui_seam_fit(&w, 1920, 1080, &c);
        CHECK(c.n == 1, "a window wholly past the monitor: left out");
        ui_seam_fit(NULL, 1920, 1080, &c);
        CHECK(c.n == 0, "no list: no rectangles");
    }
    test_seam_place();
    test_seam_keep();
    test_seam_drag();

    /* the host agent: lists only while watching */
    BAR = (uint64_t)(cfg_rd(0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(0x14, 4) << 32;
    handshake();
    hello_v(3, AGP_CAP_ALL | AGP_CAP_DROP);
    uint32_t gen = 0;
    CHECK(!agent_win_able() && agent_win_watch(1) == AGENT_R_OLD, "an agent without caps 256: too old");
    hello_v(3, AGP_CAP_ALL | AGP_CAP_DROP | AGP_CAP_WINDOWS);
    CHECK(agent_win_able(), "caps 256: able");
    n = wl_body(b, 1, 800, 600, 1, r3);
    msg_write(AGP_WIN_LIST, b, n);
    pump(1);
    CHECK(agent_win_list(&l, &gen) == 0 && agent_connected(), "a list before watching: dropped, the session goes on");
    gm_clear();
    CHECK(agent_win_watch(1) == AGENT_R_OK, "watch");
    pump(1);
    GMsg *m = gm_find(AGP_WIN_WATCH);
    CHECK(m && m->len == 4 && agp_g32(m->b) == 1, "WIN_WATCH 1 to the guest");
    msg_write(AGP_WIN_LIST, b, n);
    pump(1);
    CHECK(agent_win_list(&l, &gen) == 1 && l.n == 1 && l.r[0].w == 300, "the list taken");
    CHECK(agent_win_list(&l, &gen) == 0, "nothing new after that");
    for (int i = 0; i < 200; i++) { agp_p32(b, (uint32_t)i); msg_write(AGP_WIN_LIST, b, n); }
    pump(2);
    CHECK(agent_win_list(&l, &gen) == 1 && l.seq == 199, "a flood: only the latest kept");
    /* reconnect: watched again */
    ctl_send(1, 6, 0, 8);
    CHECK(agent_win_list(&l, &gen) == -1, "the agent went away: the list is gone");
    ctl_send(1, 6, 1, 8);
    agp_dec_init(&gdec, gbody);
    gm_clear();
    hello_v(3, AGP_CAP_ALL | AGP_CAP_WINDOWS);
    m = gm_find(AGP_WIN_WATCH);
    CHECK(m && agp_g32(m->b) == 1, "a new session is asked again while watching");
    /* a malformed list breaks the session */
    msg_write(AGP_WIN_LIST, b, n - 3);
    pump(1);
    CHECK(!agent_connected(), "a malformed WIN_LIST ends the session");
    ctl_send(1, 6, 0, 8); ctl_send(1, 6, 1, 8);
    agp_dec_init(&gdec, gbody);
    hello_v(3, AGP_CAP_ALL | AGP_CAP_WINDOWS);
    gm_clear();
    CHECK(agent_win_watch(0) == AGENT_R_OK, "stop watching");
    pump(1);
    m = gm_find(AGP_WIN_WATCH);
    CHECK(m && agp_g32(m->b) == 0, "WIN_WATCH 0 to the guest");
    msg_write(AGP_WIN_LIST, b, n);
    pump(1);
    agent_win_list(&l, &gen);
    CHECK(agent_win_list(&l, &gen) == 0, "lists after stopping: dropped");
    msg_write(AGP_WIN_WATCH, "\1\0\0\0", 4);
    pump(1);
    CHECK(agent_connected(), "WIN_WATCH from the guest ignored");
    mw(0x14, 1, 0);
}

int main(void)
{
    ram_size = 64u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    snprintf(DIRP, sizeof DIRP, "build/agent-test/xfer");
    mkdir("build/agent-test", 0755);
    mkdir(DIRP, 0755);
    g_ahci = 0;
    g_vser = 1;
    AgentCfg cfg = { DIRP, AGENT_BOTH, AGENT_BOTH };
    agent_init(&cfg);
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    fprintf(stderr, "-- proto\n");  test_proto();
    fprintf(stderr, "-- device\n"); test_device();
    fprintf(stderr, "-- agent\n");  test_agent();
    fprintf(stderr, "-- proto 2\n"); test_proto2();
    fprintf(stderr, "-- requests\n"); test_requests();
    fprintf(stderr, "-- proto 3\n"); test_proto3();
    fprintf(stderr, "-- drop\n"); test_drop();
    fprintf(stderr, "-- seamless\n"); test_seamless();
    gm_clear();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
