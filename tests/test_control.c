// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_control.c - the control port's protocol (src/ctl/control.c) and COM1 over
 * TCP (src/ctl/serial_tcp.c), driven without a hypervisor or sockets: a stub
 * client feeds command lines to a session on the real machine model
 * (tests/control_stub.h) and checks every reply and its effect - on the
 * keyboard queue, the USB tablet, guest RAM, the debug flags, pause state.
 * Also: option parsing, authentication, malformed and oversized input, and
 * the UART's back-pressure with a slow TCP client.
 *
 *   test_control PNGFILE    writes the "screen" reply's PNG there for
 *                           tests/test_control.sh to check
 */
#define STUB_OWN_FILES   /* real files: the cdrom tests' discs */
#define STUB_OWN_SAVE    /* vm.cfg is really written, any other file is not */
#include "control_stub.h"
#include "version.h"   /* VSLOP_VERSION_NUM: the version command */
#include <fcntl.h>
#include <sys/stat.h>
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
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { (void)f; (void)off; (void)buf; (void)n; return 0; }
void host_close(HostFile f) { close(f); }
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    (void)cb; (void)ctx;
    if (!cfg_file || strcmp(path, cfg_file)) return 1;
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = 1;
    for (int i = 0; i < nv; i++) ok &= fwrite(v[i].p, 1, v[i].n, f) == v[i].n;
    return !fclose(f) && ok;
}
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx) { (void)dir; (void)fn; (void)ctx; return 0; }

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static CtlConn conn;
static int conn_open;

static void out_reset(void) { stub_out_n = 0; if (stub_out) stub_out[0] = 0; }
/* Feed raw bytes; returns the reply text (as a C string, binary may cut it). */
static const char *feed(const void *p, size_t n)
{
    out_reset();
    conn_open = ctl_feed(&conn, (const uint8_t *)p, n);
    return stub_out ? (const char *)stub_out : "";
}
static const char *cmd(const char *line)
{
    char b[CTL_LINE_MAX + 8];
    snprintf(b, sizeof b, "%s\n", line);
    return feed(b, strlen(b));
}
static int starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }
static void login(void)
{
    ctl_conn_init(&conn, stub_send, 0);
    const char *r = cmd(ctl_cfg.token);
    CHECK(starts(r, "OK vslop control 1 ("), "login: %s", r);
}
/* A DATA reply: its length matches the bytes that came; returns the body. */
static const char *data_body(const char *r, size_t *n)
{
    unsigned long long len = 0;
    const char *nl = strchr(r, '\n');
    if (!starts(r, "DATA ") || !nl || sscanf(r + 5, "%llu", &len) != 1) return NULL;
    size_t at = (size_t)(nl + 1 - r);
    if (at + len != stub_out_n) return NULL;
    if (n) *n = (size_t)len;
    return nl + 1;
}

static void test_options(void)
{
    char err[200];
    CHECK(ctl_parse_opt("5555", err, sizeof err) && ctl_cfg.ip == 0x7F000001u && ctl_cfg.port == 5555 && !ctl_cfg.token[0], "port only");
    CHECK(ctl_parse_opt(":6000", err, sizeof err) && ctl_cfg.ip == 0x7F000001u && ctl_cfg.port == 6000, ":port");
    CHECK(ctl_parse_opt("0.0.0.0:80,token=abcdefgh", err, sizeof err) && ctl_cfg.ip == 0 && ctl_cfg.port == 80 &&
          !strcmp(ctl_cfg.token, "abcdefgh"), "addr:port,token");
    CHECK(ctl_parse_opt("10.0.2.15:65535", err, sizeof err) && ctl_cfg.ip == 0x0A00020Fu && ctl_cfg.port == 65535, "addr");
    static const char *const bad[] = {
        "", ":", "0", "65536", "70000", "123456", "-1", "55x", "1.2.3:5", "1.2.3.4.5:5", "256.1.1.1:5", "1.2.3.:5",
        ".1.2.3:5", "1..2.3:5", "a.b.c.d:5", "1.2.3.4:", "5555,", "5555,token=", "5555,token=short", "5555,tok=abcdefgh",
        "5555,token=has space1", "5555,token=semi;colon", "1.2.3.4:5:6",
        "5555,token=0123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!ctl_parse_opt(bad[i], err, sizeof err) && err[0], "bad option accepted: \"%s\"", bad[i]);
    ctl_cfg.token[0] = 0;
    CHECK(ctl_make_token() && strlen(ctl_cfg.token) == 32 && !strcmp(ctl_cfg.token, "a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5a5"), "random token");
    CHECK(stcp_parse_opt("tcp:5556") && stcp.ip == 0x7F000001u && stcp.port == 5556, "serial tcp");
    CHECK(!stcp_parse_opt("tcp:0.0.0.0:7"), "serial tcp non-loopback without a token refused (AUD-09)");
    CHECK(stcp_parse_opt("tcp:0.0.0.0:7,token=abcdefgh") && stcp.ip == 0 && stcp.port == 7, "serial tcp addr with a token");
    CHECK(stcp_parse_opt("tcp:10.1.2.3:7") == 0, "serial tcp LAN address without a token refused (AUD-09)");
    CHECK(!stcp_parse_opt("udp:5556") && !stcp_parse_opt("tcp:") && !stcp_parse_opt("tcp:x") && !stcp_parse_opt("5556"), "serial bad");
    CHECK(stcp_parse_opt("tcp:5556,token=serial-tok") && !stcp.local && stcp.port == 5556 && !strcmp(stcp.token, "serial-tok"), "serial tcp token");
    CHECK(stcp_parse_opt("tcp:5557") && !stcp.token[0], "serial: a later option without a token has none");
    CHECK(stcp_parse_opt("pipe:com1") && stcp.local && !strcmp(stcp.name, "com1"), "serial pipe");
    CHECK(stcp_parse_opt("pipe:/run/x/com1.sock,token=abcdefgh") && stcp.local && !strcmp(stcp.name, "/run/x/com1.sock") &&
          !strcmp(stcp.token, "abcdefgh"), "serial pipe path, token");
    static const char *const sbad[] = { "tcp:5556,", "tcp:5556,token=short", "tcp:5556,tok=abcdefgh", "pipe:", "pipe:.x", "pipe:a b",
                                        "pipe:a,b", "pipe:a\\b", "pipe:x,token=", "tcp:5556,token=bad token1" };
    for (size_t i = 0; i < sizeof sbad / sizeof sbad[0]; i++) CHECK(!stcp_parse_opt(sbad[i]), "bad serial option accepted: \"%s\"", sbad[i]);
    stcp.on = 0;
    stcp.token[0] = 0;

    /* pipe:NAME: beside a TCP port; a token given is remembered as given */
    memset(&ctl_cfg, 0, sizeof ctl_cfg);
    CHECK(ctl_parse_opt("pipe:vm-1.a_b", err, sizeof err) && ctl_cfg.pipe && !ctl_cfg.tcp && ctl_cfg.on &&
          !strcmp(ctl_cfg.pipe_name, "vm-1.a_b") && !ctl_cfg.pipe_token[0], "pipe:NAME");
    CHECK(ctl_parse_opt("5555,token=abcdefgh", err, sizeof err) && ctl_cfg.tcp && ctl_cfg.pipe && ctl_cfg.token_given, "TCP beside the pipe");
    CHECK(ctl_parse_opt("pipe:/run/user/1000/v.sock,token=pipetoken1", err, sizeof err) && !strcmp(ctl_cfg.pipe_name, "/run/user/1000/v.sock") &&
          !strcmp(ctl_cfg.pipe_token, "pipetoken1") && !strcmp(ctl_cfg.token, "abcdefgh"), "pipe:PATH,token");
    CHECK(ctl_parse_opt("5556", err, sizeof err) && !ctl_cfg.token_given && !ctl_cfg.token[0], "TCP without a token: not given");
    static const char *const pbad[] = { "pipe:", "pipe:.hidden", "pipe:a b", "pipe:a\\b", "pipe:a,token=short", "pipe:a,x=1",
        "pipe:0123456789012345678901234567890123456789012345678901234567890123456789" };
    for (size_t i = 0; i < sizeof pbad / sizeof pbad[0]; i++)
        CHECK(!ctl_parse_opt(pbad[i], err, sizeof err) && err[0], "bad pipe option accepted: \"%s\"", pbad[i]);
    CHECK(ctl_pipe_name_ok("a") == 1 && ctl_pipe_name_ok("a/b") == 2 && !ctl_pipe_name_ok("") && !ctl_pipe_name_ok("a\x01"), "pipe names");
    memset(&ctl_cfg, 0, sizeof ctl_cfg);

    /* the constant-time comparison and the serial token line */
    CHECK(ctl_token_eq("abcdefgh", "abcdefgh", 8) && !ctl_token_eq("abcdefgh", "abcdefgX", 8) && !ctl_token_eq("abcdefgh", "abcdefg", 7) &&
          !ctl_token_eq("abcdefgh", "abcdefghi", 9) && !ctl_token_eq("", "", 0), "ctl_token_eq");
    {
        StcpAuth a;
        size_t used;
        memset(&a, 0, sizeof a);
        CHECK(stcp_auth_feed(&a, "abcdefgh", (const uint8_t *)"abc", 3, &used) == 0 && used == 3, "serial login: part");
        CHECK(stcp_auth_feed(&a, "abcdefgh", (const uint8_t *)"defgh\r\nls\r", 10, &used) == 1 && used == 7, "serial login: CRLF, rest kept");
        memset(&a, 0, sizeof a);
        CHECK(stcp_auth_feed(&a, "abcdefgh", (const uint8_t *)"abcdefgX\n", 9, &used) == -1, "serial login: wrong");
        memset(&a, 0, sizeof a);
        CHECK(stcp_auth_feed(&a, "abcdefgh", (const uint8_t *)"\n", 1, &used) == -1, "serial login: empty");
        memset(&a, 0, sizeof a);
        uint8_t big[300];
        memset(big, 'a', sizeof big);
        CHECK(stcp_auth_feed(&a, "abcdefgh", big, sizeof big, &used) == -1 && used <= CTL_TOKEN_MAX + 2, "serial login: too long");
    }
}

