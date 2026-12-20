/* SPDX-License-Identifier: GPL-3.0-or-later */
/* usbip.c - see usbip.h. */
#include "net/usbip.h"
#include "ctl/control.h"   /* host_recv_wait(), host_send_all() */

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

static void seterr(char *err, size_t errn, const char *fmt, ...)
{
    if (!err || !errn) return;
    va_list a;
    va_start(a, fmt);
    vsnprintf(err, errn, fmt, a);
    va_end(a);
}

/* ------------------------------------------------------------ encoding */
static void put_basic(uint8_t *h, uint32_t cmd, uint32_t seq, uint32_t devid, uint32_t dir, uint32_t ep)
{
    memset(h, 0, USBIP_HDR);
    put32(h, cmd); put32(h + 4, seq); put32(h + 8, devid); put32(h + 12, dir); put32(h + 16, ep);
}
void usbip_put_submit(uint8_t *h, uint32_t seq, uint32_t devid, int in, int ep, uint32_t len,
                      uint32_t interval, const uint8_t setup[8])
{
    put_basic(h, USBIP_CMD_SUBMIT, seq, devid, in ? USBIP_DIR_IN : USBIP_DIR_OUT, (uint32_t)ep & 15);
    put32(h + 20, in ? USBIP_URB_DIR_IN : 0);   /* transfer_flags */
    put32(h + 24, len);                         /* transfer_buffer_length */
    put32(h + 28, 0);                           /* start_frame */
    put32(h + 32, 0);                           /* number_of_packets: not isochronous */
    put32(h + 36, interval);
    if (setup) memcpy(h + 40, setup, 8);
}
void usbip_put_submit_iso(uint8_t *h, uint32_t seq, uint32_t devid, int ep, uint32_t npk, uint32_t pkt,
                          uint32_t interval)
{
    put_basic(h, USBIP_CMD_SUBMIT, seq, devid, USBIP_DIR_IN, (uint32_t)ep & 15);
    put32(h + 20, USBIP_URB_DIR_IN | USBIP_URB_ISO_ASAP);
    put32(h + 24, npk * pkt);                   /* the caller keeps npk * pkt small (usb_pass.h) */
    put32(h + 28, 0);                           /* start_frame: ASAP */
    put32(h + 32, npk);
    put32(h + 36, interval);
}
void usbip_put_iso_desc(uint8_t *d, uint32_t offset, uint32_t len)
{
    put32(d, offset); put32(d + 4, len); put32(d + 8, 0); put32(d + 12, 0);
}
void usbip_parse_iso_desc(const uint8_t *d, uint32_t *actual, int32_t *status)
{
    *actual = get32(d + 8);
    *status = (int32_t)get32(d + 12);
}
void usbip_put_unlink(uint8_t *h, uint32_t seq, uint32_t devid, uint32_t target)
{
    put_basic(h, USBIP_CMD_UNLINK, seq, devid, 0, 0);
    put32(h + 20, target);
}

/* ------------------------------------------------------------ decoding */
int usbip_parse_ret(const uint8_t *h, UsbipRet *r, char *err, size_t errn)
{
    r->cmd = get32(h);
    r->seq = get32(h + 4);
    r->status = (int32_t)get32(h + 20);
    r->actual = r->npk = 0;
    if (r->cmd == USBIP_RET_SUBMIT) {
        r->actual = get32(h + 24);
        r->npk = get32(h + 32);
        return 1;
    }
    if (r->cmd == USBIP_RET_UNLINK) return 1;
    seterr(err, errn, "unknown reply command %08X", (unsigned)r->cmd);
    return 0;
}

