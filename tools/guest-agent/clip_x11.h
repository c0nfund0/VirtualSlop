/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * clip_x11.h - the Linux guest agent's clipboard on a Wayland desktop that
 * gives background programs no clipboard (GNOME), through XWayland.
 *
 * wl-paste and wl-copy need the data-control protocol. Without it they open
 * a small window that takes the keyboard focus, each time they run. GNOME
 * mirrors its clipboard to X11 clients, whether or not they have the focus,
 * and an X11 client is told when it changes (XFIXES). So this is a small
 * X11 client: one connection, one window that is never shown.
 *   - The clipboard changed: the text is asked for (UTF8_STRING, then
 *     text/plain;charset=utf-8), whole or in parts (INCR), at most
 *     XC_TEXT_MAX bytes, and handed to got().
 *   - xc_set(): this client owns the clipboard and answers those who ask.
 * The agent is a static binary without libX11, so the protocol is spoken
 * here: over the display's Unix socket only (no TCP), with
 * MIT-MAGIC-COOKIE-1 from XAUTHORITY, only to a server run by this user or
 * root. Everything is driven by xc_read() and xc_tick() from the caller's
 * loop; nothing waits for an answer. Every length from the server is
 * checked; a message that does not fit XC_BUF ends the connection.
 * Not implemented: MULTIPLE and TIMESTAMP requests, text other than UTF-8.
 *
 * wl_data_control() asks the compositor whether it has data-control (KDE,
 * wlroots): there wl-paste opens no window and this client is not needed.
 *
 * Header-only, included by vslop-agent.c (Linux part) and
 * tests/test_agent.c, which feeds xc_feed() hostile messages.
 */
#ifndef VSLOP_CLIP_X11_H
#define VSLOP_CLIP_X11_H
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "ctl/agent_proto.h"

#define XC_TEXT_MAX AGP_CLIP_MAX
#define XC_PART     65536u                 /* bytes of a property per request, both ways */
#define XC_BUF      (8u + 65535u * 4u)     /* the largest setup answer; every other message is smaller */
#define XC_WAIT_MS  3000u                  /* the clipboard's owner, or the server, does not go on */
#define XC_ALL_MS   10000u                 /* one text in parts, altogether */
#define XC_HOLD_MS  100u                   /* a longer text waits this long: see XC_HOLD */
#define XC_HOLD_MIN 4096u                  /* up to this the owner writes a text in one piece (PIPE_BUF) */
#define XC_GAP_MS   200u                   /* between two reads, however often the clipboard changes */

enum { XC_CLIPBOARD, XC_TARGETS, XC_INCR, XC_PROP0, XC_PROP1, XC_UTF8, XC_MIME, XC_PLAIN, XC_TEXT, XC_ATOMS };
static const char *const xc_names[XC_ATOMS] = {
    "CLIPBOARD", "TARGETS", "INCR", "VSLOP_CLIP_0", "VSLOP_CLIP_1",
    "UTF8_STRING", "text/plain;charset=utf-8", "text/plain", "TEXT"
};
#define XC_A_ATOM   4u                     /* predefined atoms */
#define XC_A_STRING 31u

typedef struct {
    int fd;                                /* -1: not connected */
    enum { XC_SETUP, XC_INIT, XC_READY } phase;
    int dead;                              /* the connection is of no use any more: xc_close() */
    uint16_t seq;                          /* the last request sent */
    uint16_t sel_seq;                      /* the one that asked to be told of changes */
    uint32_t root, win, atom[XC_ATOMS];
    unsigned init_n;                       /* answers of the XC_INIT phase so far */
    uint8_t fix_op, fix_ev;                /* XFIXES: major opcode, first event */
    uint64_t now, t0;                      /* the caller's clock (ms) at the last call; when this was opened */
    /* reading the clipboard */
    int changed;                           /* there is something new to read */
    /* XC_HOLD: a text over XC_HOLD_MIN is there. GNOME hands over half a
     * text, with no sign of it, when something else is copied while it
     * reads: the text is dropped if a change is reported within XC_HOLD_MS. */
    enum { XC_IDLE, XC_ASKED, XC_GET, XC_INCR_WAIT, XC_INCR_GET, XC_HOLD } st;
    int mime;                              /* asked as XC_MIME (UTF8_STRING was refused) */
    int prop;                              /* 0 or 1: the property in use, so that a late answer is not taken for this one's */
    uint16_t get_seq;
    uint32_t off;                          /* bytes of the property read so far */
    uint64_t began, step;
    char *t;                               /* XC_TEXT_MAX bytes */
    size_t tn;
    void (*got)(char *t, size_t n);        /* valid UTF-8, not empty, without NUL; the buffer may be changed */
    /* the text we serve as the clipboard's owner */
    char *own;
    size_t own_n;
    uint8_t *in;                           /* XC_BUF bytes */
    size_t in_n;
} XClip;