/* AUD-11: per-source rate limit on a non-loopback listener. The stub clock
 * advances through host_sleep_ms, so the windows can be stepped through. */
static void test_ratelimit(void)
{
    uint32_t a = 0x0A000001u, b = 0x0A000002u;   /* 10.0.0.1 and 10.0.0.2, host byte order */
    CHECK(!ctl_rl_blocked(a), "not blocked initially");
    for (int i = 0; i < 7; i++) ctl_rl_note_fail(a);
    CHECK(!ctl_rl_blocked(a), "7 wrong tokens in the window: not yet blocked");
    ctl_rl_note_fail(a);
    CHECK(ctl_rl_blocked(a), "8 wrong tokens in the window: source blocked (AUD-11)");
    CHECK(!ctl_rl_blocked(b), "another source is not blocked");
    CHECK(!ctl_rl_blocked(0), "an unknown peer is never blocked");
    host_sleep_ms(61000);   /* stub clock: past the block window */
    CHECK(!ctl_rl_blocked(a), "the block expires after the window");
    ctl_rl_note_fail(a);
    CHECK(!ctl_rl_blocked(a), "a new window restarts the count");
}

/* AUD-22: the port-0xE0 trap belongs to the built-in BIOS - only with no
 * -bios/-kernel firmware and only in real mode (CR0.PE = 0) */
static void test_bios_trap_gate(void)
{
    fw_size = 0; lx_kernel = NULL;
    CHECK(machine_bios_trap_ok(0, 0xF0000), "built-in BIOS, real mode, F000 base: trap accepted");
    CHECK(!machine_bios_trap_ok(1, 0xF0000), "protected mode (CR0.PE=1): no trap (AUD-22)");
    CHECK(!machine_bios_trap_ok(0, 0), "another CS base: no trap");
    fw_size = 4u << 20;
    CHECK(!machine_bios_trap_ok(0, 0xF0000), "-bios firmware loaded: no trap (AUD-22)");
    fw_size = 0; lx_kernel = (uint8_t *)"bzImage";
    CHECK(!machine_bios_trap_ok(0, 0xF0000), "-kernel: no trap (AUD-22)");
    lx_kernel = NULL;
}

static int test_refuse(CtlConn *c) { ctl_reply(c, "ERR busy: test"); return 0; }
static void test_auth(void)
{
    strcpy(ctl_cfg.token, "s3cret-token");
    ctl_conn_init(&conn, stub_send, 0);
    const char *r = cmd("wrong");
    CHECK(!conn_open && starts(r, "ERR auth"), "wrong token: %s", r);
    ctl_conn_init(&conn, stub_send, 0);
    r = cmd("help");
    CHECK(!conn_open && starts(r, "ERR auth"), "command before the token");
    ctl_conn_init(&conn, stub_send, 0);
    r = cmd("s3cret-token2");
    CHECK(!conn_open, "longer token");
    ctl_conn_init(&conn, stub_send, 0);
    r = cmd("s3cret-toke");
    CHECK(!conn_open, "prefix of the token");
    ctl_conn_init(&conn, stub_send, 0);
    r = feed("s3cret-token\0", 13);   /* NUL is not the end */
    CHECK(conn_open && !conn.authed, "token + NUL without newline: still waiting");
    r = feed("\n", 1);
    CHECK(!conn_open, "token with a NUL after it");
    ctl_conn_init(&conn, stub_send, 0);
    char big[400];
    memset(big, 'a', sizeof big);
    r = feed(big, sizeof big);
    CHECK(!conn_open && starts(r, "ERR auth"), "long line before the token closes");
    ctl_conn_init(&conn, stub_send, 0);
    r = feed("s3cret-token\r\n", 14);
    CHECK(conn_open && conn.authed && starts(r, "OK"), "token with CRLF");
    /* byte by byte */
    ctl_conn_init(&conn, stub_send, 0);
    const char *t = "s3cret-token\nhelp\n";
    for (const char *p = t; *p; p++) feed(p, 1);
    CHECK(conn_open && conn.authed && starts((const char *)stub_out, "DATA "), "one byte at a time");
    /* no token configured: nothing gets in */
    ctl_cfg.token[0] = 0;
    ctl_conn_init(&conn, stub_send, 0);
    r = cmd("");
    CHECK(!conn_open, "empty token must never match");
    strcpy(ctl_cfg.token, "s3cret-token");
    /* a listener's own token (the pipe's), and a refused login (busy) */
    ctl_conn_init(&conn, stub_send, 0);
    conn.want = "pipe-token-1";
    r = cmd("s3cret-token");
    CHECK(!conn_open && starts(r, "ERR auth"), "another listener's token");
    ctl_conn_init(&conn, stub_send, 0);
    conn.want = "pipe-token-1";
    r = cmd("pipe-token-1");
    CHECK(conn_open && conn.authed, "the listener's own token");
    ctl_conn_init(&conn, stub_send, 0);
    conn.on_auth = test_refuse;
    r = cmd("s3cret-token");
    CHECK(!conn_open && !conn.authed && starts(r, "ERR busy"), "on_auth refuses: %s", r);
}

static int stub_ext_size(int *w, int *h) { *w = 1024; *h = 768; return 1; }

static void test_lines(void)
{
    login();
    const char *r = cmd("");
    CHECK(conn_open && stub_out_n == 0, "empty line: no reply");
    r = cmd("frobnicate");
    CHECK(starts(r, "ERR unknown"), "unknown: %s", r);
    r = cmd("help me");
    CHECK(starts(r, "ERR help takes no arguments"), "help with argument: %s", r);
    size_t n;
    r = cmd("help");
    CHECK(data_body(r, &n) && strstr(r, "keys STRING"), "help");
    r = cmd("  help  ");
    CHECK(data_body(r, &n), "help with spaces around");
    /* the API version (docs/CONTROL_API.md): "version" and the greeting carry the same number */
    char want[64];
    snprintf(want, sizeof want, "OK vslop %s api %d\n", VSLOP_VERSION_NUM, CTL_API);
    r = cmd("version");
    CHECK(!strcmp(r, want) && CTL_API == 1, "version: %s", r);
    r = cmd("version 2");
    CHECK(starts(r, "ERR version takes no arguments"), "version with an argument: %s", r);
    CHECK(strstr(cmd("help"), "\n  version  "), "version in help");
    /* over-long line: an error, then the session goes on */
    static char big[CTL_LINE_MAX * 3];
    memset(big, 'k', sizeof big);
    r = feed(big, sizeof big);
    CHECK(conn_open && starts(r, "ERR line longer"), "long line: %s", r);
    r = feed("\n", 1);
    CHECK(conn_open && stub_out_n == 0, "end of the long line: no second reply");
    r = cmd("help");
    CHECK(data_body(r, NULL), "after a long line");
    /* exactly CTL_LINE_MAX is fine */
    memset(big, ' ', CTL_LINE_MAX);
    memcpy(big, "help", 4);
    big[CTL_LINE_MAX] = '\n';
    r = feed(big, CTL_LINE_MAX + 1);
    CHECK(data_body(r, NULL), "line of exactly %d bytes", CTL_LINE_MAX);
    r = feed("he\0lp\n", 6);
    CHECK(starts(r, "ERR NUL"), "NUL in a line: %s", r);
    r = cmd("gdb x");
    CHECK(starts(r, "ERR gdb takes no arguments"), "gdb with an argument: %s", r);
    r = cmd("gdb");                                 /* tests/test_gdb.c tests the rest */
    CHECK(starts(r, "OK gdb") && conn.gdb && gdb_hold, "gdb: %s", r);
    r = feed("$D#44", 5);
    CHECK(!conn_open && !strcmp(r, "+$OK#9a") && !gdb_hold && !gdb.on, "gdb detach: %s", r);
    login();
    /* a client that stops reading: the session closes */
    stub_send_fails = 1;
    r = cmd("help");
    stub_send_fails = 0;
    CHECK(!conn_open, "send failure closes");
    login();
    r = cmd("quit");
    CHECK(!conn_open && starts(r, "OK bye"), "quit");
    login();
    r = cmd("quit now");
    CHECK(conn_open && starts(r, "ERR"), "quit with argument");
}

