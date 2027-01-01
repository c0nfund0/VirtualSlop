/* SPDX-License-Identifier: GPL-3.0-or-later */
/* usb_pass.c - see usb_pass.h and docs/USB_PASSTHROUGH.md. */
#include "dev/usb_pass.h"
#include "dev/dev_xhci.h"
#include "core/kbd_layout.h"   /* g_usb */
#include "ctl/control.h"       /* host_recv_wait(), host_send_all(), host_thread() */

/* One URB in a device's table. */
enum { PU_FREE, PU_QUEUED, PU_SENT };
typedef struct {
    int state;
    UsbXfer *x;                    /* NULL: one of ours (port reset); its reply is dropped */
    uint32_t seq;
    int sending;                   /* the sender is writing it to the socket now */
    int ret_early, ret_status;     /* its reply came while it was being sent */
    uint32_t ret_actual;
    int unlink;                    /* 0 none, 1 to send, 2 sent (unlink_seq), 3 answered "completed" */
    uint32_t unlink_seq;
    uint8_t setup[8];              /* ours */
    int iso;                       /* isochronous IN: its stream's index + 1 (x is NULL), 0 = not */
    int iso_ep;
    uint32_t iso_gen, iso_npk, iso_pkt, iso_interval;
    uint8_t isod[PASS_ISO_PKTS * USBIP_ISO_DESC];   /* the descriptors sent after the header */
} PassUrb;

/* An isochronous IN stream (docs/USB_PASSTHROUGH.md "Isochronous IN"):
 * up to PASS_ISO_URBS URBs kept in flight at the server from iso_start()
 * to iso_stop(), whatever the guest does meanwhile; the packets they
 * bring back wait in a queue of qn packets, which the xHCI empties into
 * the guest's TDs (iso_take()). A packet that finds the queue full is
 * dropped and counted, never waited for. Counters stay from attach to
 * detach, across restarts of the stream. Under the device lock. */
typedef struct {
    int ep;                        /* endpoint number 1-15; 0 = entry unused */
    int on;                        /* streaming */
    uint32_t gen;                  /* changes at every start and stop: older URBs' packets are stale */
    uint32_t pkt, npk, interval;   /* packet size, packets per URB, the URBs' interval */
    uint8_t *qbuf;                 /* qn packets of pkt bytes; qlen: their lengths */
    uint32_t *qlen;
    uint32_t qn, qhead, qcount, qpeak;
    uint64_t urbs, pk_in, pk_out, drop_full, drop_err, drop_bad, cut, flushed, urb_err;
} PassIso;

/* PS_ATTACHING: an attach owns the slot while the import runs (no lock
 * held); nothing else may take, detach or clean it up (AUD-17). */
enum { PS_FREE, PS_DOWN, PS_ATTACHING, PS_UP };
#define PASS_RXB 16384             /* the receiver's bounce buffer */
typedef struct {
    UsbDev u;                      /* first: the xHCI's view */
    int state;                     /* PS_*; PS_UP while threads > 0 */
    int startup;                   /* from -usbdev */
    int free_after;                /* usb detach: forget it once the threads end */
    char busid[32];
    uint32_t ip;
    uint16_t port;
    volatile atom_t closing;       /* the threads are to end */
    int threads;                   /* running (0, 1 or 2) */
    intptr_t sock;
    void *ev;                      /* wakes the sender; made once, kept */
    UsbipDev info;
    uint32_t devid, seq;
    int xport;                     /* xHCI port index, -1 none */
    PassUrb q[USB_PASS_URBS];
    uint64_t n_urbs, b_in, b_out, n_err;
    uint64_t n_why[5];             /* n_err by USB_XS_*: stalled, error, cancelled, gone (index 0 unused) */
    char why[320];                 /* why it is not attached (PS_DOWN) */
    PassIso iso[PASS_ISO_EPS];
    uint8_t rxb[PASS_RXB];         /* IN data lands here first (the receiver's own) */
    uint8_t isorx[PASS_ISO_URB_MAX + PASS_ISO_PKTS * USBIP_ISO_DESC];   /* an ISO reply, the same */
} UsbPass;
static UsbPass pass[USB_PASS_MAX];

static int pass_log(void)
{
    static int seen, on;
    return debug_on("usbpass", &seen, &on);
}

/* ---------------------------------------------------------------- options */
int usb_pass_parse_server(const char *s, size_t n, uint32_t *ip, uint16_t *port)
{
    char b[64];
    if (n >= sizeof b) return 0;
    memcpy(b, s, n); b[n] = 0;
    *ip = 0x7F000001u; *port = USBIP_PORT;
    char *colon = strchr(b, ':');
    if (colon) {
        *colon = 0;
        char *e;
        unsigned long p = strtoul(colon + 1, &e, 10);
        if (*e || e == colon + 1 || p == 0 || p > 65535) return 0;
        *port = (uint16_t)p;
    }
    if (!*b || !strcmp(b, "localhost")) return 1;
    unsigned a[4]; char tail;
    if (sscanf(b, "%u.%u.%u.%u%c", &a[0], &a[1], &a[2], &a[3], &tail) != 4) return 0;
    for (int i = 0; i < 4; i++) if (a[i] > 255) return 0;
    *ip = a[0] << 24 | a[1] << 16 | a[2] << 8 | a[3];
    return 1;
}

int usb_pass_parse(const char *v, uint32_t *ip, uint16_t *port, char *busid, size_t bn, char *err, size_t errn)
{
    const char *id = NULL;
    *ip = 0x7F000001u; *port = USBIP_PORT;
    if (!strncmp(v, "usbip:", 6)) {
        const char *comma = strchr(v + 6, ',');
        if (!comma) { snprintf(err, errn, "-usbdev %s: busid= is missing (usbip:HOST:PORT,busid=1-4)", v); return 0; }
        if (!usb_pass_parse_server(v + 6, (size_t)(comma - v - 6), ip, port)) {
            snprintf(err, errn, "-usbdev %s: the server is HOST[:PORT], with HOST as four numbers (127.0.0.1)", v); return 0;
        }
        if (strncmp(comma + 1, "busid=", 6)) { snprintf(err, errn, "-usbdev %s: expected busid= after the server", v); return 0; }
        id = comma + 7;
    } else if (!strncmp(v, "busid=", 6)) id = v + 6;
    else id = v;
    if (!usbip_busid_ok(id) || strlen(id) >= bn) {
        snprintf(err, errn, "-usbdev %s: \"%s\" is not a USB bus ID (like 1-4; \"usbipd list\" shows them)", v, id); return 0;
    }
    strcpy(busid, id);
    return 1;
}

