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
 *    snapshot section and the busy check.
 * tests/test_agent.sh runs it under ASan and UBSan.
 */
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include "control_stub.h"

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
    CHECK(h && h->len >= 8 && agp_g16(h->b) == 1 && agp_g32(h->b + 4) == AGP_CAP_ALL, "host hello with all caps");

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
    ctl_send(1, 6, 0, 8);
    CHECK(dir_count() == files, "partial file deleted when the guest closes the port");
    CHECK(!agent_busy(&why), "not busy after");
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
    gm_clear();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