static void test_text_screen(const char *png_path)
{
    login();
    const char *msg = "Hello, control";
    for (int i = 0; msg[i]; i++) wr16(0xB8000 + 2 * (uint32_t)i, (uint16_t)(0x0700 | (uint8_t)msg[i]));
    wr16(0xB8000 + 2 * 80, 0x07B3);   /* a CP437 line drawing character */
    size_t n;
    const char *r = cmd("text");
    const char *b = data_body(r, &n);
    CHECK(b && starts(b, "Hello, control\n.\n"), "text: %s", r);
    r = cmd("text x");
    CHECK(starts(r, "ERR"), "text with argument");
    r = cmd("screen");   /* text mode: drawn with the built-in font, 720x400 */
    b = data_body(r, &n);
    CHECK(b && strstr(r, "png 720x400") && n > 8 && !memcmp(b, "\x89PNG\r\n\x1a\n", 8), "screen in text mode: %.40s", r);
    r = cmd("screen ppm");
    b = data_body(r, &n);
    CHECK(b && starts(b, "P6\n720 400\n255\n") && n == 15 + 720 * 400 * 3, "screen ppm in text mode");
    /* a 64x48, 32-bit framebuffer mode through the DISPI ports */
    bus_out(0x1CE, 2, 1); bus_out(0x1CF, 2, 64);
    bus_out(0x1CE, 2, 2); bus_out(0x1CF, 2, 48);
    bus_out(0x1CE, 2, 3); bus_out(0x1CF, 2, 32);
    bus_out(0x1CE, 2, 4); bus_out(0x1CF, 2, DISPI_ENABLED | DISPI_LFB);
    int w, h;
    CHECK(vga_fb_mode(&w, &h) && w == 64 && h == 48, "framebuffer mode set");
    for (uint32_t i = 0; i < 64 * 48; i++) { uint32_t c = 0x00102030u + i; memcpy(vga.fb + 4 * i, &c, 4); }
    r = cmd("text");
    CHECK(starts(r, "ERR graphics mode 64x48"), "text in graphics: %s", r);
    r = cmd("screen");
    b = data_body(r, &n);
    CHECK(b && strstr(r, "png 64x48") && n > 8 && !memcmp(b, "\x89PNG\r\n\x1a\n", 8), "screen png");
    if (b && png_path) {
        FILE *f = fopen(png_path, "wb");
        if (f) { fwrite(b, 1, n, f); fclose(f); }
    }
    r = cmd("screen ppm");
    b = data_body(r, &n);
    CHECK(b && starts(b, "P6\n64 48\n255\n") && n == 13 + 64 * 48 * 3 && (uint8_t)b[13] == 0x10 &&
          (uint8_t)b[14] == 0x20 && (uint8_t)b[15] == 0x30, "screen ppm");
    r = cmd("screen gif");
    CHECK(starts(r, "ERR"), "screen gif");
    r = cmd("screen png extra");
    CHECK(starts(r, "ERR"), "screen extra");
    /* mouse coordinates are this screen's pixels */
    g_usb = 1;
    r = cmd("mouse 63 47 1");
    CHECK(starts(r, "OK tablet 63,47 of 64x48") && usb_tablet.cur[1] == 0xFF && usb_tablet.cur[2] == 0x7F &&
          usb_tablet.cur[3] == 0xFF && usb_tablet.cur[4] == 0x7F && usb_tablet.cur[0] == 1, "tablet corner: %s", r);
    r = cmd("mouse 1000 1000");
    CHECK(starts(r, "OK tablet 63,47"), "tablet clamps to the screen: %s", r);
    r = cmd("mouse 0 0 0 -3");
    CHECK(starts(r, "OK tablet 0,0") && usb_tablet.cur[1] == 0 && usb_tablet.cur[3] == 0, "tablet origin");
    /* a display that is not the VGA's (virtio-gpu's scanout, here 1024x768
     * over the VGA's 64x48): what "screen" shows is what X and Y mean */
    int (*keep_size)(int *, int *) = display_ext.size;
    display_ext.size = stub_ext_size;
    r = cmd("mouse 1023 767 1");
    CHECK(starts(r, "OK tablet 1023,767 of 1024x768") && usb_tablet.cur[1] == 0xFF && usb_tablet.cur[2] == 0x7F &&
          usb_tablet.cur[3] == 0xFF && usb_tablet.cur[4] == 0x7F, "tablet on the scanout's pixels: %s", r);
    r = cmd("mouse 512 384");
    CHECK(starts(r, "OK tablet 512,384 of 1024x768") && (usb_tablet.cur[1] | usb_tablet.cur[2] << 8) == 16399,
          "scanout middle: %s", r);
    display_ext.size = keep_size;
    g_usb = 0;
    bus_out(0x1CE, 2, 4); bus_out(0x1CF, 2, 0);
}

/* the PS/2 bytes the guest got (stub_kbd, with stub_guest_reads) and those
 * still waiting, in order; both emptied */
static unsigned kq_take(KbdByte *o, unsigned max)
{
    unsigned n = 0;
    for (unsigned i = 0; i < stub_kbd_n && n < max; i++) o[n++] = stub_kbd[i];
    stub_kbd_n = 0;
    while (kq_r != kq_w && n < max) o[n++] = kq[kq_r++ % 128];
    kq_r = kq_w;
    return n;
}