int usb_pass_option(int argc, char **argv, int *i)
{
    if (strcmp(argv[*i], "-usbdev")) return 0;
    if (*i + 1 >= argc) die("-usbdev needs a value: usbip:[HOST[:PORT]],busid=ID");
    const char *v = argv[++*i];
    char err[300];
    UsbPass *p = NULL;
    for (int k = 0; k < USB_PASS_MAX && !p; k++) if (pass[k].state == PS_FREE) p = &pass[k];
    if (!p) die("-usbdev %s: at most %d USB devices", v, USB_PASS_MAX);
    if (!usb_pass_parse(v, &p->ip, &p->port, p->busid, sizeof p->busid, err, sizeof err)) die("%s", err);
    for (int k = 0; k < USB_PASS_MAX; k++)
        if (&pass[k] != p && pass[k].state != PS_FREE && !strcmp(pass[k].busid, p->busid) && pass[k].ip == p->ip && pass[k].port == p->port)
            die("-usbdev %s: given twice", v);
    p->state = PS_DOWN;
    p->startup = 1;
    p->why[0] = 0;
    g_usb = 1;                     /* the devices sit on the xHCI */
    return 1;
}

/* ---------------------------------------------------------------- the table
 * Under the device lock. */
static uint32_t pass_seq(UsbPass *p)
{
    if (++p->seq == 0) p->seq = 1;
    return p->seq;
}
static int pass_slot(UsbPass *p)
{
    for (int i = 0; i < USB_PASS_URBS; i++) if (p->q[i].state == PU_FREE) return i;
    return -1;
}
/* URB i finished: its transfer gets the result. The caller wakes the
 * xHCI (xhci_async_done()) after letting go of the lock. */
static void pass_done(UsbPass *p, int i, int status, uint32_t actual)
{
    PassUrb *q = &p->q[i];
    if (q->x) {
        if (status != USB_XS_OK) { p->n_err++; if (status > 0 && status < 5) p->n_why[status]++; }
        if (q->x->in) p->b_in += actual;
        q->x->status = status;
        q->x->actual = actual <= q->x->len ? actual : q->x->len;
        if (!q->x->t_ans) q->x->t_ans = host_ns();
        ATOM_XCHG(&q->x->done, 1);
    }
    memset(q, 0, sizeof *q);
}
static int pass_status(int32_t s)
{
    if (s == 0 || s == -USBIP_EREMOTEIO) return USB_XS_OK;   /* EREMOTEIO: short, with "short not OK" */
    if (s == -USBIP_EPIPE) return USB_XS_STALL;
    if (s == -USBIP_ECONNRESET || s == -USBIP_ENOENT) return USB_XS_CANCELLED;
    if (s == -USBIP_ESHUTDOWN || s == -USBIP_ENODEV) return USB_XS_GONE;
    return USB_XS_ERROR;
}
/* Slot i still holds the transfer x sent as seq (lock held); while it
 * does, x is not done and x->buf is the device's. */
static int pass_same(UsbPass *p, int i, uint32_t seq, const UsbXfer *x)
{
    const PassUrb *q = &p->q[i];
    return q->state == PU_SENT && q->seq == seq && q->x == x;
}
static UsbPass *pass_of(UsbDev *d) { return (UsbPass *)d; }   /* u is the first member */

/* ---------------------------------------------------------------- isochronous IN
 * Under the device lock. */
static int pass_free_slots(const UsbPass *p)
{
    int n = 0;
    for (int i = 0; i < USB_PASS_URBS; i++) n += p->q[i].state == PU_FREE;
    return n;
}
/* Keep PASS_ISO_URBS URBs of stream s's current generation queued or at
 * the server (no unlink asked), leaving PASS_ISO_RESERVE table slots free
 * for control and bulk transfers. */
static void pass_iso_fill(UsbPass *p, PassIso *s)
{
    if (!s->on || p->state != PS_UP || ATOM_LOAD(&p->closing)) return;
    int si = (int)(s - p->iso) + 1, n = 0, added = 0;
    for (int i = 0; i < USB_PASS_URBS; i++) {
        const PassUrb *q = &p->q[i];
        n += q->state != PU_FREE && q->iso == si && q->iso_gen == s->gen && !q->unlink;
    }
    while (n < PASS_ISO_URBS && pass_free_slots(p) > PASS_ISO_RESERVE) {
        int i = pass_slot(p);
        PassUrb *q = &p->q[i];
        memset(q, 0, sizeof *q);
        q->state = PU_QUEUED;
        q->seq = pass_seq(p);
        q->iso = si; q->iso_ep = s->ep; q->iso_gen = s->gen;
        q->iso_npk = s->npk; q->iso_pkt = s->pkt; q->iso_interval = s->interval;
        for (uint32_t k = 0; k < s->npk; k++) usbip_put_iso_desc(q->isod + k * USBIP_ISO_DESC, k * s->pkt, s->pkt);
        s->urbs++; p->n_urbs++;
        n++; added = 1;
    }
    if (added && p->ev) host_event_set(p->ev);
}
static void pass_iso_free(PassIso *s)
{
    free(s->qbuf); free(s->qlen);
    s->qbuf = NULL; s->qlen = NULL;
    s->qn = s->qhead = s->qcount = 0;
}
/* Stop stream s: queued packets go, its URBs are unlinked (or freed if
 * not sent yet); their replies, if any come, are stale (gen). */
