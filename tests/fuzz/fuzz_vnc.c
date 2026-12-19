// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_vnc.c - libFuzzer harness for the VNC server's protocol
 * (src/ctl/vnc.c): whatever a viewer sends, through vnc_feed(), with a
 * framebuffer update after each piece (so pixel formats, encodings and
 * requests the input set are all used), and the keysym mapping on every
 * key event. Also -vnc's option parser.
 *
 * Input: u8 flags, then the bytes a viewer sends.
 *   bit 0  a password is set (VNC authentication; the input must answer
 *          the challenge, which the stub's host_random() makes fixed)
 *   bit 1  -kbd fi
 *   bits 2-3  how the bytes arrive: all at once, 1, 7 or 64 at a time
 *   bit 4  the screen changes size between updates
 *   flags == FFh: only the option parser, on the rest as a string
 * Seeds: tests/fuzz/corpus/vnc. Build and run with tests/fuzz/build.sh vnc
 * and tests/fuzz/run.sh vnc.
 */
#include "../control_stub.h"

static int fz_sent;
static int fz_send(VncConn *c, const void *p, size_t n) { (void)c; (void)p; fz_sent += (int)n > 0; return 1; }
static void fz_key(VncConn *c, int down, uint32_t ks) { (void)c; (void)down; int e; (void)vnc_keysym_scan(ks, &e); }
static void fz_qkey(VncConn *c, int down, uint32_t ks, uint32_t code) { (void)c; (void)down; (void)code; int e; (void)vnc_keysym_scan(ks, &e); }
static void fz_ptr(VncConn *c, int b, int x, int y) { (void)c; (void)b; (void)x; (void)y; }
static int fz_w = 40, fz_h = 30;
static void fz_init(VncConn *c, int *w, int *h) { (void)c; *w = fz_w; *h = fz_h; }
static const VncOps fz_ops = { fz_send, fz_key, fz_qkey, fz_ptr, fz_init };

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (!n) return 0;
    uint8_t flags = d[0];
    d++; n--;
    if (flags == 0xFF) {
        char arg[300], err[300];
        size_t k = n < sizeof arg - 1 ? n : sizeof arg - 1;
        memcpy(arg, d, k);
        arg[k] = 0;
        vnc_parse_opt(arg, err, sizeof err);
        return 0;
    }
    g_kbd_fi = (flags >> 1) & 1;
    static const size_t piece[4] = { SIZE_MAX, 1, 7, 64 };
    size_t step = piece[(flags >> 2) & 3];
    VncConn c;
    vnc_conn_init(&c, &fz_ops, NULL, (flags & 1) ? "fuzzpw" : NULL);
    static uint32_t a[64 * 48], b[64 * 48];
    int w = 40, h = 30, pw = 40, ph = 30, have_prev = 0, round = 0;
    for (size_t i = 0; i < 64 * 48; i++) a[i] = (uint32_t)(i * 2654435761u) & 0xFFFFFF;
    while (n) {
        size_t k = n < step ? n : step;
        if (!vnc_feed(&c, d, k)) break;
        d += k; n -= k;
        if ((flags & 16) && (++round & 1)) { w = 64; h = 48; } else { w = 40; h = 30; }
        a[(round * 7) % (w * h)] ^= 0x10101;
        int sent;
        if (!vnc_send_update(&c, a, w, h, have_prev ? b : NULL, pw, ph, &sent)) break;
        if (sent) { memcpy(b, a, sizeof a); pw = w; ph = h; have_prev = 1; }
    }
    g_kbd_fi = 0;
    return 0;
}