static void test_keys(void)
{
    login();
    KbdByte k[256];
    kq_r = kq_w = 0;
    stub_guest_reads = 1;   /* "keys" types on only while the guest takes them */
    CHECK(g_kbd_fi == 1, "-kbd fi is the default (2026-12-19)");
    g_kbd_fi = 0;           /* these expect the US layout (-kbd us); fi below */
    const char *r = cmd("keys ab\\r");
    unsigned n = kq_take(k, 256);
    CHECK(starts(r, "OK typed 3") && n == 6 && k[0].b == 0x1E && k[1].b == 0x9E && k[2].b == 0x30 && k[3].b == 0xB0 &&
          k[4].b == 0x1C && k[5].b == 0x9C && k[0].has_key && k[0].key == 0x1E61, "keys ab\\r: %s (%u bytes)", r, n);
    r = cmd("keys A");
    n = kq_take(k, 256);
    CHECK(n == 4 && k[0].b == 0x2A && k[1].b == 0x1E && k[1].key == 0x1E41 && k[3].b == 0xAA, "shifted A");
    r = cmd("keys  two  spaces ");
    n = kq_take(k, 256);
    CHECK(starts(r, "OK typed 13"), "spaces kept: %s", r);
    r = cmd("keys \\x41\\e\\\\\\t\\n");
    n = kq_take(k, 256);
    CHECK(starts(r, "OK typed 5") && k[1].b == 0x1E && k[4].b == 0x01 && k[6].b == 0x2B && k[8].b == 0x0F && k[10].b == 0x1C,
          "escapes: %s", r);
    r = cmd("keys \\x");
    n = kq_take(k, 256);
    CHECK(starts(r, "OK typed 1"), "lone \\x types x: %s", r);
    r = cmd("keys \\xZZ");
    n = kq_take(k, 256);
    CHECK(starts(r, "OK typed 3"), "\\xZZ types xZZ: %s", r);
    r = cmd("keys \\x80");
    CHECK(starts(r, "ERR keys: no key types byte 0x80") && kq_r == kq_w, "untypable byte: %s", r);
    r = cmd("keys");
    CHECK(starts(r, "ERR keys: nothing"), "keys with nothing: %s", r);
    /* -kbd fi: AltGr and Shift where a Finnish keyboard has them, UTF-8, dead keys + Space */
    g_kbd_fi = 1;
    r = cmd("keys @\xc3\xa4|");
    n = kq_take(k, 256);
    CHECK(starts(r, "OK typed 4") && n == 14 && k[0].b == 0xE0 && k[1].b == 0x38 && k[2].b == 0x03 && k[2].key == 0x0340 &&
          k[3].b == 0x83 && k[4].b == 0xE0 && k[5].b == 0xB8 && k[6].b == 0x28 && k[7].b == 0xA8 &&
          k[8].b == 0xE0 && k[10].b == 0x56 && k[11].b == 0xD6 && k[13].b == 0xB8, "fi @a-umlaut|: %s (%u bytes)", r, n);
    r = cmd("keys ~");
    n = kq_take(k, 256);
    CHECK(n == 8 && k[2].b == 0x1B && k[6].b == 0x39 && k[7].b == 0xB9, "fi ~ is dead: AltGr+key then Space (%u)", n);
    r = cmd("keys \xc3\xa4");
    CHECK(starts(r, "OK"), "fi: a-umlaut types");
    kq_take(k, 256);
    r = cmd("keys a\\r\\e\\t");     /* Enter, Esc, Tab: the same keys on every layout */
    n = kq_take(k, 256);
    CHECK(starts(r, "OK typed 4") && n == 8 && k[2].b == 0x1C && k[4].b == 0x01 && k[6].b == 0x0F,
          "fi: \\r \\e \\t type Enter, Esc, Tab: %s (%u bytes)", r, n);
    g_kbd_fi = 0;
    r = cmd("keys \xc3\xa4");
    CHECK(starts(r, "ERR keys: no key types byte 0xC3") && kq_r == kq_w, "us: a-umlaut has no key: %s", r);
    /* more than the queue holds: typed as the guest takes them */
    stub_kbd_n = 0;
    char line[2100] = "keys ";
    for (int i = 0; i < 2000; i++) line[5 + i] = (char)('a' + i % 26);
    line[2005] = 0;
    r = cmd(line);
    CHECK(starts(r, "OK typed 2000") && stub_kbd_n + (kq_w - kq_r) == 4000, "2000 keys with a reading guest: %s %u", r, stub_kbd_n);
    stub_guest_reads = 0;
    kq_r = kq_w;
    stub_kbd_n = 0;
    r = cmd(line);
    CHECK(starts(r, "ERR keys: the guest stopped taking keys; typed 4 of 2000"), "keys with no reader: %s", r);
    kq_r = kq_w;

    /* key: Shift+F10, as Windows setup wants for a command prompt */
    r = cmd("key shift down");
    CHECK(starts(r, "OK"), "shift down");
    r = cmd("key F10");
    r = cmd("key shift up");
    n = kq_take(k, 256);
    CHECK(n == 4 && k[0].b == 0x2A && !k[0].has_key && k[1].b == 0x44 && k[1].key == 0x5D00 && k[2].b == 0xC4 && k[3].b == 0xAA,
          "Shift+F10 (%u bytes, key %04X)", n, n > 1 ? k[1].key : 0);
    r = cmd("key rctrl down");
    n = kq_take(k, 256);
    CHECK(n == 2 && k[0].b == 0xE0 && k[1].b == 0x1D, "right Ctrl is E0 1D");
    cmd("key ctrl down");
    r = cmd("key c press");
    n = kq_take(k, 256);
    CHECK(n == 3 && k[1].b == 0x2E && k[1].key == 0x2E03 && k[2].b == 0xAE, "Ctrl+C key word (%04X)", n > 1 ? k[1].key : 0);
    cmd("key ctrl up"); cmd("key rctrl up");
    n = kq_take(k, 256);
    r = cmd("key alt down"); cmd("key x");
    cmd("key alt up");
    n = kq_take(k, 256);
    CHECK(n == 4 && k[1].key == 0x2D00, "Alt+X key word");
    r = cmd("key delete");
    n = kq_take(k, 256);
    CHECK(n == 4 && k[0].b == 0xE0 && k[1].b == 0x53 && k[2].b == 0xE0 && k[3].b == 0xD3, "Delete is extended");
    r = cmd("key ESC up");
    n = kq_take(k, 256);
    CHECK(starts(r, "OK") && n == 1 && k[0].b == 0x81, "names ignore case");
    static const char *const badk[] = { "key", "key nosuchkey", "key a sideways", "key a down extra", "key aa",
                                        "key f13", "key verylongnamethatisnotakey", "key \x01" };
    for (size_t i = 0; i < sizeof badk / sizeof badk[0]; i++) {
        r = cmd(badk[i]);
        CHECK(starts(r, "ERR key"), "%s: %s", badk[i], r);
    }
    CHECK(kq_r == kq_w, "bad key commands typed nothing");
    /* every name in the table works */
    for (size_t i = 0; i < sizeof CTL_KEYS / sizeof CTL_KEYS[0]; i++) {
        char c[64];
        snprintf(c, sizeof c, "key %s", CTL_KEYS[i].name);
        r = cmd(c);
        CHECK(starts(r, "OK"), "%s", c);
        kq_r = kq_w;
    }
}

static void test_mouse_ps2(void)
{
    login();
    acc_dx = acc_dy = m_btn = 0;
    const char *r = cmd("mouse 10 20");
    CHECK(starts(r, "OK ps2 moved 10,20") && acc_dx == 10 && acc_dy == 20 && m_btn == 0, "ps2: %s", r);
    r = cmd("mouse 5 25 3");
    CHECK(starts(r, "OK ps2 moved -5,5") && acc_dx == 5 && acc_dy == 25 && m_btn == 3, "ps2 relative: %s", r);
    static const char *const bad[] = { "mouse", "mouse 1", "mouse -1 2", "mouse 1 -2", "mouse 1 2 8", "mouse 1 2 -1",
        "mouse 1 2 0 128", "mouse 1 2 0 -128", "mouse x 2", "mouse 1 2 3 4 5", "mouse 99999999999 1", "mouse 0x10 1",
        "mouse 1 2 0 -", "mouse 1 2 0 --1" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        r = cmd(bad[i]);
        CHECK(starts(r, "ERR mouse"), "%s: %s", bad[i], r);
    }
    CHECK(acc_dx == 5 && acc_dy == 25, "bad mouse commands moved nothing");
}

static void test_read(void)
{
    login();
    for (int i = 0; i < 64; i++) wr8(0x1000 + (uint32_t)i, (uint8_t)i);
    wr8(0x1010, 'A');
    size_t n;
    const char *r = cmd("read 1000 32");
    const char *b = data_body(r, &n);
    CHECK(b && starts(b, "0000000000001000: 00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f  ................\n"
                         "0000000000001010: 41 11"), "read: %s", r);
    r = cmd("read 0x1000 0x20");
    CHECK(data_body(r, &n) && n == 2 * 84, "read with 0x: %s", r);
    r = cmd("read 1001 3");
    b = data_body(r, &n);
    CHECK(b && starts(b, "0000000000001001: 01 02 03                                         ...\n"), "short read: %s", r);
    r = cmd("read 0 65536");
    CHECK(data_body(r, &n) && n == 4096 * 84, "64 KB read");
    r = cmd("read 1ffff0 16");
    CHECK(data_body(r, NULL), "last 16 bytes of RAM");
    static const char *const bad[] = { "read", "read 1000", "read 1000 0", "read 1000 65537", "read 1000 -1",
        "read zz 1", "read 1000 1 2", "read 1fffff 2", "read 200000 1", "read ffffffffffffffff 16",
        "read 1ffffffffffffffff 1", "read 1000 99999999999999999999999", "read 0x 1", "read 1000 0x",
        "read 100000000 1", "read -1000 1", "read 1000 1e3" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        r = cmd(bad[i]);
        CHECK(starts(r, "ERR read"), "%s: %s", bad[i], r);
    }
}