static void pass_iso_halt(UsbPass *p, PassIso *s)
{
    int si = (int)(s - p->iso) + 1, unl = 0;
    s->flushed += s->qcount;
    s->on = 0;
    s->gen++;
    pass_iso_free(s);
    for (int i = 0; i < USB_PASS_URBS; i++) {
        PassUrb *q = &p->q[i];
        if (q->state == PU_FREE || q->iso != si) continue;
        if (q->state == PU_QUEUED && !q->sending) memset(q, 0, sizeof *q);
        else if (q->state == PU_SENT && !q->unlink) { q->unlink = 1; unl = 1; }
    }
    if (unl && p->ev) host_event_set(p->ev);
}
static PassIso *pass_iso_find(UsbPass *p, int ep)
{
    for (int k = 0; k < PASS_ISO_EPS; k++) if (p->iso[k].ep == ep) return &p->iso[k];
    return NULL;
}
static int pass_iso_start(UsbDev *d, int ep, uint32_t pkt, uint32_t interval)   /* vCPU thread, lock held */
{
    UsbPass *p = pass_of(d);
    if (p->state != PS_UP || ATOM_LOAD(&p->closing) || ep < 1 || ep > 15 || !pkt || pkt > PASS_ISO_PKT_MAX ||
        !interval || interval > 32768) return 0;
    PassIso *s = pass_iso_find(p, ep);
    if (!s) s = pass_iso_find(p, 0);
    if (!s) {
        log_once(LOG_WARN, "USB device %s: more than %d isochronous IN endpoints streaming at once; the others fail",
                 p->busid, PASS_ISO_EPS);
        return 0;
    }
    if (s->on) pass_iso_halt(p, s);
    uint32_t qn = PASS_ISO_QBYTES / pkt;
    if (qn > PASS_ISO_QMAX) qn = PASS_ISO_QMAX;
    s->qbuf = (uint8_t *)malloc((size_t)qn * pkt);
    s->qlen = (uint32_t *)calloc(qn, sizeof *s->qlen);
    if (!s->qbuf || !s->qlen) { pass_iso_free(s); return 0; }
    s->ep = ep;
    s->qn = qn; s->qhead = s->qcount = 0;
    s->pkt = pkt;
    s->npk = PASS_ISO_URB_MAX / pkt < PASS_ISO_PKTS ? PASS_ISO_URB_MAX / pkt : PASS_ISO_PKTS;   /* >= 2: pkt <= 48 KB */
    s->interval = interval;
    s->gen++;
    s->on = 1;
    if (pass_log()) vlog(LOG_DEBUG, "usbpass %s: isochronous IN endpoint %d streams, %u-byte packets, %u per URB",
                         p->busid, ep, (unsigned)pkt, (unsigned)s->npk);
    pass_iso_fill(p, s);
    return 1;
}
static void pass_iso_stop(UsbDev *d, int ep)   /* vCPU thread, lock held */
{
    UsbPass *p = pass_of(d);
    PassIso *s = ep > 0 ? pass_iso_find(p, ep) : NULL;
    if (s && s->on) pass_iso_halt(p, s);
}
static int pass_iso_take(UsbDev *d, int ep, uint8_t *buf, uint32_t max, uint32_t *len)   /* vCPU thread, lock held */
{
    UsbPass *p = pass_of(d);
    PassIso *s = ep > 0 ? pass_iso_find(p, ep) : NULL;
    if (!s || !s->on || !s->qcount) return 0;
    uint32_t n = s->qlen[s->qhead];
    if (n > max) { n = max; s->cut++; }
    memcpy(buf, s->qbuf + (size_t)s->qhead * s->pkt, n);
    s->qhead = (s->qhead + 1) % s->qn;
    s->qcount--;
    s->pk_out++;
    *len = n;
    return 1;
}
/* One packet from the server for stream s (len <= s->pkt, checked). */
static void pass_iso_push(UsbPass *p, PassIso *s, const uint8_t *data, uint32_t len)
{
    if (s->qcount >= s->qn) {
        s->drop_full++;
        log_limit(5, LOG_WARN, "USB device %s endpoint %d: the guest does not take isochronous packets fast enough; "
                  "%llu dropped so far", p->busid, s->ep, (unsigned long long)s->drop_full);
        return;
    }
    uint32_t at = (s->qhead + s->qcount) % s->qn;
    memcpy(s->qbuf + (size_t)at * s->pkt, data, len);
    s->qlen[at] = len;
    if (++s->qcount > s->qpeak) s->qpeak = s->qcount;
}

/* ---------------------------------------------------------------- UsbDev */
static int pass_submit(UsbDev *d, UsbXfer *x)   /* vCPU thread, lock held */
{
    UsbPass *p = pass_of(d);
    int i = p->state == PS_UP && !p->closing ? pass_slot(p) : -1;
    if (i < 0) return 0;
    PassUrb *q = &p->q[i];
    memset(q, 0, sizeof *q);
    q->state = PU_QUEUED;
    q->x = x;
    q->seq = pass_seq(p);
    p->n_urbs++;
    if (!x->in) p->b_out += x->len;
    if (p->ev) host_event_set(p->ev);
    return 1;
}
static void pass_cancel(UsbDev *d, UsbXfer *x)   /* vCPU thread, lock held */
{
    UsbPass *p = pass_of(d);
    for (int i = 0; i < USB_PASS_URBS; i++) {
        PassUrb *q = &p->q[i];
        if (q->state == PU_FREE || q->x != x) continue;
        if (q->state == PU_QUEUED && !q->sending) {   /* never left: done now */
            pass_done(p, i, USB_XS_CANCELLED, 0);
            xhci_async_done();
        } else if (!q->unlink) {
            q->unlink = 1;
            if (p->ev) host_event_set(p->ev);
        }
        return;
    }
}
/* Bus reset: the real device is reset by the server (hub-class
 * SET_FEATURE(PORT_RESET), docs/USB_PASSTHROUGH.md); not waited for. */