static uint16_t xc_g16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }   /* the connection is in our byte order */
static uint32_t xc_g32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void xc_p16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void xc_p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint64_t xc_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

/* All of it, or the connection is dead. The server never waits for its
 * clients, so a full socket empties; one that does not in 2 s is stuck. */
static void xc_write(XClip *c, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint64_t end = xc_ms() + 2000;
    while (n && !c->dead) {
        ssize_t k = send(c->fd, b, n, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (k > 0) { b += k; n -= (size_t)k; continue; }
        if (k < 0 && errno == EINTR) continue;
        struct pollfd pf = { c->fd, POLLOUT, 0 };
        if (k == 0 || errno != EAGAIN || xc_ms() >= end || (poll(&pf, 1, 100) < 0 && errno != EINTR)) c->dead = 1;
    }
}
/* A request: opcode, detail byte, then nw 32-bit words. Returns its sequence number. */
static uint16_t xc_req(XClip *c, uint8_t op, uint8_t detail, const uint32_t *w, unsigned nw)
{
    uint8_t b[64];
    if (nw > sizeof b / 4 - 1) { c->dead = 1; return 0; }
    b[0] = op; b[1] = detail;
    xc_p16(b + 2, (uint16_t)(nw + 1));
    if (nw) memcpy(b + 4, w, nw * 4u);
    xc_write(c, b, 4u + nw * 4u);
    return ++c->seq;
}
/* InternAtom (16) and QueryExtension (98): a name */
static void xc_req_name(XClip *c, uint8_t op, const char *s)
{
    uint8_t b[64];
    size_t n = strlen(s), all = 8 + ((n + 3) & ~(size_t)3);
    if (all > sizeof b) { c->dead = 1; return; }
    memset(b, 0, sizeof b);
    b[0] = op;
    xc_p16(b + 2, (uint16_t)(all / 4));
    xc_p16(b + 4, (uint16_t)n);
    memcpy(b + 8, s, n);
    xc_write(c, b, all);
    c->seq++;
}
/* ChangeProperty: replace, then append part by part; type and format as given */
static void xc_put_prop(XClip *c, uint32_t win, uint32_t prop, uint32_t type, unsigned format, const void *p, size_t n)
{
    static const uint8_t zero[3];
    const uint8_t *d = (const uint8_t *)p;
    int append = 0;
    do {
        size_t k = n > XC_PART ? XC_PART : n;
        uint8_t h[24] = { 18, (uint8_t)(append ? 2 : 0) };
        xc_p16(h + 2, (uint16_t)(6 + (k + 3) / 4));
        xc_p32(h + 4, win); xc_p32(h + 8, prop); xc_p32(h + 12, type);
        h[16] = (uint8_t)format;
        xc_p32(h + 20, (uint32_t)(k / (format / 8)));
        xc_write(c, h, sizeof h);
        xc_write(c, d, k);
        xc_write(c, zero, (4 - k % 4) % 4);
        c->seq++;
        d += k; n -= k;
        append = 1;
    } while (n && !c->dead);
}

/* ---- reading */
static uint32_t xc_prop(const XClip *c) { return c->atom[c->prop ? XC_PROP1 : XC_PROP0]; }
static void xc_ask(XClip *c, int mime)
{
    c->mime = mime;
    c->prop = !c->prop;
    c->st = XC_ASKED;
    c->step = c->now;
    c->tn = 0;
    uint32_t del[] = { c->win, xc_prop(c) };
    xc_req(c, 19, 0, del, 2);
    uint32_t w[] = { c->win, c->atom[XC_CLIPBOARD], c->atom[mime ? XC_MIME : XC_UTF8], xc_prop(c), 0 };
    xc_req(c, 24, 0, w, 5);                /* ConvertSelection, CurrentTime */
}
static void xc_get(XClip *c)               /* the property from c->off on; the server deletes it once it is read to the end */
{
    uint32_t w[] = { c->win, xc_prop(c), 0, c->off / 4u, XC_PART / 4u };
    c->get_seq = xc_req(c, 20, 1, w, 5);
    c->step = c->now;
}
static void xc_done(XClip *c, int ok)
{
    c->st = XC_IDLE;
    if (ok && c->tn && agp_utf8_ok((const uint8_t *)c->t, c->tn)) c->got(c->t, c->tn);
    c->tn = 0;
}
static void xc_on_property(XClip *c, const uint8_t *m, size_t n)
{
    unsigned format = m[1];
    uint32_t type = xc_g32(m + 8), after = xc_g32(m + 12), len = xc_g32(m + 16);
    if (type == c->atom[XC_INCR] && c->st == XC_GET && !c->off) {   /* it comes in parts; reading it deleted it: "go on" */
        c->st = XC_INCR_WAIT;
        c->step = c->now;
        return;
    }
    if (!type && c->st == XC_INCR_GET && !c->off) { c->st = XC_INCR_WAIT; return; }   /* the part was already read */
    if (c->st == XC_INCR_GET && !len && !after && !c->off) {   /* an empty part ends the text, whatever its format */
        c->st = XC_HOLD;
        c->step = c->now;
        return;
    }
    if (format != 8 || len > n - 32 || len > XC_TEXT_MAX - c->tn || (after && (!len || len % 4))) { xc_done(c, 0); return; }
    memcpy(c->t + c->tn, m + 32, len);
    c->tn += len;
    c->off += len;
    if (after) { xc_get(c); return; }
    c->step = c->now;
    if (c->st == XC_INCR_GET) c->st = XC_INCR_WAIT;
    else if (c->tn > XC_HOLD_MIN) c->st = XC_HOLD;
    else xc_done(c, 1);
}

/* ---- serving */
static void xc_serve(XClip *c, const uint8_t *m)
{
    uint32_t who = xc_g32(m + 12), sel = xc_g32(m + 16), target = xc_g32(m + 20), prop = xc_g32(m + 24);
    const uint32_t have[] = { c->atom[XC_TARGETS], c->atom[XC_UTF8], c->atom[XC_MIME], c->atom[XC_PLAIN], c->atom[XC_TEXT], XC_A_STRING };
    int text = 0;
    if (!prop) prop = target;              /* an old client */
    for (unsigned i = 1; i < sizeof have / sizeof have[0]; i++) text |= target == have[i];
    if (!c->own || sel != c->atom[XC_CLIPBOARD] || who == c->win) prop = 0;
    else if (target == have[0]) xc_put_prop(c, who, prop, XC_A_ATOM, 32, have, sizeof have);
    else if (text) xc_put_prop(c, who, prop, target, 8, c->own, c->own_n);
    else prop = 0;
    uint8_t e[40] = { 0 };                 /* SendEvent: SelectionNotify */
    xc_p32(e, who);
    e[8] = 31;
    xc_p32(e + 12, xc_g32(m + 4));
    xc_p32(e + 16, who); xc_p32(e + 20, sel); xc_p32(e + 24, target); xc_p32(e + 28, prop);
    uint32_t w[10];
    memcpy(w, e, sizeof w);
    xc_req(c, 25, 0, w, 10);
}
static void xc_disown(XClip *c)
{
    free(c->own);
    c->own = NULL;
    c->own_n = 0;
}
/* t is the clipboard now. 1 = done; 0 = no connection (yet) */
static int xc_set(XClip *c, const char *t, size_t n)
{
    if (c->fd < 0 || c->dead || c->phase != XC_READY) return 0;
    char *b = (char *)malloc(n ? n : 1);
    if (!b) return 0;
    memcpy(b, t, n);
    xc_disown(c);
    c->own = b;
    c->own_n = n;
    c->st = XC_IDLE;                       /* what was being read is replaced */
    c->changed = 0;
    uint32_t w[] = { c->win, c->atom[XC_CLIPBOARD], 0 };
    xc_req(c, 22, 0, w, 3);
    return !c->dead;
}

/* ---- the connection */
static void xc_on_setup(XClip *c, const uint8_t *m, size_t n)
{
    c->dead = 1;
    if (m[0] != 1 || n < 40) return;       /* refused (the cookie), or asked for more */
    uint32_t base = xc_g32(m + 12), mask = xc_g32(m + 16);
    size_t scr = 40 + (((size_t)xc_g16(m + 24) + 3) & ~(size_t)3) + 8u * (size_t)m[29];
    if (!m[28] || scr + 40 > n || !mask) return;
    c->dead = 0;
    c->root = xc_g32(m + scr);
    c->win = base | (mask & (~mask + 1));  /* the first id of ours after 0 */
    c->phase = XC_INIT;
    xc_req_name(c, 98, "XFIXES");
    for (int i = 0; i < XC_ATOMS; i++) xc_req_name(c, 16, xc_names[i]);
}
static void xc_on_init(XClip *c, const uint8_t *m)   /* the answers come in the order of the requests */
{
    if (!c->init_n) {
        if (!m[8]) { c->dead = 1; return; }          /* no XFIXES */
        c->fix_op = m[9]; c->fix_ev = m[10];
    } else {
        c->atom[c->init_n - 1] = xc_g32(m + 8);
        if (!c->atom[c->init_n - 1]) { c->dead = 1; return; }
    }
    if (++c->init_n <= XC_ATOMS) return;
    uint32_t ver[] = { 1, 0 };
    xc_req(c, c->fix_op, 0, ver, 2);       /* its answer is not needed */
    /* 1x1, input only (class 2), never mapped; told when its properties change */
    uint32_t w[] = { c->win, c->root, 0, 0, 0, 0, 0x800, 0x400000 };
    uint8_t size[4], cls[4];
    xc_p16(size, 1); xc_p16(size + 2, 1);
    xc_p16(cls, 0); xc_p16(cls + 2, 2);
    memcpy(&w[3], size, 4); memcpy(&w[4], cls, 4);
    xc_req(c, 1, 0, w, 8);
    uint32_t sel[] = { c->root, c->atom[XC_CLIPBOARD], 7 };
    c->sel_seq = xc_req(c, c->fix_op, 2, sel, 3);
    c->phase = XC_READY;
    c->changed = 1;                        /* what is on the clipboard already */
}
static void xc_on_msg(XClip *c, const uint8_t *m, size_t n)
{
    unsigned type = m[0] & 0x7F;           /* bit 7: sent by a client */
    uint16_t seq = xc_g16(m + 2);
    if (c->phase == XC_INIT) {
        if (type == 0) c->dead = 1;
        else if (type == 1) xc_on_init(c, m);
        return;
    }
    if (type == 0) {
        if (seq == c->sel_seq) c->dead = 1;
        else if (seq == c->get_seq && (c->st == XC_GET || c->st == XC_INCR_GET)) xc_done(c, 0);
        return;                            /* others: a client that asked for the text is gone */
    }
    if (type == 1) {
        if (seq == c->get_seq && (c->st == XC_GET || c->st == XC_INCR_GET)) xc_on_property(c, m, n);
        return;
    }
    if (type == c->fix_ev) {
        uint32_t owner = xc_g32(m + 8);
        if (xc_g32(m + 12) == c->atom[XC_CLIPBOARD] && owner != c->win) c->changed = owner != 0;
    } else if (type == 28) {               /* PropertyNotify: the next part is there */
        if (c->st == XC_INCR_WAIT && xc_g32(m + 4) == c->win && xc_g32(m + 8) == xc_prop(c) && m[16] == 0) {
            c->st = XC_INCR_GET;
            c->off = 0;
            xc_get(c);
        }
    } else if (type == 29) {               /* SelectionClear: someone else copied */
        if (xc_g32(m + 8) == c->win && xc_g32(m + 12) == c->atom[XC_CLIPBOARD]) xc_disown(c);
    } else if (type == 30) {
        xc_serve(c, m);
    } else if (type == 31 && c->st == XC_ASKED && xc_g32(m + 8) == c->win && xc_g32(m + 16) == c->atom[c->mime ? XC_MIME : XC_UTF8]) {
        uint32_t prop = xc_g32(m + 20);
        if (prop == xc_prop(c)) { c->st = XC_GET; c->off = 0; xc_get(c); }
        else if (!prop && !c->mime) xc_ask(c, 1);
        else if (!prop) xc_done(c, 0);     /* no text on the clipboard */
    }
}
/* The whole messages at the start of p; returns the bytes used. */
static size_t xc_feed(XClip *c, const uint8_t *p, size_t n)
{
    size_t at = 0;
    while (!c->dead) {
        const uint8_t *m = p + at;
        size_t have = n - at, len = 32;
        if (c->phase == XC_SETUP) {
            if (have < 8) break;
            len = 8 + 4u * (size_t)xc_g16(m + 6);
        } else {
            if (have < 32) break;
            if (m[0] == 1 || (m[0] & 0x7F) == 35) {
                uint32_t more = xc_g32(m + 4);
                if (more > (XC_BUF - 32) / 4) { c->dead = 1; break; }
                len += 4u * (size_t)more;
            }
        }
        if (have < len) break;
        if (c->phase == XC_SETUP) xc_on_setup(c, m, len);
        else xc_on_msg(c, m, len);
        at += len;
    }
    return at;
}
/* The socket has something to read (now: the caller's clock in ms). */
static void xc_read(XClip *c, uint64_t now)
{
    c->now = now;
    ssize_t k = recv(c->fd, c->in + c->in_n, XC_BUF - c->in_n, MSG_DONTWAIT);
    if (k < 0 && (errno == EINTR || errno == EAGAIN)) return;
    if (k <= 0) { c->dead = 1; return; }
    c->in_n += (size_t)k;
    size_t used = xc_feed(c, c->in, c->in_n);
    c->in_n -= used;
    memmove(c->in, c->in + used, c->in_n);
}
/* Timeouts, and the next read when the clipboard changed; want: someone takes the text. */
static void xc_tick(XClip *c, uint64_t now, int want)
{
    c->now = now;
    if (c->dead) return;
    if (c->phase != XC_READY) { if (now - c->t0 > 2 * XC_WAIT_MS) c->dead = 1; return; }
    if (c->st == XC_HOLD) {
        if (c->changed) xc_done(c, 0);
        else if (now - c->step >= XC_HOLD_MS) xc_done(c, 1);
    } else if (c->st != XC_IDLE && (now - c->step > XC_WAIT_MS || now - c->began > XC_ALL_MS)) xc_done(c, 0);
    if (c->st == XC_IDLE && c->changed && want && now - c->began >= XC_GAP_MS) {
        c->changed = 0;
        c->began = now;
        xc_ask(c, 0);
    }
}
static void xc_close(XClip *c)
{
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    xc_disown(c);
    free(c->in); free(c->t);
    c->in = NULL; c->t = NULL;
}

/* The display's cookie from an Xauthority file: 16 bytes usually, its
 * length returned, 0 = none. Entries for this machine (or any) and this
 * display number (or any); the machine's name is not compared, it may have
 * changed since the file was written. */
static size_t xc_cookie(const uint8_t *f, size_t n, const char *num, uint8_t *out, size_t cap)
{
    size_t at = 0;
    while (n - at >= 2) {
        unsigned family = (unsigned)f[at] << 8 | f[at + 1];
        const uint8_t *s[4];
        size_t l[4];
        at += 2;
        for (int i = 0; i < 4; i++) {      /* address, number, name, data */
            if (n - at < 2) return 0;
            l[i] = (size_t)f[at] << 8 | f[at + 1];
            at += 2;
            if (n - at < l[i]) return 0;
            s[i] = f + at;
            at += l[i];
        }
        if ((family == 256 || family == 65535) && (!l[1] || (l[1] == strlen(num) && !memcmp(s[1], num, l[1]))) &&
            l[2] == 18 && !memcmp(s[2], "MIT-MAGIC-COOKIE-1", 18) && l[3] && l[3] <= cap) {
            memcpy(out, s[3], l[3]);
            return l[3];
        }
    }
    return 0;
}
/* Connects to display (":N", ":N.S", "unix:N" or the socket's path) and
 * sends the setup request. 1 = c->fd is open; 0 = why. */
static int xc_open(XClip *c, const char *display, const char *xauth, uint64_t now, void (*got)(char *, size_t), char *why, size_t cap)
{
    struct sockaddr_un a;
    char num[8] = "0";
    uint8_t cookie[64], f[8192];
    size_t cn = 0;
    memset(c, 0, sizeof *c);
    c->fd = -1;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (display && *display == '/') {
        if (strlen(display) >= sizeof a.sun_path) { snprintf(why, cap, "DISPLAY is too long"); return 0; }
        memcpy(a.sun_path, display, strlen(display));
    } else {
        const char *p = !display ? "" : !strncmp(display, "unix:", 5) ? display + 5 : *display == ':' ? display + 1 : "";
        size_t k = strspn(p, "0123456789");
        if (!k || k > 5 || (p[k] && p[k] != '.')) { snprintf(why, cap, "no X11 display of this machine in DISPLAY"); return 0; }
        memcpy(num, p, k);
        num[k] = 0;
        snprintf(a.sun_path, sizeof a.sun_path, "/tmp/.X11-unix/X%s", num);
    }
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    struct ucred who;
    socklen_t wl = sizeof who;
    if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof a) || getsockopt(s, SOL_SOCKET, SO_PEERCRED, &who, &wl)) {
        snprintf(why, cap, "XWayland does not answer: %s", strerror(errno));
        if (s >= 0) close(s);
        return 0;
    }
    if (who.uid != getuid() && who.uid != 0) {   /* not the cookie, nor the clipboard, to a stranger */
        snprintf(why, cap, "the X11 display is run by another user (uid %u)", (unsigned)who.uid);
        close(s);
        return 0;
    }
    if (xauth && *xauth) {
        int fd = open(xauth, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        ssize_t k = fd >= 0 ? read(fd, f, sizeof f) : -1;
        if (fd >= 0) close(fd);
        if (k > 0) cn = xc_cookie(f, (size_t)k, num, cookie, sizeof cookie);
    }
    c->in = (uint8_t *)malloc(XC_BUF);
    c->t = (char *)malloc(XC_TEXT_MAX);
    c->fd = s;
    c->got = got;
    c->t0 = c->now = now;
    if (!c->in || !c->t) { snprintf(why, cap, "out of memory"); xc_close(c); return 0; }
    uint8_t r[12 + 20 + 64] = { 0 };
    const uint16_t one = 1;
    r[0] = *(const uint8_t *)&one ? 'l' : 'B';
    xc_p16(r + 2, 11);
    size_t n = 12;
    if (cn) {
        xc_p16(r + 6, 18); xc_p16(r + 8, (uint16_t)cn);
        memcpy(r + 12, "MIT-MAGIC-COOKIE-1", 18);
        memcpy(r + 32, cookie, cn);
        n = 32 + ((cn + 3) & ~(size_t)3);
    }
    xc_write(c, r, n);
    if (c->dead) { snprintf(why, cap, "XWayland closed the connection"); xc_close(c); return 0; }
    return 1;
}