static void test_machine_commands(void)
{
    login();
    g_reset = 0;
    const char *r = cmd("reset");
    CHECK(starts(r, "OK reset") && g_reset == 1, "reset: %s", r);
    g_reset = 0;
    r = cmd("reset now");
    CHECK(starts(r, "ERR") && g_reset == 0, "reset with argument");
    r = cmd("poweroff now");
    CHECK(starts(r, "ERR") && !g_quit && !g_poweroff, "poweroff with argument: %s", r);
    r = cmd("poweroff");
    CHECK(starts(r, "OK poweroff") && g_quit && g_poweroff, "poweroff: %s", r);
    ATOM_XCHG(&g_quit, 0); ATOM_XCHG(&g_poweroff, 0);

    size_t n;
    r = cmd("regs");
    const char *b = data_body(r, &n);
    CHECK(b && strstr(b, "rip 0000000000001234") && strstr(b, "rax 1111111111111111") && strstr(b, "r15 1111111111111111") &&
          strstr(b, "cs 0010") && strstr(b, "efer 0000000000000500"), "regs: %s", b ? b : r);
    stub_cpu0_answers = 0;
    r = cmd("regs");
    CHECK(starts(r, "ERR CPU 0 did not answer"), "regs, CPU 0 stuck: %s", r);
    r = cmd("stat");
    CHECK(data_body(r, NULL) && strstr(r, "cpu 0: did not answer"), "stat, CPU 0 stuck");
    stub_cpu0_answers = 1;
    r = cmd("stat");
    b = data_body(r, &n);
    CHECK(b && strstr(b, "paused 0") && strstr(b, "cpu 0: stub") && strstr(b, "display: text"), "stat: %s", r);

    g_ncpu = 2;
    r = cmd("pause");
    CHECK(starts(r, "OK paused") && ctl_paused, "pause: %s", r);
    r = cmd("stat");
    CHECK(strstr(r, "paused 1"), "stat while paused");
    r = cmd("reset");
    CHECK(starts(r, "OK reset when resumed"), "reset while paused: %s", r);
    g_reset = 0;
    r = cmd("resume");
    CHECK(starts(r, "OK resumed") && !ctl_paused && !ctl_parked[0] && !ctl_parked[1], "resume: %s", r);
    r = cmd("resume");
    CHECK(starts(r, "OK was not paused"), "resume twice");
    stub_cpu0_answers = 0;   /* CPUs that do not stop */
    r = cmd("pause");
    CHECK(starts(r, "ERR not every CPU stopped"), "pause timeout: %s", r);
    stub_cpu0_answers = 1;
    cmd("resume");
    g_ncpu = 1;

    int gen = dbg_gen;
    r = cmd("debug");
    CHECK(starts(r, "OK off"), "debug shows off: %s", r);
    r = cmd("debug stat,keys");
    CHECK(starts(r, "OK debug stat,keys") && !strcmp(g_debug, "stat,keys") && dbg_gen != gen, "debug set: %s", r);
    int seen = 0, on = 0;
    CHECK(debug_on("keys", &seen, &on) && !debug_on("ahci", &(int){ 0 }, &(int){ 0 }), "debug_on sees it");
    r = cmd("debug");
    CHECK(starts(r, "OK stat,keys"), "debug shows: %s", r);
    static const char *const bad[] = { "debug Stat", "debug a b", "debug %s%s%n", "debug stat;rm",
        "debug aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        r = cmd(bad[i]);
        CHECK(starts(r, "ERR debug") && !strcmp(g_debug, "stat,keys"), "%s: %s", bad[i], r);
    }
    gen = dbg_gen;
    r = cmd("debug off");
    CHECK(starts(r, "OK debug off") && !g_debug[0] && dbg_gen != gen && !debug_on("keys", &seen, &on), "debug off: %s", r);
}

/* The machine crashed (src/core/vm_crash.h, WP-G): every CPU parks and
 * stays parked, stat says why, resume is refused, regs/stat still answer,
 * snapshot save needs no pause, load is refused, reset lets CPU 0 alone
 * through to reset (which clears the crash). */
static void test_crashed(void)
{
    login();
    g_ncpu = 2;
    CHECK(!vm_crashed && !*vm_crash_reason(), "not crashed at start");
    CHECK(vm_crash_set("Unhandled exit reason 0x1234 on CPU 1") && vm_crashed, "crash set");
    CHECK(!vm_crash_set("a second one") && !strcmp(vm_crash_reason(), "Unhandled exit reason 0x1234 on CPU 1"),
          "the first crash's reason stays: %s", vm_crash_reason());
    stub_cpus_pass();
    CHECK(ctl_parked[0] && ctl_parked[1], "both CPUs parked");
    const char *r = cmd("stat");
    const char *b = data_body(r, NULL);
    CHECK(b && starts(b, "crashed: Unhandled exit reason 0x1234 on CPU 1\npaused 1, 2 CPUs") && strstr(b, "cpu 0: stub"),
          "stat while crashed: %s", r);
    r = cmd("resume");
    CHECK(starts(r, "ERR crashed: Unhandled exit reason 0x1234") && vm_crashed, "resume refused: %s", r);
    r = cmd("regs");
    CHECK(data_body(r, NULL) && strstr(r, "rip 0000000000001234"), "regs while crashed: %s", r);
    r = cmd("pause");
    CHECK(starts(r, "OK paused"), "pause while crashed: %s", r);
    ctl_paused = 0;
    r = cmd("snapshot load x.snap");
    CHECK(starts(r, "ERR snapshot load: the machine crashed"), "snapshot load refused: %s", r);
    r = cmd("snapshot save x.snap");
    CHECK(!strstr(r, "pause the machine first"), "snapshot save needs no pause when crashed: %s", r);
    /* take/restore (live disk snapshots): words %-decoded, only a -config VM */
    r = cmd("snapshot take my%20snap a%25b");
    CHECK(starts(r, "ERR snapshot take: this VM was not started from its folder"), "take without -config: %s", r);
    r = cmd("snapshot restore x%zz");
    CHECK(starts(r, "ERR snapshot restore NAME [KEEP]"), "bad %%XX: %s", r);
    r = cmd("snapshot take a%2");
    CHECK(starts(r, "ERR snapshot take NAME [NOTE]"), "cut %%XX: %s", r);
    r = cmd("snapshot take a%00b");
    CHECK(starts(r, "ERR snapshot take NAME"), "%%00 refused: %s", r);
    r = cmd("snapshot take a b c");
    CHECK(starts(r, "ERR snapshot take NAME"), "three words: %s", r);
    r = cmd("snapshot check");
    CHECK(starts(r, "OK snapshot possible"), "snapshot check, nothing in the way: %s", r);
    r = cmd("snapshot check now");
    CHECK(starts(r, "ERR snapshot check (no arguments)"), "snapshot check with a word: %s", r);
    stub_cpus_pass();
    CHECK(ctl_parked[0] && ctl_parked[1], "still parked");
    g_reset = 0;
    stub_kick_runs = 0;   /* this test moves the CPUs itself */
    r = cmd("reset");
    CHECK(starts(r, "OK reset (was crashed)") && g_reset, "reset while crashed: %s", r);
    CHECK(!ctl_park_step(0, 0) && !ctl_parked[0], "CPU 0 leaves for the reset");
    CHECK(ctl_park_step(1, 0) && ctl_parked[1], "CPU 1 stays parked until the reset");
    stub_kick_runs = 1;
    g_reset = 0;
    machine_reset();
    CHECK(!vm_crashed && !*vm_crash_reason(), "machine_reset() clears the crash");
    stub_cpus_pass();
    CHECK(!ctl_parked[0] && !ctl_parked[1], "both CPUs run again");
    r = cmd("stat");
    CHECK(data_body(r, NULL) && starts(data_body(r, NULL), "paused 0"), "stat after reset: %s", r);
    CHECK(vm_crash_set("again") && vm_crashed, "a new crash after the reset is reported");
    machine_reset();
    stub_cpus_pass();
    g_ncpu = 1;

    /* VSLOP_DEBUG=crashtest: once per change of the flags */
    int was = g_on_crash;
    cmd("debug crashtest");
    CHECK(vm_crash_test() && !vm_crash_test(), "crashtest fires once");
    cmd("debug crashtest,stat");
    CHECK(vm_crash_test(), "crashtest fires again after a debug change");
    cmd("debug off");
    CHECK(!vm_crash_test(), "crashtest off");
    g_on_crash = VM_CRASH_AUTO; vm_crash_policy(1);
    CHECK(g_on_crash == VM_CRASH_STOP, "-on-crash default with a watcher: stop");
    g_on_crash = VM_CRASH_AUTO; vm_crash_policy(0);
    CHECK(g_on_crash == VM_CRASH_EXIT, "-on-crash default without: exit");
    char a0[] = "vslop", a1[] = "-on-crash", a2[] = "stop";
    char *av[] = { a0, a1, a2 };
    int i = 1;
    CHECK(vm_crash_option(3, av, &i) && i == 2 && g_on_crash == VM_CRASH_STOP, "-on-crash stop");
    i = 1;
    CHECK(!vm_crash_option(2, av, &i) && i == 1, "-on-crash without a value is not taken");
    g_on_crash = was;
}

/* kbd: the typing layout switched while the machine runs. '-' is scan code
 * 0Ch on a US keyboard and 35h on a Finnish one. */