static void pass_reset(UsbDev *d)
{
    UsbPass *p = pass_of(d);
    d->config = 0;
    int i = p->state == PS_UP && !p->closing ? pass_slot(p) : -1;
    if (i < 0) return;
    PassUrb *q = &p->q[i];
    memset(q, 0, sizeof *q);
    static const uint8_t port_reset[8] = { 0x23, 3, 4, 0, 0, 0, 0, 0 };   /* RT_PORT, SET_FEATURE, PORT_RESET */
    memcpy(q->setup, port_reset, 8);
    q->state = PU_QUEUED;
    q->seq = pass_seq(p);
    if (p->ev) host_event_set(p->ev);
}
static int pass_control(UsbDev *d, const uint8_t *setup, uint8_t *data) { (void)d; (void)setup; (void)data; return -1; }

/* xHCI port speed from USB/IP's: 0 = no port can take it */
static uint8_t pass_xspeed(uint32_t s)
{
    switch (s) {
    case USBIP_SPEED_LOW: return 2;
    case USBIP_SPEED_FULL: return 1;
    case USBIP_SPEED_HIGH: return 3;
    case USBIP_SPEED_SUPER: case USBIP_SPEED_SUPER_PLUS: return 4;
    }
    return 0;
}
static void pass_init_dev(UsbPass *p)
{
    memset(&p->u, 0, sizeof p->u);
    p->u.name = p->busid;
    p->u.control = pass_control;
    p->u.reset = pass_reset;
    p->u.submit = pass_submit;
    p->u.cancel = pass_cancel;
    p->u.iso_start = pass_iso_start;
    p->u.iso_take = pass_iso_take;
    p->u.iso_stop = pass_iso_stop;
}

/* ---------------------------------------------------------------- threads */
/* The connection is over (any thread, lock held): the threads end, the
 * port shows a disconnect. */
static void pass_close(UsbPass *p, const char *why)
{
    if (!p->closing && why && !p->free_after) {
        snprintf(p->why, sizeof p->why, "%s", why);
        vlog(LOG_WARN, "USB device %s: %s; detached", p->busid, why);
    }
    ATOM_XCHG(&p->closing, 1);
    if (p->ev) host_event_set(p->ev);
    if (p->xport >= 0) { xhci_plug(&p->u, 0); p->xport = -1; }
}
/* The last thread out completes what is left and closes the socket. */
static void pass_thread_end(UsbPass *p)
{
    LOCK();
    pass_close(p, NULL);
    int last = --p->threads <= 0;
    if (last) {
        for (int i = 0; i < USB_PASS_URBS; i++) if (p->q[i].state != PU_FREE) pass_done(p, i, USB_XS_GONE, 0);
        for (int k = 0; k < PASS_ISO_EPS; k++) { p->iso[k].on = 0; p->iso[k].gen++; pass_iso_free(&p->iso[k]); }
        if (p->sock != -1) host_sock_close(p->sock);
        p->sock = -1;
        p->state = p->free_after ? PS_FREE : PS_DOWN;
        if (p->free_after) { p->free_after = 0; p->startup = 0; p->why[0] = 0; }
    }
    UNLOCK();
    if (last) xhci_async_done();
}

/* Read exactly n bytes; waits in 200 ms steps so a detach is noticed. */
typedef struct { UsbPass *p; } PassRd;
static int pass_read(void *ctx, void *buf, size_t n)
{
    UsbPass *p = ((PassRd *)ctx)->p;
    uint8_t *b = (uint8_t *)buf;
    while (n) {
        if (ATOM_LOAD(&p->closing)) return 0;
        int k = host_recv_wait(p->sock, b, n > 65536 ? 65536 : (int)n, 200);
        if (k == -1) continue;
        if (k <= 0) return 0;
        b += k; n -= (size_t)k;
    }
    return 1;
}

static void pass_rx(void *arg)
{
    UsbPass *p = (UsbPass *)arg;
    PassRd r = { p };
    int dev = (int)(p - pass);
    uint8_t h[USBIP_HDR];
    while (pass_read(&r, h, sizeof h) && usb_pass_reply(dev, h, pass_read, &r)) { }
    LOCK();
    pass_close(p, "the USB/IP server closed the connection");
    UNLOCK();
    pass_thread_end(p);
}

/* Next thing to send (lock held): an unlink first, else the oldest
 * queued URB. Fills h; *data and *dn: OUT data to follow. -1 = nothing. */
static int pass_next(UsbPass *p, uint8_t *h, const uint8_t **data, uint32_t *dn)
{
    int best = -1;
    *data = NULL; *dn = 0;
    for (int i = 0; i < USB_PASS_URBS; i++) {
        PassUrb *q = &p->q[i];
        if (q->state == PU_SENT && q->unlink == 1) {
            q->unlink = 2;
            q->unlink_seq = pass_seq(p);
            usbip_put_unlink(h, q->unlink_seq, p->devid, q->seq);
            return i;
        }
        if (q->state == PU_QUEUED && (best < 0 || (int32_t)(q->seq - p->q[best].seq) < 0)) best = i;
    }
    if (best < 0) return -1;
    PassUrb *q = &p->q[best];
    UsbXfer *x = q->x;
    if (q->iso) {                                  /* the descriptors follow the header; IN: no data */
        usbip_put_submit_iso(h, q->seq, p->devid, q->iso_ep, q->iso_npk, q->iso_pkt, q->iso_interval);
        *data = q->isod; *dn = q->iso_npk * USBIP_ISO_DESC;
    } else if (x) {
        usbip_put_submit(h, q->seq, p->devid, x->in, x->ep, x->len, x->interval, x->type == USB_XT_CONTROL ? x->setup : NULL);
        if (!x->in) { *data = x->buf; *dn = x->len; }
    } else usbip_put_submit(h, q->seq, p->devid, 0, 0, 0, 0, q->setup);
    q->state = PU_SENT;
    q->sending = 1;
    return best;
}

static void pass_tx(void *arg)
{
    UsbPass *p = (UsbPass *)arg;
    uint8_t h[USBIP_HDR];
    for (;;) {
        const uint8_t *data = NULL;
        uint32_t dn = 0;
        LOCK();
        int i = ATOM_LOAD(&p->closing) ? -2 : pass_next(p, h, &data, &dn);
        UNLOCK();
        if (i == -2) break;
        if (i < 0) { host_event_wait(p->ev, 200); continue; }
        int ok = host_send_all(p->sock, h, sizeof h) && (!dn || host_send_all(p->sock, data, dn));
        int woke = 0;
        LOCK();
        PassUrb *q = &p->q[i];
        if (q->sending) {
            q->sending = 0;
            int iso = q->iso;
            if (q->ret_early) { pass_done(p, i, q->ret_status, q->ret_actual); woke = 1; }
            if (iso && woke) pass_iso_fill(p, &p->iso[iso - 1]);
        }
        if (!ok) pass_close(p, "sending to the USB/IP server failed");
        UNLOCK();
        if (woke) xhci_async_done();
        if (!ok) break;
    }
    pass_thread_end(p);
}