/* A string field of n bytes: up to the first NUL, printable ASCII only. */
static void get_str(char *out, size_t outn, const uint8_t *p, size_t n)
{
    size_t k = 0;
    for (size_t i = 0; i < n && p[i] && k + 1 < outn; i++) out[k++] = p[i] >= 0x20 && p[i] < 0x7F ? (char)p[i] : '?';
    out[k] = 0;
}
int usbip_parse_dev(const uint8_t *rec, UsbipDev *d)
{
    memset(d, 0, sizeof *d);
    get_str(d->path, sizeof d->path, rec, 256);
    get_str(d->busid, sizeof d->busid, rec + 256, 32);
    d->busnum = get32(rec + 288);
    d->devnum = get32(rec + 292);
    d->speed = get32(rec + 296);
    d->vid = get16(rec + 300); d->pid = get16(rec + 302); d->bcd = get16(rec + 304);
    d->cls = rec[306]; d->subcls = rec[307]; d->proto = rec[308];
    d->config = rec[309]; d->nconfigs = rec[310]; d->nifs = rec[311];
    return usbip_busid_ok(d->busid);
}
int usbip_busid_ok(const char *s)
{
    size_t n = 0;
    for (; s[n]; n++) {
        char c = s[n];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '.' || c == ':'))
            return 0;
        if (n >= 31) return 0;
    }
    return n > 0;
}
const char *usbip_speed_name(uint32_t speed)
{
    switch (speed) {
    case USBIP_SPEED_LOW: return "low";
    case USBIP_SPEED_FULL: return "full";
    case USBIP_SPEED_HIGH: return "high";
    case USBIP_SPEED_WIRELESS: return "wireless";
    case USBIP_SPEED_SUPER: return "super";
    case USBIP_SPEED_SUPER_PLUS: return "super+";
    }
    return "unknown";
}

int usbip_parse_op(const uint8_t *h, uint16_t code, uint32_t *status, char *err, size_t errn)
{
    uint16_t v = get16(h), c = get16(h + 2);
    *status = get32(h + 4);
    if (v != USBIP_VERSION) { seterr(err, errn, "the server speaks USB/IP version %X.%X.%X, not 1.1.1", v >> 8, (v >> 4) & 15, v & 15); return 0; }
    if (c != code) { seterr(err, errn, "the server answered with code %04X, not %04X", c, code); return 0; }
    return 1;
}

int usbip_read_devlist(UsbipRead rd, void *ctx, UsbipDev *out, int max, char *err, size_t errn)
{
    uint8_t b[4], rec[USBIP_DEV_REC];
    if (!rd(ctx, b, 4)) { seterr(err, errn, "the device list ended early"); return -1; }
    uint32_t n = get32(b);
    if (n > USBIP_MAX_DEVS) { seterr(err, errn, "the server lists %u devices (at most %d taken)", (unsigned)n, USBIP_MAX_DEVS); return -1; }
    for (uint32_t i = 0; i < n; i++) {
        UsbipDev d;
        if (!rd(ctx, rec, sizeof rec)) { seterr(err, errn, "the device list ended early"); return -1; }
        if (!usbip_parse_dev(rec, &d)) { seterr(err, errn, "the device list has a device without a valid bus ID"); return -1; }
        if (d.nifs > USBIP_MAX_IFS) { seterr(err, errn, "device %s has %u interfaces", d.busid, (unsigned)d.nifs); return -1; }
        for (unsigned k = 0; k < d.nifs; k++) {
            if (!rd(ctx, b, 4)) { seterr(err, errn, "the device list ended early"); return -1; }
            d.if_cls[k] = b[0];
        }
        if ((int)i < max) out[i] = d;
    }
    return (int)n;
}

/* ------------------------------------------------------------ blocking */
#define USBIP_CONNECT_MS 3000
#define USBIP_REPLY_MS   5000
typedef struct { intptr_t s; int ms; } SockRd;
/* n bytes within the time limit (a limit for each wait, not the total:
 * a server that trickles is cut off by the record counts above) */
static int sock_read(void *ctx, void *p, size_t n)
{
    SockRd *r = (SockRd *)ctx;
    uint8_t *b = (uint8_t *)p;
    while (n) {
        int k = host_recv_wait(r->s, b, n > 65536 ? 65536 : (int)n, r->ms);
        if (k <= 0) return 0;
        b += k; n -= (size_t)k;
    }
    return 1;
}