/* The plain control-port load path quiesces host-threaded devices before it
 * applies anything (the 0.4 CI fix, review event 121): a load without pause
 * is refused - that is the enforced precondition that the vCPUs are parked,
 * so no new command can arrive while quiesce waits - and a paused save+load
 * round trip runs snap_dev_quiesce exactly once (g_snap_quiesce_calls). */
static void test_snap_load_quiesce(void)
{
    login();
    g_ncpu = 1;
    stub_cpus_pass();
    cmd("resume");
    const char *r = cmd("snapshot load q.snap");
    CHECK(starts(r, "ERR snapshot load: pause the machine first"), "load without pause refused (parked-vCPU precondition): %s", r);
    int q0 = g_snap_quiesce_calls;
    r = cmd("pause");
    CHECK(starts(r, "OK paused") && ctl_paused, "pause: %s", r);
    r = cmd("snapshot load q.snap");   /* no such file in this stub: fails at open, AFTER the quiesce */
    CHECK(strstr(r, "cannot open the file"), "load past the quiesce to the file read: %s", r);
    CHECK(g_snap_quiesce_calls == q0 + 1, "the plain load path quiesced before applying (calls %d -> %d)", q0, g_snap_quiesce_calls);
    r = cmd("resume");
    CHECK(starts(r, "OK resumed"), "resume: %s", r);
}

static void test_kbd(void)
{
    login();
    KbdByte k[64];
    kq_r = kq_w = 0;
    stub_guest_reads = 1;
    g_kbd_fi = 0;
    const char *r = cmd("kbd");
    CHECK(starts(r, "OK kbd us"), "kbd shows us: %s", r);
    r = cmd("kbd fi");
    CHECK(starts(r, "OK kbd fi") && g_kbd_fi == 1, "kbd fi: %s", r);
    r = cmd("keys -");
    unsigned n = kq_take(k, 64);
    CHECK(starts(r, "OK typed 1") && n == 2 && k[0].b == 0x35, "'-' in fi: %s (%02X)", r, n ? k[0].b : 0);
    r = cmd("kbd se");
    CHECK(starts(r, "OK kbd fi") && g_kbd_fi == 1, "kbd se is fi: %s", r);
    r = cmd("kbd us");
    CHECK(starts(r, "OK kbd us") && g_kbd_fi == 0, "kbd us: %s", r);
    r = cmd("keys -");
    n = kq_take(k, 64);
    CHECK(starts(r, "OK typed 1") && n == 2 && k[0].b == 0x0C, "'-' in us: %s (%02X)", r, n ? k[0].b : 0);
    static const char *const bad[] = { "kbd de", "kbd FI", "kbd fi us", "kbd %s%n" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        r = cmd(bad[i]);
        CHECK(starts(r, "ERR kbd") && g_kbd_fi == 0, "%s: %s", bad[i], r);
    }
}

/* mic [on|off]: the microphone's switch (only with -audio) */
static void test_mic(void)
{
    login();
    int keep = g_audio;
    g_audio = 0;
    const char *r = cmd("mic on");
    CHECK(starts(r, "ERR mic: this machine has no sound card") && !hda_mic_on(), "no -audio: %s", r);
    g_audio = 1;
    r = cmd("mic");
    CHECK(starts(r, "OK mic off"), "off by default: %s", r);
    r = cmd("mic on");
    CHECK(starts(r, "OK mic on") && hda_mic_on(), "mic on: %s", r);
    static const char *const bad[] = { "mic maybe", "mic ON", "mic on off", "mic %s%n" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        r = cmd(bad[i]);
        CHECK(starts(r, "ERR mic [on|off]") && hda_mic_on(), "%s: %s", bad[i], r);
    }
    r = cmd("mic off");
    CHECK(starts(r, "OK mic off") && !hda_mic_on(), "mic off: %s", r);
    g_audio = keep;
}

/* resize W H: the window's resize, from the control port */
static void test_resize(void)
{
    login();
    int keep = g_vga_virtio;
    g_vga_virtio = 1;
    const char *r = cmd("resize 1601 901");
    CHECK(starts(r, "OK resize 1600x900") && vgpu.so[0].disp_w == 1600 && vgpu.so[0].disp_h == 900, "resize: %s", r);
    r = cmd("resize 1600 900");
    CHECK(starts(r, "OK resize 1600x900 unchanged"), "same again: %s", r);
    r = cmd("resize 10 9999");
    CHECK(starts(r, "OK resize 640x2160"), "clamped: %s", r);
    static const char *const bad[] = { "resize", "resize 800", "resize 800 600 1", "resize -1 600",
                                       "resize 800 x", "resize 70000 600", "resize 99999999999999999999999 1" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        r = cmd(bad[i]);
        CHECK(starts(r, "ERR resize") && vgpu.so[0].disp_w == 640, "%s: %s", bad[i], r);
    }
    /* monitor=N (-monitors): the last word, 1 to the monitors this VM has */
    g_monitors = 2; vgpu.nscan = 2;
    r = cmd("resize 1024 768 monitor=2");
    CHECK(starts(r, "OK resize 1024x768") && vgpu.so[1].disp_w == 1024 && vgpu.so[0].disp_w == 640, "monitor 2: %s", r);
    r = cmd("resize 800 600 monitor=1");
    CHECK(starts(r, "OK resize 800x600") && vgpu.so[0].disp_w == 800 && vgpu.so[1].disp_w == 1024, "monitor 1: %s", r);
    static const char *const badm[] = { "resize 800 600 monitor=3", "resize 800 600 monitor=0", "resize 800 600 monitor=",
                                        "resize 800 600 monitor=x", "resize 800 600 monitor=-1", "resize 800 600 monitor=99999999999",
                                        "screen monitor=3", "screen png monitor=0", "mouse 1 1 monitor=5", "screen monitor=2 png" };
    for (size_t i = 0; i < sizeof badm / sizeof badm[0]; i++) {
        r = cmd(badm[i]);
        CHECK(starts(r, "ERR") && vgpu.so[0].disp_w == 800 && vgpu.so[1].disp_w == 1024, "%s: %s", badm[i], r);
    }
    r = cmd("screen monitor=2");
    CHECK(starts(r, "ERR screen: monitor 2 shows nothing"), "monitor 2 unused by the guest: %s", r);
    r = cmd("mouse 5 5 0 0 monitor=2");
    CHECK(starts(r, "ERR mouse: monitor 2"), "mouse on an unused monitor: %s", r);
    /* monitor N on|off: monitor 2 disconnected and connected again; 1 and absent ones refused */
    r = cmd("monitor");
    CHECK(starts(r, "OK monitors 1 on 2 on\n"), "monitor: %s", r);
    r = cmd("monitor 2 off");
    CHECK(starts(r, "OK monitor 2 off") && vgpu.so[1].unplugged && vgpu_monitor_on(1) == 0, "monitor 2 off: %s", r);
    r = cmd("monitor 2 off");
    CHECK(starts(r, "OK monitor 2 off (unchanged)"), "off twice: %s", r);
    r = cmd("monitor");
    CHECK(starts(r, "OK monitors 1 on 2 off\n"), "monitor: %s", r);
    r = cmd("monitor 2 on");
    CHECK(starts(r, "OK monitor 2 on") && !vgpu.so[1].unplugged, "monitor 2 on: %s", r);
    static const char *const badp[] = { "monitor 1 off", "monitor 3 on", "monitor 0 on", "monitor 2", "monitor 2 maybe",
                                        "monitor x on", "monitor 2 on extra", "monitor -2 off", "monitor 99999999999 on" };
    for (size_t i = 0; i < sizeof badp / sizeof badp[0]; i++) {
        r = cmd(badp[i]);
        CHECK(starts(r, "ERR monitor"), "%s: %s", badp[i], r);
    }
    CHECK(!vgpu.so[1].unplugged && !vgpu.so[0].unplugged && !vgpu.so[2].unplugged, "nothing changed by the refused ones");
    g_monitors = 1; vgpu.nscan = 1;
    r = cmd("monitor 2 off");
    CHECK(starts(r, "ERR monitor: this VM has 1 monitor"), "one monitor: %s", r);
    r = cmd("resize 800 600 monitor=2");
    CHECK(starts(r, "ERR resize: monitor=N"), "one monitor: monitor=2 refused: %s", r);
    g_vga_virtio = 0;
    r = cmd("resize 800 600");
    CHECK(starts(r, "ERR resize: needs the virtio GPU"), "-vga std: %s", r);
    g_vga_virtio = keep;
}