/* The RET_SUBMIT r for isochronous URB i (receiver thread; called with
 * the lock held, returns with it released; 0 = protocol error). Data and
 * descriptors land in the receiver's own isorx first, every length
 * checked against what was asked for; the packets go into the stream's
 * queue under the lock, only while slot i still holds the same URB and
 * the stream the same generation (AUD-01/AUD-17). */
static int pass_iso_reply(UsbPass *p, int i, const UsbipRet *r, UsbipRead rd, void *ctx)
{
    PassUrb *q = &p->q[i];
    const uint32_t seq = q->seq, npk = q->iso_npk, pkt = q->iso_pkt, gen = q->iso_gen;
    const int si = q->iso;
    char err[160];
    const char *bad = NULL;
    if ((uint64_t)r->actual > (uint64_t)npk * pkt) bad = "the USB/IP server returned more isochronous data than was asked for";
    else if (r->npk != npk && !(r->npk == 0 && r->actual == 0)) bad = "the USB/IP server answered an isochronous transfer with another packet count";
    if (bad) {
        snprintf(err, sizeof err, "%s (seqnum %u, %u bytes, %u packets)", bad, (unsigned)seq, (unsigned)r->actual, (unsigned)r->npk);
        pass_close(p, err);
        UNLOCK();
        return 0;
    }
    UNLOCK();
    const uint32_t nd = r->npk ? npk : 0;          /* <= PASS_ISO_PKTS; actual <= npk * pkt <= PASS_ISO_URB_MAX */
    if (!rd(ctx, p->isorx, r->actual) || (nd && !rd(ctx, p->isorx + r->actual, (size_t)nd * USBIP_ISO_DESC))) {
        LOCK(); pass_close(p, "the USB/IP server closed the connection in the middle of a transfer"); UNLOCK();
        return 0;
    }
    /* the packets: packed in order, each at most pkt bytes, adding up to actual */
    uint32_t plen[PASS_ISO_PKTS];
    int32_t pst[PASS_ISO_PKTS];
    uint64_t sum = 0;
    int whole = pass_status(r->status), ok = nd != 0 && (whole == USB_XS_OK || whole == USB_XS_ERROR);
    for (uint32_t k = 0; k < nd; k++) {
        usbip_parse_iso_desc(p->isorx + r->actual + k * USBIP_ISO_DESC, &plen[k], &pst[k]);
        if (plen[k] > pkt) ok = 0;
        sum += plen[k];
    }
    int bad_lens = nd && sum != r->actual;
    LOCK();
    PassIso *s = &p->iso[si - 1];
    if (q->state == PU_SENT && q->seq == seq && q->iso == si) {
        if (s->on && s->gen == gen) {
            if (!ok || bad_lens) {
                if (whole == USB_XS_CANCELLED || whole == USB_XS_GONE) s->urb_err++;
                else { s->drop_bad += npk; s->pk_in += npk; }
            } else {
                uint32_t off = 0;
                for (uint32_t k = 0; k < nd; k++) {
                    s->pk_in++;
                    if (pst[k] != 0 && pst[k] != -USBIP_EREMOTEIO) s->drop_err++;
                    else pass_iso_push(p, s, p->isorx + off, plen[k]);
                    off += plen[k];
                }
            }
        }
        if (q->sending) { q->ret_early = 1; q->ret_status = USB_XS_OK; q->ret_actual = 0; }
        else memset(q, 0, sizeof *q);
        pass_iso_fill(p, s);
    }
    if (pass_log()) vlog(LOG_DEBUG, "usbpass %s: iso seq %u status %d actual %u", p->busid, (unsigned)seq, (int)r->status,
                         (unsigned)r->actual);
    UNLOCK();
    xhci_async_run();                              /* into the guest from here: no wait for a vCPU */
    return 1;
}