/* Does the Wayland compositor have the data-control protocol wl-paste
 * uses? 1 = yes, 0 = no, -1 = it does not answer. Reads its list of globals
 * (wl_display.get_registry and .sync), at most a second long. */
static int wl_data_control(const char *display, const char *rundir)
{
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    if (!display || !*display) return -1;
    int k = *display == '/' ? snprintf(a.sun_path, sizeof a.sun_path, "%s", display)
                            : snprintf(a.sun_path, sizeof a.sun_path, "%s/%s", rundir ? rundir : "", display);
    if (k < 0 || (size_t)k >= sizeof a.sun_path) return -1;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), r = -1;
    if (s < 0) return -1;
    const uint32_t q[] = { 1, 12u << 16 | 1, 2, 1, 12u << 16 | 0, 3 };   /* get_registry -> 2, sync -> 3 */
    static const char want[] = "zwlr_data_control_manager_v1";
    static uint8_t b[65536];
    size_t n = 0;
    int found = 0;
    uint64_t end = xc_ms() + 1000;
    if (connect(s, (struct sockaddr *)&a, sizeof a) || send(s, q, sizeof q, MSG_NOSIGNAL) != (ssize_t)sizeof q) { close(s); return -1; }
    while (r < 0) {
        uint64_t now = xc_ms();
        struct pollfd pf = { s, POLLIN, 0 };
        if (now >= end || (poll(&pf, 1, (int)(end - now)) < 0 && errno != EINTR)) break;
        ssize_t got = recv(s, b + n, sizeof b - n, MSG_DONTWAIT);
        if (got < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (got <= 0) break;
        n += (size_t)got;
        size_t at = 0;
        while (r < 0 && n - at >= 8) {
            uint32_t id = xc_g32(b + at), w = xc_g32(b + at + 4), len = w >> 16;
            if (len < 8 || len % 4) { close(s); return -1; }
            if (n - at < len) break;
            if (id == 3) r = found;                                   /* the list is complete */
            else if (id == 2 && !(w & 0xFFFF) && len >= 16 + sizeof want && xc_g32(b + at + 12) == sizeof want &&
                     !memcmp(b + at + 16, want, sizeof want)) found = 1;
            at += len;
        }
        n -= at;
        memmove(b, b + at, n);
    }
    close(s);
    return r;
}
#endif