/* COM1 with a TCP client that takes bytes slower than the guest sends. */
static void test_serial(void)
{
    memset(&com1, 0, sizeof com1);
    memset(&stcp, 0, sizeof stcp);
    com1_tx = stcp_tx;
    com1_tx_room = stcp_room;
    stcp_set_client(1);
    static uint8_t got[300000];
    size_t got_n = 0, sent = 0, busy_seen = 0;
    uint32_t seed = 1;
    while (sent < 200000) {
        if (!(bus_in(0x3FD, 1) & 0x20)) {       /* transmitter busy: the client takes a little */
            busy_seen++;
            CHECK(!(bus_in(0x3FD, 1) & 0x40), "TEMT clear with THRE");
            got_n += (size_t)stcp_take(got + got_n, 3000);
            continue;
        }
        for (int f = 0; f < 16 && sent < 200000; f++) {   /* a FIFO's worth, as Linux's 8250 driver writes */
            seed = seed * 1103515245u + 12345u;
            bus_out(0x3F8, 1, (uint8_t)(seed >> 16));
            sent++;
        }
    }
    int k;
    while ((k = stcp_take(got + got_n, 4096)) > 0) got_n += (size_t)k;
    seed = 1;
    int same = got_n == sent;
    for (size_t i = 0; same && i < got_n; i++) { seed = seed * 1103515245u + 12345u; same = got[i] == (uint8_t)(seed >> 16); }
    CHECK(same && !stcp.dropped && busy_seen > 10, "serial: %zu of %zu bytes in order, %u dropped, busy %zu times",
          got_n, sent, stcp.dropped, busy_seen);

    /* the transmitter-empty interrupt waits for room */
    bus_out(0x3F9, 1, 0);                        /* IER: none */
    bus_out(0x3FB, 1, 0x03);                     /* 8N1, DLAB off */
    while (bus_in(0x3FD, 1) & 0x20) bus_out(0x3F8, 1, 'x');
    com1.thr_ipending = 0;
    bus_out(0x3F9, 1, 2);                        /* enable THRI while the line is busy */
    CHECK(!com1.thr_ipending && com1.tx_held, "THR interrupt held while busy");
    CHECK((bus_in(0x3FA, 1) & 0x0F) == 0x01, "IIR: nothing pending while busy");
    while (stcp_take(got, 4096) > 0) { }
    CHECK(com1.thr_ipending && !com1.tx_held && (bus_in(0x3FA, 1) & 0x0F) == 0x02, "THR interrupt once the client took it");

    /* no client: never busy, keeps the newest 64 KB */
    stcp_set_client(0);
    for (uint32_t i = 0; i < 70000; i++) {
        CHECK(i % 1000 || (bus_in(0x3FD, 1) & 0x60) == 0x60, "no client: never busy");
        bus_out(0x3F8, 1, (uint8_t)i);
    }
    got_n = 0;
    while ((k = stcp_take(got + got_n, 4096)) > 0) got_n += (size_t)k;
    CHECK(got_n == STCP_BUF && got[0] == (uint8_t)(70000 - STCP_BUF) && got[got_n - 1] == (uint8_t)69999, "no client: newest kept");
    /* receive: back-pressure through the UART's buffer */
    int pushed = 0;
    while (com1_push('r')) pushed++;
    CHECK(pushed == (int)sizeof com1.rx && (bus_in(0x3FD, 1) & 1), "receive buffer fills");
    for (int i = 0; i < pushed; i++) bus_in(0x3F8, 1);
    CHECK(!(bus_in(0x3FD, 1) & 1) && com1_push('s'), "receive buffer drains");
    com1_tx = com1_tx_stderr;
    com1_tx_room = NULL;
}

/* ---- cdrom: the disc changes while the machine runs (0.5), seen by the
 * guest's ATAPI driver on the IDE secondary channel, programmed I/O */
static void cd_file(const char *path, uint32_t secs, uint8_t fill)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "wb") : NULL;
    if (!f) die("cannot write %s", path);
    uint8_t b[2048];
    memset(b, fill, sizeof b);
    for (uint32_t i = 0; i < secs; i++) fwrite(b, 1, sizeof b, f);
    fclose(f);
}
/* One PACKET command to the secondary master: status after it; up to n
 * bytes of its data into out (*got: how many came). */