/* One reply from the server (the receiver thread; the fuzz target). */
int usb_pass_reply(int dev, const uint8_t *h, UsbipRead rd, void *ctx)
{
    UsbPass *p = &pass[dev];
    UsbipRet r;
    char err[120];
    const uint64_t t_ans = host_ns();              /* the answer's header is here (statistics) */
    if (!usbip_parse_ret(h, &r, err, sizeof err)) {
        LOCK(); pass_close(p, err); UNLOCK();
        return 0;
    }
    LOCK();
    if (r.cmd == USBIP_RET_UNLINK) {
        int woke = 0;
        for (int i = 0; i < USB_PASS_URBS; i++) {
            PassUrb *q = &p->q[i];
            if (q->state != PU_SENT || q->unlink != 2 || q->unlink_seq != r.seq) continue;
            if (r.status == 0) q->unlink = 3;     /* it had completed: its RET_SUBMIT comes or came */
            else if (q->sending) { q->ret_early = 1; q->ret_status = USB_XS_CANCELLED; q->ret_actual = 0; }
            else { pass_done(p, i, USB_XS_CANCELLED, 0); woke = 1; }
            break;
        }
        UNLOCK();
        if (woke) xhci_async_done();
        return 1;                                  /* an unknown unlink: nothing follows it, ignored */
    }
    int i = -1;
    for (int k = 0; k < USB_PASS_URBS && i < 0; k++) if (p->q[k].state == PU_SENT && p->q[k].seq == r.seq) i = k;
    if (i >= 0 && p->q[i].iso) return pass_iso_reply(p, i, &r, rd, ctx);   /* unlocks */
    const char *bad = NULL;
    UsbXfer *x = NULL;
    int data = 0;
    if (i < 0) bad = "the USB/IP server answered a transfer that was not sent";
    else {
        x = p->q[i].x;
        uint32_t max = x ? x->len : 0;
        if (r.actual > max) bad = "the USB/IP server returned more data than was asked for";
        else data = x && x->in && r.actual;
    }
    if (bad) {
        snprintf(err, sizeof err, "%s (seqnum %u, %u bytes)", bad, (unsigned)r.seq, (unsigned)r.actual);
        pass_close(p, err);
        UNLOCK();
        return 0;
    }
    UNLOCK();
    /* AUD-01: the URB can complete while its data is still coming (the
     * sender finishes it when a reply came early, as a hostile server can
     * arrange with a second reply), and the xHCI frees x->buf once done
     * is set. So the data goes into the receiver's own buffer, and into
     * x->buf in pieces under the lock, only while slot i still holds the
     * same transfer, not yet done (pass_same()). The rest of a reply
     * whose transfer is gone is read and dropped, to stay in step. */
    /* The last piece (all of a reply up to PASS_RXB, as a webcam's bulk
     * reads are) is copied in the same locked step that completes the
     * transfer: one lock round per reply. */
    uint32_t off = 0, k = 0;
    for (; data && off < r.actual; off += k) {
        k = r.actual - off < PASS_RXB ? r.actual - off : PASS_RXB;
        if (!rd(ctx, p->rxb, k)) {
            LOCK(); pass_close(p, "the USB/IP server closed the connection in the middle of a transfer"); UNLOCK();
            return 0;
        }
        if (off + k >= r.actual) break;            /* the last piece: below, with the completion */
        LOCK();
        if (pass_same(p, i, r.seq, x)) memcpy(x->buf + off, p->rxb, k);
        UNLOCK();
    }
    int st = pass_status(r.status);
    LOCK();
    PassUrb *q = &p->q[i];
    int woke = 0;
    if (!pass_same(p, i, r.seq, x)) {
        /* AUD-17: finished meanwhile, maybe its slot taken by another
         * transfer: this reply is stale and completes nothing. */
    } else {
        if (data && k) memcpy(x->buf + off, p->rxb, k);   /* off + k == r.actual <= x->len */
        if (x) x->t_ans = t_ans;
        if (q->sending) { q->ret_early = 1; q->ret_status = st; q->ret_actual = r.actual; }
        else { pass_done(p, i, st, r.actual); woke = 1; }
    }
    if (pass_log()) vlog(LOG_DEBUG, "usbpass %s: seq %u status %d actual %u", p->busid, (unsigned)r.seq, (int)r.status, (unsigned)r.actual);
    UNLOCK();
    if (woke) xhci_async_run();                    /* into the guest from here: no wait for a vCPU */
    return 1;
}

/* ---------------------------------------------------------------- attach */
/* Import p's device and plug it in (no lock held: the import blocks).
 * The caller made p PS_ATTACHING. On failure p is still PS_ATTACHING if
 * nothing runs (the caller sets its state), or PS_UP with a thread that
 * cleans up when it ends (pass_thread_end(); AUD-17: never both). */
static int pass_connect(UsbPass *p, char *err, size_t errn)
{
    UsbipDev d;
    intptr_t s = usbip_import(p->ip, p->port, p->busid, &d, err, errn);
    if (s == -1) return 0;
    uint8_t xs = pass_xspeed(d.speed);
    if (!xs) {
        snprintf(err, errn, "%s is a %s-speed device, which the xHCI cannot take", p->busid, usbip_speed_name(d.speed));
        host_sock_close(s);
        return 0;
    }
    LOCK();
    p->info = d;
    p->devid = d.busnum << 16 | (d.devnum & 0xFFFF);
    p->seq = 0;
    memset(p->q, 0, sizeof p->q);
    p->n_urbs = p->b_in = p->b_out = p->n_err = 0;
    memset(p->n_why, 0, sizeof p->n_why);
    for (int k = 0; k < PASS_ISO_EPS; k++) { pass_iso_free(&p->iso[k]); memset(&p->iso[k], 0, sizeof p->iso[k]); }
    pass_init_dev(p);
    p->u.speed = xs;
    p->sock = s;
    ATOM_XCHG(&p->closing, 0);
    p->free_after = 0;
    p->xport = xhci_plug(&p->u, 1);
    if (p->xport < 0) {
        p->sock = -1;
        UNLOCK();
        host_sock_close(s);
        snprintf(err, errn, "%s: no free %s port (the xHCI has two USB 2 ports and four USB 3 ports for host devices)",
                 p->busid, xs == 4 ? "USB 3" : "USB 2");
        return 0;
    }
    p->state = PS_UP;
    p->threads = 2;
    p->why[0] = 0;
    UNLOCK();
    if (!p->ev) p->ev = host_event_new();
    int rx = p->ev && host_thread(pass_rx, p);
    if (!rx) {
        LOCK();
        p->threads = 0;
        pass_close(p, NULL);
        host_sock_close(p->sock);
        p->sock = -1;
        p->state = PS_ATTACHING;   /* nothing runs: the caller's again */
        UNLOCK();
        snprintf(err, errn, "%s: cannot start a thread", p->busid);
        return 0;
    }
    if (!host_thread(pass_tx, p)) {
        LOCK();
        if (!p->startup) p->free_after = 1;   /* a run-time attach is forgotten when it ends */
        pass_close(p, "cannot start a thread");
        UNLOCK();
        pass_thread_end(p);        /* the sender's share; the last thread out cleans up */
        snprintf(err, errn, "%s: cannot start a thread", p->busid);
        return 0;
    }
    return 1;
}

static void pass_describe(const UsbipDev *d, char *o, size_t n)
{
    snprintf(o, n, "%04x:%04x %s speed, class %02x", d->vid, d->pid, usbip_speed_name(d->speed), d->cls);
}