static intptr_t usbip_connect(uint32_t ip, uint16_t port, char *err, size_t errn)
{
    intptr_t s = host_tcp_connect_wait(ip, port, USBIP_CONNECT_MS);
    if (s == -1)
        seterr(err, errn, "no USB/IP server answers on %u.%u.%u.%u:%u (on Windows: install usbipd-win, "
               "\"winget install --exact --id dorssel.usbipd-win\"; on Linux: start usbipd)",
               (unsigned)(ip >> 24), (unsigned)(ip >> 16 & 255), (unsigned)(ip >> 8 & 255), (unsigned)(ip & 255), (unsigned)port);
    return s;
}

int usbip_devlist(uint32_t ip, uint16_t port, UsbipDev *out, int max, char *err, size_t errn)
{
    intptr_t s = usbip_connect(ip, port, err, errn);
    if (s == -1) return -1;
    uint8_t h[8];
    put16(h, USBIP_VERSION); put16(h + 2, USBIP_OP_REQ_DEVLIST); put32(h + 4, 0);
    SockRd r = { s, USBIP_REPLY_MS };
    uint32_t st;
    int n = -1;
    if (!host_send_all(s, h, sizeof h)) seterr(err, errn, "the USB/IP server closed the connection");
    else if (!sock_read(&r, h, sizeof h)) seterr(err, errn, "no answer from the USB/IP server");
    else if (!usbip_parse_op(h, USBIP_OP_REP_DEVLIST, &st, err, errn)) { }
    else if (st) seterr(err, errn, "the USB/IP server refused to list its devices (status %u)", (unsigned)st);
    else n = usbip_read_devlist(sock_read, &r, out, max, err, errn);
    host_sock_close(s);
    return n;
}

intptr_t usbip_import(uint32_t ip, uint16_t port, const char *busid, UsbipDev *d, char *err, size_t errn)
{
    if (!usbip_busid_ok(busid)) { seterr(err, errn, "\"%s\" is not a USB bus ID (like 1-4)", busid); return -1; }
    intptr_t s = usbip_connect(ip, port, err, errn);
    if (s == -1) return -1;
    uint8_t h[40], rec[USBIP_DEV_REC];
    memset(h, 0, sizeof h);
    put16(h, USBIP_VERSION); put16(h + 2, USBIP_OP_REQ_IMPORT);
    memcpy(h + 8, busid, strlen(busid));        /* at most 31 bytes: usbip_busid_ok() */
    SockRd r = { s, USBIP_REPLY_MS };
    uint32_t st;
    int ok = 0;
    if (!host_send_all(s, h, sizeof h)) seterr(err, errn, "the USB/IP server closed the connection");
    else if (!sock_read(&r, h, 8)) seterr(err, errn, "the USB/IP server closed the connection: is %s shared? "
                                          "(Windows: \"usbipd bind --busid %s\" once, as administrator)", busid, busid);
    else if (!usbip_parse_op(h, USBIP_OP_REP_IMPORT, &st, err, errn)) { }
    else if (st) seterr(err, errn, "the USB/IP server refused %s (status %u): not shared, not there, or in use by another "
                        "client (Windows: \"usbipd list\" shows it; \"usbipd bind --busid %s\" once, as administrator)",
                        busid, (unsigned)st, busid);
    else if (!sock_read(&r, rec, sizeof rec)) seterr(err, errn, "the USB/IP server's import reply ended early");
    else if (!usbip_parse_dev(rec, d)) seterr(err, errn, "the USB/IP server's import reply is malformed");
    else if (strcmp(d->busid, busid)) seterr(err, errn, "the USB/IP server sent device %s, not %s", d->busid, busid);
    else ok = 1;
    if (!ok) { host_sock_close(s); return -1; }
    return s;
}