static uint8_t atapi_pio(const uint8_t pk[12], uint8_t *out, uint32_t n, uint32_t *got)
{
    LOCK();
    bus_out(0x176, 1, 0xA0);              /* master */
    bus_out(0x174, 1, 0x00); bus_out(0x175, 1, 0x80);   /* byte count limit 32 KB */
    bus_out(0x171, 1, 0);                 /* PIO */
    bus_out(0x177, 1, 0xA0);              /* PACKET */
    for (int i = 0; i < 6; i++) bus_out(0x170, 2, (uint32_t)pk[2 * i] | (uint32_t)pk[2 * i + 1] << 8);
    uint32_t k = 0;
    uint8_t st = (uint8_t)bus_in(0x177, 1);
    for (int guard = 0; (st & ATA_DRQ) && guard < 64; guard++) {
        uint32_t cnt = bus_in(0x174, 1) | bus_in(0x175, 1) << 8;
        for (uint32_t i = 0; i < cnt; i += 2) {
            uint32_t w = bus_in(0x170, 2);
            if (k + 1 < n) { out[k] = (uint8_t)w; out[k + 1] = (uint8_t)(w >> 8); }
            k += 2;
        }
        st = (uint8_t)bus_in(0x177, 1);
    }
    UNLOCK();
    if (got) *got = k;
    return st;
}
static uint8_t atapi_sense(uint8_t *asc)
{
    uint8_t pk[12] = { 0x03, 0, 0, 0, 18 }, r[18] = { 0 };
    atapi_pio(pk, r, sizeof r, NULL);
    *asc = r[12];
    return r[2] & 0x0F;
}
static void test_cdrom(const char *dir)
{
    char a[600], t[600], bad[600];
    snprintf(a, sizeof a, "%s/disc-a.iso", dir);
    snprintf(t, sizeof t, "%s/tools.iso", dir);
    snprintf(bad, sizeof bad, "%s/empty.iso", dir);
    cd_file(a, 16, 0xAA);
    cd_file(t, 32, 0x77);
    cd_file(bad, 0, 0);
    const char *r = cmd("cdrom");
    CHECK(starts(r, "ERR"), "cdrom without a CD drive: %s", r);
    r = cmd("cdrom insert tools");
    CHECK(starts(r, "ERR") && strstr(r, "no CD drive"), "insert without a drive refused (none is added): %s", r);
    /* a machine started with -cdrom disc-a.iso */
    if (!disk_open(&cd, a, 0, 2048)) die("open %s", a);
    cd.drive = 1;
    const char *snapdir0 = g_snapdir;
    g_snapdir = dir;
    vm_opts.tools_default = t;
    LOCK(); ata_reset(); UNLOCK();
    uint8_t tur[12] = { 0x00 }, cap[12] = { 0x25 }, rd[12] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1 };
    uint8_t gesn[12] = { 0x4A, 1, 0, 0, 0x10, 0, 0, 0, 8 }, inq[12] = { 0x12, 0, 0, 0, 36 };
    uint8_t buf[4096], asc = 0;
    uint32_t got = 0;
    CHECK(!(atapi_pio(tur, buf, 0, NULL) & ATA_ERR), "TEST UNIT READY with the disc from start: no unit attention");
    CHECK(starts(cmd("cdrom"), "OK cdrom disc-a.iso"), "cdrom shows the disc: %s", stub_out);
    /* eject */
    r = cmd("cdrom eject");
    CHECK(starts(r, "OK") && strstr(r, "empty now"), "eject: %s", r);
    CHECK(starts(cmd("cdrom"), "OK cdrom empty"), "cdrom after eject: %s", stub_out);
    CHECK(atapi_pio(inq, buf, sizeof buf, &got) == ATA_IDLE && got >= 36, "INQUIRY is not held back by the unit attention");
    CHECK(atapi_pio(gesn, buf, sizeof buf, &got) == ATA_IDLE && (buf[4] & 0x0F) == 3 && !(buf[5] & 2), "GESN: MediaRemoval, no medium");
    CHECK(atapi_pio(gesn, buf, sizeof buf, &got) == ATA_IDLE && (buf[4] & 0x0F) == 0, "GESN: the event once");
    CHECK(atapi_pio(tur, buf, 0, NULL) & ATA_ERR, "TEST UNIT READY after the change fails");
    CHECK(atapi_sense(&asc) == 6 && asc == 0x28, "UNIT ATTENTION, medium may have changed (%x)", asc);
    CHECK(atapi_pio(tur, buf, 0, NULL) & ATA_ERR, "TEST UNIT READY with no disc fails");
    CHECK(atapi_sense(&asc) == 2 && asc == 0x3A, "NOT READY, medium not present (%x)", asc);
    CHECK(atapi_pio(rd, buf, sizeof buf, &got) & ATA_ERR, "READ with no disc fails");
    CHECK(atapi_sense(&asc) == 2 && asc == 0x3A, "READ: medium not present");
    r = cmd("cdrom eject");
    CHECK(starts(r, "OK") && strstr(r, "was empty"), "eject twice: %s", r);
    /* the bundled tools disc */
    r = cmd("cdrom insert tools");
    CHECK(starts(r, "OK") && strstr(r, "tools.iso"), "insert tools: %s", r);
    CHECK(atapi_pio(gesn, buf, sizeof buf, &got) == ATA_IDLE && (buf[4] & 0x0F) == 2 && (buf[5] & 2), "GESN: NewMedia, medium present");
    CHECK(atapi_pio(cap, buf, sizeof buf, &got) & ATA_ERR, "the first media command gets the unit attention");
    CHECK(atapi_sense(&asc) == 6 && asc == 0x28, "unit attention after insert");
    CHECK(!(atapi_pio(cap, buf, sizeof buf, &got) & ATA_ERR) && got == 8 && buf[3] == 31, "READ CAPACITY: the new disc's 32 sectors");
    CHECK(!(atapi_pio(rd, buf, sizeof buf, &got) & ATA_ERR) && got == 2048 && buf[0] == 0x77 && buf[2047] == 0x77, "READ: the new disc's bytes");
    /* the window's tick: out and in again, kept in vm.cfg; someone else's disc is no tools disc */
    {
        char cf[600], m[1500], txt[200];
        const char *cfg0 = cfg_file;
        snprintf(cf, sizeof cf, "%s/vm.cfg", dir);
        cfg_file = cf;
        static const struct { int in; const char *want; } step[] = { { 0, "m = 64\n" }, { 1, "m = 64\nguest-tools = on\n" }, { 0, "m = 64\n" } };
        FILE *f = fopen(cf, "wb");
        CHECK(f && fputs("m = 64\nguest-tools = C:\\old\\vslop-tools.iso\n", f) >= 0 && !fclose(f), "a VM's file");
        CHECK(ctl_tools_in(), "the tools disc is in: ticked");
        for (int i = 0; i < 3; i++) {
            size_t n = 0;
            CHECK(ctl_tools_toggle(m, sizeof m) && ctl_tools_in() == step[i].in && strstr(m, "kept in vm.cfg"), "tick %d: %s", i, m);
            if ((f = fopen(cf, "rb"))) { n = fread(txt, 1, sizeof txt - 1, f); fclose(f); }
            txt[n] = 0;
            CHECK(!strcmp(txt, step[i].want), "tick %d: vm.cfg: %s", i, txt);
        }
        CHECK(starts(cmd("cdrom insert disc-a.iso"), "OK") && !ctl_tools_in(), "another disc: no tick");
        vm_opts.tools_default = NULL;
        CHECK(!ctl_tools_toggle(m, sizeof m) && starts(cmd("cdrom"), "OK cdrom disc-a.iso"), "no tools disc beside vslop: refused, the disc stays: %s", m);
        vm_opts.tools_default = t;
        cfg_file = cfg0;
        remove(cf);
        CHECK(starts(cmd("cdrom insert tools"), "OK"), "the tools disc again");
    }
    /* a file by name: a bare .iso name in the folder only */
    r = cmd("cdrom insert disc-a.iso");
    CHECK(starts(r, "OK") && strstr(r, "disc-a.iso"), "insert FILE: %s", r);
    CHECK(atapi_pio(tur, buf, 0, NULL) & ATA_ERR, "a disc swapped for another: unit attention");
    CHECK(atapi_sense(&asc) == 6 && asc == 0x28, "unit attention after a swap");
    CHECK(!(atapi_pio(rd, buf, sizeof buf, &got) & ATA_ERR) && buf[0] == 0xAA, "READ: disc-a's bytes");
    static const char *const refused[] = {
        "cdrom insert ../disc-a.iso", "cdrom insert /etc/passwd", "cdrom insert disc-a.img", "cdrom insert .iso",
        "cdrom insert sub/disc-a.iso", "cdrom insert ..\\disc-a.iso", "cdrom insert", "cdrom insert a.iso b",
        "cdrom eject now", "cdrom open", "cdrom insert CON.iso",
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        r = cmd(refused[i]);
        CHECK(starts(r, "ERR"), "refused: %s -> %s", refused[i], r);
    }
    r = cmd("cdrom insert missing.iso");
    CHECK(starts(r, "ERR") && starts(cmd("cdrom"), "OK cdrom disc-a.iso"), "a file that is not there: the disc stays");
    r = cmd("cdrom insert empty.iso");
    CHECK(starts(r, "ERR") && strstr(cmd("cdrom insert empty.iso"), "smaller than one"), "an empty file is no disc");
    CHECK(!(atapi_pio(tur, buf, 0, NULL) & ATA_ERR), "refused inserts changed nothing the guest sees");
    vm_opts.tools_default = NULL;
    r = cmd("cdrom insert tools");
    CHECK(starts(r, "ERR"), "no bundled tools disc: %s", r);
    /* a disc change in the middle of a PIO read: the rest is not read from the new disc */
    {
        uint8_t big[12] = { 0x28, 0, 0, 0, 0, 0, 0, 0, 16 };   /* 32 KB: two 16 KB pieces at limit 0x4000 */
        LOCK();
        bus_out(0x176, 1, 0xA0); bus_out(0x174, 1, 0x00); bus_out(0x175, 1, 0x40); bus_out(0x171, 1, 0); bus_out(0x177, 1, 0xA0);
        for (int i = 0; i < 6; i++) bus_out(0x170, 2, (uint32_t)big[2 * i] | (uint32_t)big[2 * i + 1] << 8);
        uint32_t cnt = bus_in(0x174, 1) | bus_in(0x175, 1) << 8;
        UNLOCK();
        CHECK((bus_in(0x177, 1) & ATA_DRQ) && cnt == 0x4000, "first piece ready (%u)", cnt);
        vm_opts.tools_default = t;
        CHECK(starts(cmd("cdrom insert tools"), "OK"), "swap in the middle");
        LOCK();
        for (uint32_t i = 0; i < cnt; i += 2) bus_in(0x170, 2);
        uint8_t st = (uint8_t)bus_in(0x177, 1);
        UNLOCK();
        CHECK((st & ATA_ERR) && !(st & ATA_DRQ), "the transfer stops with an error (status %02x)", st);
        CHECK(atapi_sense(&asc) == 6 && asc == 0x28, "... a unit attention");
    }
    LOCK();
    Disk old;
    cd_media_swap(&cd, NULL, &old);
    cd.drive = 0;
    ata_reset();
    UNLOCK();
    cd_media_close(&old);
    g_snapdir = snapdir0;
    vm_opts.tools_default = NULL;
    remove(a); remove(t); remove(bad);
}

/* nic (0.7.0, net/net_link.h): the list and the cable command's form;
 * the cards' side is in tests/test_e1000e.c and test_virtio_net.c */
static void test_nic(void)
{
    const char *r = cmd("nic");
    CHECK(!strcmp(r, "OK nic none\n"), "nic without a card: %s", r);
    r = cmd("nic 0 link off");
    CHECK(!strncmp(r, "ERR ", 4) && strstr(r, "no network card"), "a cable without a card: %s", r);
    static const char *const bad[] = { "nic 0", "nic 0 link", "nic 0 link maybe", "nic 4 link on", "nic -1 link on",
                                       "nic x link on", "nic 0 cable on", "nic 0 link on now" };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        r = cmd(bad[i]);
        CHECK(!strcmp(r, "ERR nic [N link on|off]\n"), "%s: %s", bad[i], r);
    }
    CHECK(strstr(cmd("help"), "\n  nic N link on|off "), "nic in help");
}

int main(int argc, char **argv)
{
    stub_machine(1);   /* with the xHCI controller, so the tablet exists; g_usb switched per test */
    g_usb = 0;
    test_options();
    test_ratelimit();
    test_bios_trap_gate();
    test_auth();
    test_lines();
    test_text_screen(argc > 1 ? argv[1] : NULL);
    test_keys();
    test_kbd();
    test_mic();
    test_resize();
    test_mouse_ps2();
    test_read();
    test_machine_commands();
    test_nic();
    test_crashed();
    test_snap_load_quiesce();
    test_serial();
    {
        char dir[512] = ".";
        if (argc > 1) {
            snprintf(dir, sizeof dir, "%s", argv[1]);
            char *sl = strrchr(dir, '/');
            if (sl) *sl = 0; else snprintf(dir, sizeof dir, ".");
        }
        test_cdrom(dir);
    }
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