void usb_pass_register(void)
{
    for (int k = 0; k < USB_PASS_MAX; k++) {
        UsbPass *p = &pass[k];
        LOCK();
        int mine = p->state == PS_DOWN && p->startup;
        if (mine) p->state = PS_ATTACHING;
        UNLOCK();
        if (!mine) continue;
        char err[300], ds[80];
        if (!pass_connect(p, err, sizeof err)) {
            LOCK();
            if (p->state == PS_ATTACHING) p->state = PS_DOWN;
            snprintf(p->why, sizeof p->why, "%s", err);
            UNLOCK();
            vlog(LOG_WARN, "-usbdev %s: %s; going on without it (usb attach %s on the control port tries again)",
                 p->busid, err, p->busid);
            continue;
        }
        pass_describe(&p->info, ds, sizeof ds);
        vlog(LOG_NOTE, "USB device %s (%s) attached from the USB/IP server", p->busid, ds);
    }
}

int usb_pass_attached(void)
{
    int n = 0;
    LOCK();
    for (int k = 0; k < USB_PASS_MAX; k++) n += pass[k].state == PS_UP;
    UNLOCK();
    return n;
}
int usb_pass_active(void)
{
    for (int k = 0; k < USB_PASS_MAX; k++) if (pass[k].state == PS_UP) return 1;   /* a racy read is fine: a hint */
    return 0;
}

void usb_pass_stat(char *o, size_t n)
{
    size_t k = 0;
    o[0] = 0;
    LOCK();
    for (int i = 0; i < USB_PASS_MAX && k < n; i++) {
        UsbPass *p = &pass[i];
        if (p->state == PS_FREE) continue;
        int w;
        if (p->state == PS_UP) {
            char ds[80];
            pass_describe(&p->info, ds, sizeof ds);
            int inflight = 0;
            for (int j = 0; j < USB_PASS_URBS; j++) inflight += p->q[j].state != PU_FREE;
            w = snprintf(o + k, n - k, "usb device %s: %s, %s, from %u.%u.%u.%u:%u; %llu transfers (%d now), "
                         "%.1f MB in, %.1f MB out, %llu failed (%llu stalled, %llu cancelled by the guest or vslop, "
                         "%llu device gone, %llu other errors)\n",
                         p->busid, ds, p->closing ? "detaching" : "attached",
                         (unsigned)(p->ip >> 24), (unsigned)(p->ip >> 16 & 255), (unsigned)(p->ip >> 8 & 255), (unsigned)(p->ip & 255),
                         (unsigned)p->port, (unsigned long long)p->n_urbs, inflight, (double)p->b_in / 1048576.0,
                         (double)p->b_out / 1048576.0, (unsigned long long)p->n_err, (unsigned long long)p->n_why[USB_XS_STALL],
                         (unsigned long long)p->n_why[USB_XS_CANCELLED], (unsigned long long)p->n_why[USB_XS_GONE],
                         (unsigned long long)p->n_why[USB_XS_ERROR]);
        } else if (p->state == PS_ATTACHING)
            w = snprintf(o + k, n - k, "usb device %s: attaching (importing from %u.%u.%u.%u:%u)\n", p->busid,
                         (unsigned)(p->ip >> 24), (unsigned)(p->ip >> 16 & 255), (unsigned)(p->ip >> 8 & 255), (unsigned)(p->ip & 255),
                         (unsigned)p->port);
        else
            w = snprintf(o + k, n - k, "usb device %s: not attached%s%s\n", p->busid, p->why[0] || !g_usb ? ": " : "",
                         p->why[0] ? p->why : !g_usb ? "no USB controller (-profile secure)" : "");
        if (w < 0) break;
        k += (size_t)w;
        for (int j = 0; j < PASS_ISO_EPS && p->state == PS_UP && k < n; j++) {
            const PassIso *s = &p->iso[j];
            if (!s->ep) continue;
            w = snprintf(o + k, n - k, "usb device %s iso in ep %d: %s, %u-byte packets; from the server %llu packets "
                         "(%llu URBs), to the guest %llu; dropped: %llu guest too slow (queue full), %llu server errors, "
                         "%llu bad replies; %llu cut to the TD, %llu URBs failed, %llu flushed at stop; queue %u/%u, peak %u\n",
                         p->busid, s->ep, s->on ? "streaming" : "stopped", (unsigned)s->pkt, (unsigned long long)s->pk_in,
                         (unsigned long long)s->urbs, (unsigned long long)s->pk_out, (unsigned long long)s->drop_full,
                         (unsigned long long)s->drop_err, (unsigned long long)s->drop_bad, (unsigned long long)s->cut,
                         (unsigned long long)s->urb_err, (unsigned long long)s->flushed, (unsigned)s->qcount, (unsigned)s->qn,
                         (unsigned)s->qpeak);
            if (w < 0) break;
            k += (size_t)w;
        }
        if (p->state == PS_UP && k < n) {          /* the xHCI's view: per IN endpoint, where the time goes */
            xhci_async_stat(&p->u, p->busid, o + k, n - k);
            k += strlen(o + k);
        }
    }
    UNLOCK();
    if (k >= n && n) o[n - 1] = 0;
}

/* ---------------------------------------------------------------- control port */
int usb_pass_list(uint32_t ip, uint16_t port, char *out, size_t outn)
{
    UsbipDev *d = (UsbipDev *)calloc(USBIP_MAX_DEVS, sizeof *d);
    char err[300];
    if (!d) { snprintf(out, outn, "out of memory"); return 0; }
    int n = usbip_devlist(ip, port, d, USBIP_MAX_DEVS, err, sizeof err);
    if (n < 0) { snprintf(out, outn, "%s", err); free(d); return 0; }
    size_t k = (size_t)snprintf(out, outn, "%d device%s shared by %u.%u.%u.%u:%u\n", n, n == 1 ? "" : "s",
                                (unsigned)(ip >> 24), (unsigned)(ip >> 16 & 255), (unsigned)(ip >> 8 & 255), (unsigned)(ip & 255), (unsigned)port);
    for (int i = 0; i < n && k < outn; i++) {
        char ds[80], ifs[3 * USBIP_MAX_IFS + 1] = "";
        pass_describe(&d[i], ds, sizeof ds);
        for (unsigned j = 0; j < d[i].nifs && j < USBIP_MAX_IFS; j++)
            snprintf(ifs + 3 * j, sizeof ifs - 3 * j, "%s%02x", j ? "," : "", d[i].if_cls[j]);
        const char *here = "";
        LOCK();
        for (int j = 0; j < USB_PASS_MAX; j++)
            if (pass[j].state == PS_UP && !strcmp(pass[j].busid, d[i].busid) && pass[j].ip == ip && pass[j].port == port) here = ", attached here";
        UNLOCK();
        int w = snprintf(out + k, outn - k, "%s %s, interfaces %s%s\n", d[i].busid, ds, *ifs ? ifs : "-", here);
        if (w < 0) break;
        k += (size_t)w;
    }
    free(d);
    return 1;
}

