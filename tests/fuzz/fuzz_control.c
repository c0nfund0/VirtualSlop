// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_control.c - libFuzzer harness for the control port's protocol
 * (src/ctl/control.c): whatever a client sends, on the real machine model with
 * the stub platform of tests/control_stub.h. Also the -control and -serial
 * option parsers, on the input's first line.
 *
 * Input: u8 flags, then the bytes a client sends.
 *   bit 0  -usb (keys and the pointer may go to USB)
 *   bit 1  the guest reads keys (else "keys" waits and gives up)
 *   bit 2  CPU 0 does not answer (requests and pause time out)
 *   bit 3  two CPUs
 *   bit 4  a 32x24 framebuffer is on (screen, text and mouse take that path)
 *   bit 5  already authenticated (else the token must come first)
 *   bits 6-7  how the bytes arrive: all at once, 1, 7 or 64 at a time
 *   flags == FFh: only the option parsers (TCP and pipe: forms)
 *   flags == FEh: the serial line's token login (serial_tcp.c,
 *            stcp_auth_feed): the next byte is the piece size, then
 *            the bytes a -serial ...,token= client sends
 * Seeds: tests/fuzz/make_seeds.py control. Build and run with
 * tests/fuzz/build.sh control and tests/fuzz/run.sh control.
 */
#include "../control_stub.h"

static const char FZ_TOKEN[] = "fuzz-token-1234";

static void fz_options(const uint8_t *d, size_t n)
{
    char arg[300], err[200];
    size_t k = n < sizeof arg - 1 ? n : sizeof arg - 1;
    memcpy(arg, d, k);
    arg[k] = 0;
    char *nl = strchr(arg, '\n');
    if (nl) *nl = 0;
    ctl_parse_opt(arg, err, sizeof err);
    stcp_parse_opt(arg);
    if (strncmp(arg, "tcp:", 4)) { char t[310]; snprintf(t, sizeof t, "tcp:%s", arg); stcp_parse_opt(t); }
    if (strncmp(arg, "pipe:", 5)) { char t[310]; snprintf(t, sizeof t, "pipe:%s", arg); ctl_parse_opt(t, err, sizeof err); stcp_parse_opt(t); }
    ctl_pipe_name_ok(arg);
    memset(&ctl_cfg, 0, sizeof ctl_cfg);
    strcpy(ctl_cfg.token, FZ_TOKEN);
    stcp.on = 0;
    stcp.token[0] = 0;
}

/* The serial login: whatever arrives, in pieces; it ends at the first
 * verdict, and *used never runs past the piece. */
static void fz_serial_login(const uint8_t *d, size_t n)
{
    if (!n) return;
    size_t piece = d[0] ? d[0] : 1;
    d++; n--;
    StcpAuth a;
    memset(&a, 0, sizeof a);
    while (n) {
        size_t k = n < piece ? n : piece, used = 0;
        int r = stcp_auth_feed(&a, FZ_TOKEN, d, k, &used);
        if (used > k || a.n > sizeof a.line) abort();
        if (r) return;
        d += k; n -= k;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    static int inited;
    if (!inited) {
        inited = 1;
        stub_machine(1);
        strcpy(ctl_cfg.token, FZ_TOKEN);
    }
    if (!n) return 0;
    uint8_t f = d[0];
    d++; n--;
    if (f == 0xFF) { fz_options(d, n); return 0; }
    if (f == 0xFE) { fz_serial_login(d, n); return 0; }

    /* the same starting state for every input */
    g_usb = f & 1;
    stub_guest_reads = (f >> 1) & 1;
    stub_cpu0_answers = !((f >> 2) & 1);
    g_ncpu = (f & 8) ? 2 : 1;
    ctl_paused = 0;
    gdb_hold = 0;
    memset((void *)ctl_parked, 0, sizeof ctl_parked);
    memset((void *)gdb_released, 0, sizeof gdb_released);
    kq_r = kq_w = 0;
    stub_kbd_n = 0;
    acc_dx = acc_dy = m_btn = 0;
    g_reset = 0;
    memset(g_debug, 0, sizeof g_debug);
    stub_send_fails = 0;
    bus_out(0x1CE, 2, 1); bus_out(0x1CF, 2, 32);
    bus_out(0x1CE, 2, 2); bus_out(0x1CF, 2, 24);
    bus_out(0x1CE, 2, 3); bus_out(0x1CF, 2, 32);
    bus_out(0x1CE, 2, 4); bus_out(0x1CF, 2, (f & 16) ? DISPI_ENABLED | DISPI_LFB : 0);

    static CtlConn c;
    ctl_conn_init(&c, stub_send, 0);
    c.authed = (f >> 5) & 1;
    static const size_t chunk[4] = { 0, 1, 7, 64 };
    size_t step = chunk[f >> 6];
    if (!step) step = n;
    for (size_t at = 0; at < n; at += step) {
        size_t k = n - at < step ? n - at : step;
        stub_out_n = 0;
        if (!ctl_feed(&c, d + at, k)) break;
    }
    if (c.gdb) gdb_detach();                       /* "gdb": the rest was RSP (fuzz_gdb.c goes deeper) */
    stub_out_n = 0;
    return 0;
}