int usb_pass_devs(uint32_t ip, uint16_t port, int here_only, UsbipDev *out, int *here, int max, char *err, size_t errn)
{
    int n = here_only ? 0 : usbip_devlist(ip, port, out, max, err, errn);
    if (n < 0) return -1;
    for (int i = 0; i < n; i++) here[i] = 0;
    LOCK();
    for (int k = 0; k < USB_PASS_MAX; k++) {
        const UsbPass *p = &pass[k];
        if (p->state != PS_UP || p->ip != ip || p->port != port) continue;
        int i = 0;
        while (i < n && strcmp(out[i].busid, p->busid)) i++;
        if (i == max) continue;
        if (i == n) out[n++] = p->info;
        here[i] = 1;
    }
    UNLOCK();
    return n;
}

int usb_pass_attach(const char *busid, uint32_t ip, uint16_t port, char *msg, size_t n)
{
    if (!g_usb) { snprintf(msg, n, "this machine has no USB controller (start it with -usb or -usbdev)"); return 0; }
    if (!usbip_busid_ok(busid)) { snprintf(msg, n, "\"%s\" is not a USB bus ID (like 1-4)", busid); return 0; }
    UsbPass *p = NULL;
    LOCK();
    for (int k = 0; k < USB_PASS_MAX && !p; k++)
        if (pass[k].state != PS_FREE && !strcmp(pass[k].busid, busid)) p = &pass[k];
    if (p && p->state == PS_UP) { UNLOCK(); snprintf(msg, n, "%s is attached already", busid); return 0; }
    if (p && p->state == PS_ATTACHING) { UNLOCK(); snprintf(msg, n, "%s is being attached already", busid); return 0; }
    if (!p) for (int k = 0; k < USB_PASS_MAX && !p; k++) if (pass[k].state == PS_FREE) p = &pass[k];
    if (!p) { UNLOCK(); snprintf(msg, n, "%d USB devices at most: detach one first", USB_PASS_MAX); return 0; }
    if (p->state == PS_FREE) { snprintf(p->busid, sizeof p->busid, "%s", busid); p->startup = 0; }
    p->state = PS_ATTACHING;       /* ours while the import runs */
    p->threads = 0;
    p->ip = ip; p->port = port;
    UNLOCK();
    char err[300];
    if (!pass_connect(p, err, sizeof err)) {
        LOCK();
        if (p->state == PS_ATTACHING) {   /* else a thread of it still runs and cleans up */
            p->state = p->startup ? PS_DOWN : PS_FREE;
            snprintf(p->why, sizeof p->why, "%s", err);
        }
        UNLOCK();
        snprintf(msg, n, "%s", err);
        return 0;
    }
    char ds[80];
    pass_describe(&p->info, ds, sizeof ds);
    snprintf(msg, n, "attached %s (%s) on xHCI port %d", busid, ds, p->xport + 1);
    return 1;
}

int usb_pass_detach(const char *busid, char *msg, size_t n)
{
    LOCK();
    for (int k = 0; k < USB_PASS_MAX; k++) {
        UsbPass *p = &pass[k];
        if (p->state == PS_FREE || strcmp(p->busid, busid)) continue;
        if (p->state == PS_UP && p->threads > 0) {
            p->free_after = 1;
            pass_close(p, NULL);
            UNLOCK();
            snprintf(msg, n, "detached %s (it goes back to the host)", busid);
            return 1;
        }
        if (p->state == PS_DOWN) {
            p->state = PS_FREE; p->startup = 0; p->why[0] = 0;
            UNLOCK();
            snprintf(msg, n, "%s was not attached; forgotten", busid);
            return 1;
        }
        if (p->state == PS_ATTACHING) {
            UNLOCK();
            snprintf(msg, n, "%s is being attached; try again when that is done", busid);
            return 0;
        }
        break;
    }
    UNLOCK();
    snprintf(msg, n, "%s is not attached", busid);
    return 0;
}

/* ---------------------------------------------------------------- fuzzing */
int usb_pass_fake_take(int dev)
{
    uint8_t h[USBIP_HDR];
    const uint8_t *data;
    uint32_t dn;
    LOCK();
    int i = pass_next(&pass[dev], h, &data, &dn);
    UNLOCK();
    return i;
}
void usb_pass_fake_sent(int dev, int i)   /* what pass_tx() does after the send */
{
    UsbPass *p = &pass[dev];
    LOCK();
    PassUrb *q = &p->q[i];
    if (q->sending) {
        q->sending = 0;
        if (q->ret_early) pass_done(p, i, q->ret_status, q->ret_actual);
    }
    UNLOCK();
}
uint32_t usb_pass_fake_seq(int dev, int i)
{
    LOCK();
    uint32_t seq = pass[dev].q[i].state != PU_FREE ? pass[dev].q[i].seq : 0;
    UNLOCK();
    return seq;
}
void usb_pass_fake_send(int dev)
{
    for (int i; (i = usb_pass_fake_take(dev)) >= 0; ) usb_pass_fake_sent(dev, i);
}
UsbDev *usb_pass_fake_up(int dev, int speed)
{
    UsbPass *p = &pass[dev];
    LOCK();
    memset(p, 0, sizeof *p);
    snprintf(p->busid, sizeof p->busid, "9-%d", dev + 1);
    pass_init_dev(p);
    p->u.speed = pass_xspeed((uint32_t)speed) ? pass_xspeed((uint32_t)speed) : 3;
    p->sock = -1;
    p->state = PS_UP;
    p->xport = xhci_plug(&p->u, 1);
    UNLOCK();
    return &p->u;
}
