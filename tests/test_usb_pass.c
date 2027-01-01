// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_usb_pass.c - host USB devices over USB/IP (src/dev/usb_pass.c,
 * src/net/usbip.c, the xHCI's asynchronous path in src/dev/dev_xhci.c) on
 * the stub machine, with real sockets and threads and tests/usbip_fake.py
 * as the server. The test plays an xHCI driver: rings in guest memory,
 * doorbells, events. No hypervisor. Run by tests/test_usb_pass.sh:
 *
 *   test_usb_pass PORT LOG FAULT:PORT...
 *   test_usb_pass race
 *
 * PORT: a fake server without faults (its --log is LOG); each FAULT:PORT
 * one with --fault FAULT (bigreply, badseq, dropmid, garbage, badversion,
 * dribble, slowimport) or "close:PORT" (--close-after 2).
 * "race": the receiver/sender races of AUD-01 and AUD-17 played out step
 * by step on a device with no connection (usb_pass_fake_*()); under ASan
 * a write into a freed transfer buffer stops it. Then hostile isochronous
 * replies and their races (iso_reply_test()). With a server, also a fake
 * UVC camera's isochronous IN stream through the xHCI's Isoch TDs
 * (iso_test()).
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <time.h>
static pthread_mutex_t g_mtx;
#define STUB_OWN_LOCK
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
#define STUB_REAL_SOCKETS
#define STUB_REAL_TIME         /* host_ns() from the receiver threads too (the statistics) */
#include "control_stub.h"
#include "dev/usb_pass.h"
#include "core/vslop_snap_dev.h"

#define XHCI_DB 0x2000
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static void wr(uint32_t off, uint32_t v) { LOCK(); xhci_wr32(off, v); UNLOCK(); }
static void sleep_ms(int ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L }; nanosleep(&t, NULL); }
static void poll1(void) { LOCK(); xhci_poll(); UNLOCK(); }

/* guest memory layout (2 MB) */
#define ERST    0x100000ull
#define EVRING  0x101000ull      /* 256 events */
#define DCBAA   0x103000ull
#define CMDRING 0x104000ull
#define INCTX   0x105000ull
#define OUTCTX  0x106000ull      /* + 0x400 per slot */
#define RINGS   0x110000ull      /* + 0x100 per (slot, dci): 16 TRBs */
#define BUF     0x180000ull      /* 64 KB of data buffers */

typedef struct { uint64_t base; int idx, cyc; } Ring;
static Ring cmdr, trr[9][32];
static int ev_idx, ev_cyc = 1;

static void put_trb(uint64_t a, uint64_t param, uint32_t status, uint32_t ctrl)
{
    uint8_t t[16];
    memcpy(t, &param, 8); memcpy(t + 8, &status, 4); memcpy(t + 12, &ctrl, 4);
    gpa_write(a, t, 16);
}
static uint64_t ring_put(Ring *r, uint64_t param, uint32_t status, uint32_t ctrl)
{
    if (r->idx == 15) {                                    /* Link back, toggle cycle */
        put_trb(r->base + 16 * 15, r->base, 0, 6u << 10 | 2u | (uint32_t)r->cyc);
        r->idx = 0; r->cyc ^= 1;
    }
    uint64_t at = r->base + 16ull * (unsigned)r->idx++;
    put_trb(at, param, status, ctrl | (uint32_t)r->cyc);
    return at;
}

typedef struct { uint64_t param; uint32_t status, ctrl; } Ev;
/* The next event (polling the xHCI, unless ev_nopoll: then only what
 * the receiver thread completed itself), 0 = none within ms. */
static int ev_nopoll;
static int next_ev(Ev *e, int ms)
{
    for (int t = 0; t <= ms; t++) {
        if (!ev_nopoll) poll1();
        uint8_t b[16];
        LOCK();                                            /* the receiver thread may write events now (TSan) */
        gpa_read(EVRING + 16ull * (unsigned)ev_idx, b, 16);
        UNLOCK();
        uint32_t ctrl;
        memcpy(&ctrl, b + 12, 4);
        if ((int)(ctrl & 1) == ev_cyc) {
            memcpy(&e->param, b, 8); memcpy(&e->status, b + 8, 4); e->ctrl = ctrl;
            if (++ev_idx == 256) { ev_idx = 0; ev_cyc ^= 1; }
            uint64_t d = EVRING + 16ull * (unsigned)ev_idx;
            wr(XHCI_RT + 0x20 + 0x18, (uint32_t)d | 8);
            wr(XHCI_RT + 0x20 + 0x1C, 0);
            return 1;
        }
        sleep_ms(1);
    }
    return 0;
}
static int ev_type(const Ev *e) { return (int)((e->ctrl >> 10) & 0x3F); }
static int ev_cc(const Ev *e) { return (int)(e->status >> 24); }
/* The next event of type `type` (others are skipped, port changes noted). */
static int port_changes;
static int wait_ev(int type, Ev *e, int ms)
{
    for (int i = 0; i < 64; i++) {
        if (!next_ev(e, ms)) return 0;
        if (ev_type(e) == type) return 1;
        if (ev_type(e) == 34) port_changes++;
    }
    return 0;
}

static int cmd(int type, uint64_t param, int slot, int dci, Ev *e)
{
    ring_put(&cmdr, param, 0, (uint32_t)type << 10 | (uint32_t)slot << 24 | (uint32_t)dci << 16);
    wr(XHCI_DB, 0);
    return wait_ev(33, e, 3000) ? ev_cc(e) : -1;
}

static void controller_start(void)
{
    LOCK(); xhci.pci->cfg[0x04] |= 6; UNLOCK();
    wr(XHCI_OP + 0x00, 2);                                 /* HCRST */
    uint8_t e[16] = { 0 };
    uint32_t lo = (uint32_t)EVRING, sz = 256;
    memcpy(e, &lo, 4); memcpy(e + 8, &sz, 4);
    gpa_write(ERST, e, 16);
    wr(XHCI_RT + 0x20 + 0x08, 1);
    wr(XHCI_RT + 0x20 + 0x10, (uint32_t)ERST); wr(XHCI_RT + 0x20 + 0x14, 0);
    wr(XHCI_RT + 0x20 + 0x18, (uint32_t)EVRING); wr(XHCI_RT + 0x20 + 0x1C, 0);
    wr(XHCI_OP + 0x30, (uint32_t)DCBAA); wr(XHCI_OP + 0x34, 0);
    cmdr.base = CMDRING; cmdr.idx = 0; cmdr.cyc = 1;
    wr(XHCI_OP + 0x18, (uint32_t)CMDRING | 1); wr(XHCI_OP + 0x1C, 0);
    wr(XHCI_OP + 0x00, 1);                                 /* run */
}

static void ctx_put(uint64_t a, int idx, int dw, uint32_t v) { gpa_write(a + 32ull * (unsigned)idx + 4u * (unsigned)dw, &v, 4); }
static uint32_t ctx_get(uint64_t a, int idx, int dw) { uint32_t v = 0; gpa_read(a + 32ull * (unsigned)idx + 4u * (unsigned)dw, &v, 4); return v; }

/* Port p (0-based) reset (USB 2) and a slot addressed for it. Returns the slot. */
static int bring_up(int p, int mps0)
{
    Ev e;
    if (p < 4) {
        wr(XHCI_OP + 0x400 + 0x10 * (unsigned)p, 1u << 9 | 0x10);   /* PR */
        CHECK(xhci.portsc[p] & 2, "port %d enabled after reset", p + 1);
    } else CHECK(xhci.portsc[p] & 2, "USB 3 port %d enabled at once", p + 1);
    int cc = cmd(9, 0, 0, 0, &e);
    int slot = (int)(e.ctrl >> 24);
    CHECK(cc == 1 && slot >= 1 && slot <= 8, "Enable Slot: cc %d slot %d", cc, slot);
    uint64_t out = OUTCTX + 0x400ull * (unsigned)slot;
    uint8_t z[0x400] = { 0 };
    gpa_write(out, z, sizeof z);
    gpa_write(INCTX, z, sizeof z);
    uint64_t a = out;
    gpa_write(DCBAA + 8ull * (unsigned)slot, &a, 8);
    uint32_t speed = (xhci.portsc[p] >> 10) & 15;
    ctx_put(INCTX, 0, 1, 3);                               /* add slot, EP0 */
    ctx_put(INCTX, 1, 0, speed << 20 | 1u << 27);
    ctx_put(INCTX, 1, 1, (uint32_t)(p + 1) << 16);
    Ring *r = &trr[slot][1];
    r->base = RINGS + 0x100ull * (unsigned)(slot * 32 + 1); r->idx = 0; r->cyc = 1;
    uint8_t zr[0x100] = { 0 };
    gpa_write(r->base, zr, sizeof zr);
    ctx_put(INCTX, 2, 1, 4u << 3 | 3u << 1 | (uint32_t)mps0 << 16);
    ctx_put(INCTX, 2, 2, (uint32_t)r->base | 1);
    cc = cmd(11, INCTX, slot, 0, &e);
    CHECK(cc == 1, "Address Device: cc %d", cc);
    return slot;
}

/* A control transfer; data at BUF. Returns the completion code (-1 none);
 * *got: bytes moved (IN). */
static int ctl(int slot, uint8_t rt, uint8_t req, uint16_t val, uint16_t idx, uint16_t len, uint32_t *got)
{
    uint8_t s[8] = { rt, req, (uint8_t)val, (uint8_t)(val >> 8), (uint8_t)idx, (uint8_t)(idx >> 8), (uint8_t)len, (uint8_t)(len >> 8) };
    uint64_t sp;
    memcpy(&sp, s, 8);
    int in = rt & 0x80;
    Ring *r = &trr[slot][1];
    ring_put(r, sp, 8, 2u << 10 | 1u << 6 | (uint32_t)(len ? (in ? 3 : 2) : 0) << 16);
    if (len) ring_put(r, BUF, len, 3u << 10 | 1u << 2 | (in ? 1u << 16 : 0));
    ring_put(r, 0, 0, 4u << 10 | 1u << 5 | (len && in ? 0 : 1u << 16));
    wr(XHCI_DB + 4u * (unsigned)slot, 1);
    Ev e;
    uint32_t left = 0;
    int cc = -1;
    for (int i = 0; i < 4; i++) {                          /* a short Data stage reports first, then Status */
        if (!wait_ev(32, &e, 3000)) return -1;
        cc = ev_cc(&e);
        if (cc == 13) { left = e.status & 0xFFFFFF; continue; }
        break;
    }
    if (got) *got = len - left;
    return cc;
}

/* Configure endpoints: (dci, type, mps) triples. */
static void configure(int slot, const int *eps, int n)
{
    uint8_t z[0x400] = { 0 };
    gpa_write(INCTX, z, sizeof z);
    uint32_t add = 1, maxdci = 1;
    for (int i = 0; i < n; i++) {
        int dci = eps[3 * i], type = eps[3 * i + 1], mps = eps[3 * i + 2];
        add |= 1u << dci;
        if ((uint32_t)dci > maxdci) maxdci = (uint32_t)dci;
        Ring *r = &trr[slot][dci];
        r->base = RINGS + 0x100ull * (unsigned)(slot * 32 + dci); r->idx = 0; r->cyc = 1;
        uint8_t zr[0x100] = { 0 };
        gpa_write(r->base, zr, sizeof zr);
        ctx_put(INCTX, dci + 1, 0, 4u << 16);
        ctx_put(INCTX, dci + 1, 1, (uint32_t)type << 3 | 3u << 1 | (uint32_t)mps << 16);
        ctx_put(INCTX, dci + 1, 2, (uint32_t)r->base | 1);
    }
    ctx_put(INCTX, 0, 1, add);
    ctx_put(INCTX, 1, 0, maxdci << 27);
    Ev e;
    int cc = cmd(12, INCTX, slot, 0, &e);
    CHECK(cc == 1, "Configure Endpoint: cc %d", cc);
}

/* A bulk/interrupt TD of len bytes at buf on (slot, dci); waits ms for its
 * event (0: do not wait). Returns cc; *got bytes moved. */
static int xfer(int slot, int dci, uint64_t buf, uint32_t len, int ms, uint32_t *got)
{
    ring_put(&trr[slot][dci], buf, len, 1u << 10 | 1u << 5 | 1u << 2);
    wr(XHCI_DB + 4u * (unsigned)slot, (uint32_t)dci);
    if (!ms) return 0;
    Ev e;
    if (!wait_ev(32, &e, ms)) return -1;
    if (got) *got = len - (e.status & 0xFFFFFF);
    return ev_cc(&e);
}

/* ---- mass storage: one SCSI command over bulk-only transport */
static uint32_t tagn = 1;
static int scsi(int slot, const uint8_t *cb, int cbn, uint32_t dlen, int din, uint64_t dbuf, uint32_t *got)
{
    uint8_t cbw[31] = { 'U', 'S', 'B', 'C' };
    uint32_t tag = tagn++;
    memcpy(cbw + 4, &tag, 4); memcpy(cbw + 8, &dlen, 4);
    cbw[12] = din ? 0x80 : 0; cbw[14] = (uint8_t)cbn;
    memcpy(cbw + 15, cb, (size_t)cbn);
    gpa_write(BUF + 0xF000, cbw, 31);
    int cc = xfer(slot, 4, BUF + 0xF000, 31, 3000, NULL);
    if (cc != 1) return -10 - cc;
    if (dlen) {
        cc = xfer(slot, din ? 3 : 4, dbuf, dlen, 3000, got);
        if (cc != 1 && cc != 13) return -100 - cc;
    }
    uint8_t csw[13] = { 0 };
    cc = xfer(slot, 3, BUF + 0xF100, 13, 3000, NULL);
    if (cc != 1) return -200 - cc;
    gpa_read(BUF + 0xF100, csw, 13);
    if (memcmp(csw, "USBS", 4) || memcmp(csw + 4, &tag, 4)) return -300;
    return csw[12];
}

static int log_has(const char *path, const char *what)
{
    FILE *f = fopen(path, "r");
    char line[256];
    int hit = 0;
    while (f && fgets(line, sizeof line, f)) if (strstr(line, what)) hit = 1;
    if (f) fclose(f);
    return hit;
}

static int log_count(const char *path, const char *what)
{
    FILE *f = fopen(path, "r");
    char line[256];
    int n = 0;
    while (f && fgets(line, sizeof line, f)) n += strstr(line, what) != NULL;
    if (f) fclose(f);
    return n;
}

/* ---- bulk IN pipelining (dev_xhci.c XHCI_PIPE): the guest's queued bulk
 * IN TDs all reach the server before the first completes (a webcam over
 * bulk loses data while no read is pending), complete in ring order, and
 * an error on the oldest halts the endpoint with nothing behind it run.
 * The loopback's bulk IN waits for data (pending at the server). */
#define PIPE_N 3
#define PIPE_LEN 1000u
static int pipe_wait_submits(const char *logf, int want)
{
    int n = 0;
    for (int i = 0; i < 300 && (n = log_count(logf, "submit 1-2 ep 2 in")) < want; i++) { poll1(); sleep_ms(10); }
    return n;
}
static void pipe_queue(int slot, uint64_t buf, uint64_t *td)
{
    for (int k = 0; k < PIPE_N; k++)
        td[k] = ring_put(&trr[slot][5], buf + 0x400ull * (unsigned)k, PIPE_LEN, 1u << 10 | 1u << 5 | 1u << 2);
    wr(XHCI_DB + 4u * (unsigned)slot, 5);
}
/* Bulk OUT of n bytes, not waited for: its TRB (its event comes among
 * the IN TDs' events; pipe_ev() sets it aside). */
static uint64_t pipe_out_td;
static int pipe_out_cc;
static void pipe_out(int slot, const uint8_t *d, uint32_t n)
{
    gpa_write(BUF + 0x2000, d, n);
    pipe_out_td = trr[slot][2].base + 16ull * (unsigned)trr[slot][2].idx;
    if (trr[slot][2].idx == 15) pipe_out_td = trr[slot][2].base;   /* ring_put() links back first */
    pipe_out_cc = -1;
    xfer(slot, 2, BUF + 0x2000, n, 0, NULL);
}
/* The next transfer event that is not the bulk OUT's. */
static int pipe_ev(Ev *e, int ms)
{
    for (int i = 0; i < 4; i++) {
        if (!wait_ev(32, e, ms)) return 0;
        if (e->param != pipe_out_td) return 1;
        pipe_out_cc = ev_cc(e);
    }
    return 0;
}
/* The events of the IN TDs td[from..PIPE_N-1], in order, each its own
 * PIPE_LEN bytes of d. */
static void pipe_expect(int from, const uint64_t *td, uint64_t buf, const uint8_t *d, const char *what)
{
    for (int k = from; k < PIPE_N; k++) {
        Ev e;
        int ok = pipe_ev(&e, 3000);
        CHECK(ok && e.param == td[k] && ev_cc(&e) == 1 && (e.status & 0xFFFFFF) == 0,
              "pipeline (%s): TD %d completes in ring order (event at %llx cc %d, TD %llx)", what, k,
              ok ? (unsigned long long)e.param : 0ull, ok ? ev_cc(&e) : -1, (unsigned long long)td[k]);
        uint8_t back[PIPE_LEN];
        gpa_read(buf + 0x400ull * (unsigned)k, back, PIPE_LEN);
        CHECK(!memcmp(back, d + (size_t)(k - from) * PIPE_LEN, PIPE_LEN), "pipeline (%s): TD %d has its own data", what, k);
    }
    Ev e;
    for (int i = 0; i < 200 && pipe_out_cc < 0 && wait_ev(32, &e, 10); i++) if (e.param == pipe_out_td) pipe_out_cc = ev_cc(&e);
    CHECK(pipe_out_cc == 1, "pipeline (%s): the bulk OUT completed (cc %d)", what, pipe_out_cc);
}
/* ---- bulk IN read-ahead (dev_xhci.c XRA_DEPTH): after a UVC commit and
 * the first TD, reads of that TD's length wait at the device whatever
 * the guest queued; the guest's TDs take their data in order; a TD of
 * another length ends it (the reads ahead are unlinked) and runs as
 * usual. */
#define RA_N 5
static void readahead_test(int slot, const char *logf)
{
    const uint64_t pb = BUF + 0x8000;
    uint8_t pat[RA_N * PIPE_LEN], com[26] = { 0 };
    uint64_t td[RA_N];
    for (size_t i = 0; i < sizeof pat; i++) pat[i] = (uint8_t)(i * 13 + 1);
    gpa_write(BUF, com, sizeof com);
    CHECK(ctl(slot, 0x21, 1, 0x0200, 1, 26, NULL) == 1, "read-ahead: the UVC commit (SET_CUR VS_COMMIT_CONTROL)");
    int c0 = log_count(logf, "submit 1-2 ep 2 in");
    td[0] = ring_put(&trr[slot][5], pb, PIPE_LEN, 1u << 10 | 1u << 5 | 1u << 2);   /* the stream's first TD */
    wr(XHCI_DB + 4u * (unsigned)slot, 5);
    pipe_wait_submits(logf, c0 + 1);
    pipe_out(slot, pat, PIPE_LEN);
    Ev e;
    int ok = pipe_ev(&e, 3000);
    CHECK(ok && e.param == td[0] && ev_cc(&e) == 1, "read-ahead: the first TD completes (cc %d)", ok ? ev_cc(&e) : -1);
    for (int i = 0; i < 100 && pipe_out_cc < 0 && wait_ev(32, &e, 10); i++) if (e.param == pipe_out_td) pipe_out_cc = ev_cc(&e);
    int n = pipe_wait_submits(logf, c0 + 1 + 24);
    CHECK(n == c0 + 1 + 24, "read-ahead: 24 reads of 1000 bytes at the device with no TD queued (%d)", n - c0 - 1);
    pipe_out(slot, pat, sizeof pat);               /* the device answers the oldest five */
    for (int i = 0; i < 100 && pipe_out_cc < 0 && wait_ev(32, &e, 10); i++) if (e.param == pipe_out_td) pipe_out_cc = ev_cc(&e);
    CHECK(pipe_out_cc == 1, "read-ahead: bulk OUT done (cc %d)", pipe_out_cc);
    for (int i = 0; i < 50; i++) { poll1(); sleep_ms(2); }
    for (int k = 0; k < RA_N; k++)                 /* the guest's TDs now: data at once, in order */
        td[k] = ring_put(&trr[slot][5], pb + 0x400ull * (unsigned)k, PIPE_LEN, 1u << 10 | 1u << 5 | 1u << 2);
    wr(XHCI_DB + 4u * (unsigned)slot, 5);
    for (int k = 0; k < RA_N; k++) {
        ok = wait_ev(32, &e, 3000);
        uint8_t back[PIPE_LEN];
        gpa_read(pb + 0x400ull * (unsigned)k, back, PIPE_LEN);
        CHECK(ok && e.param == td[k] && ev_cc(&e) == 1 && (e.status & 0xFFFFFF) == 0 &&
              !memcmp(back, pat + (size_t)k * PIPE_LEN, PIPE_LEN),
              "read-ahead: TD %d takes read %d's data (event at %llx cc %d)", k, k, ok ? (unsigned long long)e.param : 0ull,
              ok ? ev_cc(&e) : -1);
    }
    int n2 = pipe_wait_submits(logf, n + RA_N);
    CHECK(n2 == n + RA_N, "read-ahead: five more reads replace the five taken (%d)", n2 - n);
    char st[4096];
    usb_pass_stat(st, sizeof st);
    const char *l = strstr(st, "usb device 1-2 ep 2 in: ");
    CHECK(l && strstr(l, "read ahead on, 1000-byte reads: 5 TDs took one"), "stat: read ahead on, 5 TDs served:\n%s", st);
    /* a TD of another length: the reads ahead are unlinked, it runs as usual */
    int u0 = log_count(logf, "unlink");
    c0 = log_count(logf, "submit 1-2 ep 2 in");
    uint64_t t5 = ring_put(&trr[slot][5], pb, 500, 1u << 10 | 1u << 5 | 1u << 2);
    wr(XHCI_DB + 4u * (unsigned)slot, 5);
    int u = 0;
    for (int i = 0; i < 300 && (u = log_count(logf, "unlink") - u0) < 24; i++) { poll1(); sleep_ms(10); }
    CHECK(u == 24, "read-ahead: another TD length unlinks the 24 reads ahead (%d)", u);
    n = pipe_wait_submits(logf, c0 + 1);
    CHECK(n == c0 + 1, "read-ahead: the 500-byte TD went to the device itself");
    for (int i = 0; i < 50; i++) { poll1(); sleep_ms(2); }
    pipe_out(slot, pat, 500);
    ok = pipe_ev(&e, 3000);
    uint8_t back[500];
    gpa_read(pb, back, 500);
    CHECK(ok && e.param == t5 && ev_cc(&e) == 1 && !memcmp(back, pat, 500), "read-ahead: the 500-byte TD completes as usual (cc %d)",
          ok ? ev_cc(&e) : -1);
    for (int i = 0; i < 100 && pipe_out_cc < 0 && wait_ev(32, &e, 10); i++) if (e.param == pipe_out_td) pipe_out_cc = ev_cc(&e);
    usb_pass_stat(st, sizeof st);
    l = strstr(st, "usb device 1-2 ep 2 in: ");
    CHECK(l && strstr(l, "read ahead off, last 1000-byte reads: 5 TDs took one") && strstr(l, "0 dropped"),
          "stat: read ahead off again:\n%s", st);
}

static void pipeline_test(int slot, const char *logf)
{
    const uint64_t pb = BUF + 0x8000;
    uint8_t pat[PIPE_N * PIPE_LEN];
    uint64_t td[PIPE_N];
    Ev e;
    for (size_t i = 0; i < sizeof pat; i++) pat[i] = (uint8_t)(i * 7 + 3);
    /* 1: three TDs in flight at once, completed in order */
    int c0 = log_count(logf, "submit 1-2 ep 2 in");
    pipe_queue(slot, pb, td);
    int n = pipe_wait_submits(logf, c0 + PIPE_N);
    CHECK(n == c0 + PIPE_N, "pipeline: all %d queued bulk IN TDs reached the server before any completed (%d)", PIPE_N, n - c0);
    pipe_out(slot, pat, sizeof pat);
    pipe_expect(0, td, pb, pat, "in flight together");
    uint32_t c2 = ctx_get(OUTCTX + 0x400ull * (unsigned)slot, 5, 2);
    uint64_t after = trr[slot][5].base + 16ull * (unsigned)trr[slot][5].idx;
    CHECK((c2 & ~0xFu) == (uint32_t)after, "pipeline: the dequeue pointer is past the three TDs (%x, %llx)", c2, (unsigned long long)after);
    /* 2: the oldest stalls while the two after it have their answers: a
     * Stall event for it, the endpoint halted, nothing from the others */
    c0 = log_count(logf, "submit 1-2 ep 2 in");
    pipe_queue(slot, pb, td);
    n = pipe_wait_submits(logf, c0 + PIPE_N);
    CHECK(n == c0 + PIPE_N, "pipeline (stall): %d TDs at the server (%d)", PIPE_N, n - c0);
    CHECK(ctl(slot, 0x40, 4, 0, 0, 0, NULL) == 1, "pipeline: the loopback's next bulk IN is to stall");
    pipe_out(slot, pat, 2 * PIPE_LEN);             /* the stall, then two answers with data */
    int ok = pipe_ev(&e, 3000);
    CHECK(ok && e.param == td[0] && ev_cc(&e) == 6, "pipeline: Stall event on the oldest TD (cc %d)", ok ? ev_cc(&e) : -1);
    uint32_t c0d = ctx_get(OUTCTX + 0x400ull * (unsigned)slot, 5, 0);
    c2 = ctx_get(OUTCTX + 0x400ull * (unsigned)slot, 5, 2);
    CHECK((c0d & 7) == 2 && (c2 & ~0xFu) == (uint32_t)td[1], "pipeline: halted, dequeue past the stalled TD only (state %u, %x)",
          c0d & 7, c2);
    int extra = 0;
    for (int i = 0; i < 4 && next_ev(&e, 300); i++) {
        if (ev_type(&e) == 32 && e.param == pipe_out_td) pipe_out_cc = ev_cc(&e);
        else extra++;
    }
    CHECK(!extra && pipe_out_cc == 1, "pipeline: no event for the TDs behind the stalled one (%d), the OUT done (cc %d)",
          extra, pipe_out_cc);
    /* the driver resets the endpoint and points it at the next TD: both run again */
    CHECK(cmd(14, 0, slot, 5, &e) == 1, "pipeline: Reset Endpoint");
    uint8_t t1[16];
    gpa_read(td[1], t1, 16);
    CHECK(cmd(16, td[1] | (t1[12] & 1u), slot, 5, &e) == 1, "pipeline: Set TR Dequeue Pointer to the next TD");
    c0 = log_count(logf, "submit 1-2 ep 2 in");
    wr(XHCI_DB + 4u * (unsigned)slot, 5);
    n = pipe_wait_submits(logf, c0 + PIPE_N - 1);
    CHECK(n == c0 + PIPE_N - 1, "pipeline: the two TDs behind it were sent again (%d)", n - c0);
    for (int i = 0; i < 50; i++) { poll1(); sleep_ms(2); }   /* the old answers' unlinks settle */
    pipe_out(slot, pat + PIPE_LEN, 2 * PIPE_LEN);
    pipe_expect(1, td, pb, pat + PIPE_LEN, "after the stall");
    /* 3: Stop Endpoint with three in flight: Stopped at the oldest, every one unlinked */
    int u0 = log_count(logf, "pending");
    c0 = log_count(logf, "submit 1-2 ep 2 in");
    pipe_queue(slot, pb, td);
    n = pipe_wait_submits(logf, c0 + PIPE_N);
    ring_put(&cmdr, 0, 0, 15u << 10 | (uint32_t)slot << 24 | 5u << 16);
    wr(XHCI_DB, 0);
    int stopped = 0, done = 0, others = 0;
    for (int i = 0; i < 8 && !done; i++) {
        if (!next_ev(&e, 3000)) break;
        if (ev_type(&e) == 32 && ev_cc(&e) == 26 && e.param == td[0]) stopped = 1;
        else if (ev_type(&e) == 32) others++;
        if (ev_type(&e) == 33) done = ev_cc(&e);
    }
    CHECK(stopped && done == 1 && !others, "pipeline: Stop Endpoint: Stopped at the oldest TD (%d), done (%d), no other event (%d)",
          stopped, done, others);
    c2 = ctx_get(OUTCTX + 0x400ull * (unsigned)slot, 5, 2);
    CHECK((c2 & ~0xFu) == (uint32_t)td[0], "pipeline: the dequeue pointer stays at the oldest stopped TD");
    int u = 0;
    for (int i = 0; i < 300 && (u = log_count(logf, "pending") - u0) < PIPE_N; i++) { poll1(); sleep_ms(10); }
    CHECK(u == PIPE_N, "pipeline: all %d pending URBs unlinked at the server (%d)", PIPE_N, u);
    /* 4: the receiver thread completes TDs into the guest itself (no vCPU
     * poll): restart the endpoint at a fresh TD, then IN + OUT events
     * arrive while nobody calls xhci_poll() */
    uint64_t at = trr[slot][5].base + 16ull * (unsigned)trr[slot][5].idx;
    if (trr[slot][5].idx == 15) at = trr[slot][5].base;
    for (int i = 0; i < 50; i++) { poll1(); sleep_ms(2); }   /* the unlinks above settle */
    CHECK(cmd(16, at | (uint32_t)trr[slot][5].cyc, slot, 5, &e) == 1, "pipeline: Set TR Dequeue Pointer past the stopped TDs");
    c0 = log_count(logf, "submit 1-2 ep 2 in");
    pipe_queue(slot, pb, td);
    n = pipe_wait_submits(logf, c0 + PIPE_N);
    ev_nopoll = 1;
    pipe_out(slot, pat, sizeof pat);
    pipe_expect(0, td, pb, pat, "completed by the receiver thread");
    ev_nopoll = 0;
    char st[4096];
    usb_pass_stat(st, sizeof st);
    const char *l = strstr(st, "usb device 1-2 ep 2 in: ");
    unsigned long tds = 0, most = 0, lim = 0;
    if (l) sscanf(l, "usb device 1-2 ep 2 in: %lu TDs, in flight after a completion avg %*f, most %lu (limit %lu)", &tds, &most, &lim);
    CHECK(l && tds >= 3 * PIPE_N - 1 && most == PIPE_N && lim == 8 && strstr(l, "p99 <=") && strstr(l, "no TD left in flight"),
          "stat: the bulk IN endpoint's line (TDs %lu, most %lu, limit %lu):\n%s", tds, most, lim, st);
    readahead_test(slot, logf);
}

static void storage_test(int port, const char *name)
{
    int slot = bring_up(port, port >= 4 ? 512 : 64);
    uint32_t got = 0;
    uint8_t d[64];
    int cc = ctl(slot, 0x80, 6, 0x100, 0, 18, &got);
    gpa_read(BUF, d, 18);
    CHECK(cc == 1 && got == 18 && d[0] == 18 && d[1] == 1 && d[8] == 0x09 && d[9] == 0x12,
          "%s: GET_DESCRIPTOR(device) through USB/IP: cc %d, %u bytes, VID %02x%02x", name, cc, got, d[9], d[8]);
    cc = ctl(slot, 0x80, 6, 0x200, 0, 255, &got);
    CHECK(cc == 1 && got == (port >= 4 ? 44u : 32u), "%s: configuration descriptor, short read: cc %d, %u bytes", name, cc, got);
    CHECK(ctl(slot, 0, 9, 1, 0, 0, NULL) == 1, "%s: SET_CONFIGURATION", name);
    int eps[] = { 3, 6, port >= 4 ? 1024 : 512, 4, 2, port >= 4 ? 1024 : 512 };
    configure(slot, eps, 2);
    uint8_t rd10[10] = { 0x28, 0, 0, 0, 0, 100, 0, 0, 1, 0 };   /* READ(10) LBA 100, 1 block */
    int st = scsi(slot, rd10, 10, 512, 1, BUF, &got);
    gpa_read(BUF, d, 20);
    CHECK(st == 0 && got == 512 && !memcmp(d, "VSLOP-USB-SECTOR-100", 20), "%s: READ(10) of sector 100: status %d, %u bytes", name, st, got);
    uint8_t pat[4096];
    for (int i = 0; i < 4096; i++) pat[i] = (uint8_t)(i * 7 + port);
    gpa_write(BUF + 0x1000, pat, sizeof pat);
    uint8_t wr10[10] = { 0x2A, 0, 0, 0, 0, 8, 0, 0, 8, 0 };     /* WRITE(10) LBA 8, 8 blocks */
    st = scsi(slot, wr10, 10, 4096, 0, BUF + 0x1000, &got);
    CHECK(st == 0, "%s: WRITE(10) 4 KB: status %d", name, st);
    uint8_t rd8[10] = { 0x28, 0, 0, 0, 0, 8, 0, 0, 8, 0 };
    uint8_t zero[4096] = { 0 }, back[4096];
    gpa_write(BUF + 0x3000, zero, sizeof zero);
    st = scsi(slot, rd8, 10, 4096, 1, BUF + 0x3000, &got);
    gpa_read(BUF + 0x3000, back, sizeof back);
    CHECK(st == 0 && got == 4096 && !memcmp(back, pat, sizeof pat), "%s: READ(10) gives back what was written: status %d", name, st);
    uint8_t inq[6] = { 0x12, 0, 0, 0, 96, 0 };
    st = scsi(slot, inq, 6, 96, 1, BUF, &got);
    gpa_read(BUF + 16, d, 16);
    CHECK(st == 0 && got == 36 && !memcmp(d, "USB/IP fake disk", 16), "%s: INQUIRY, a short IN (36 of 96 bytes): status %d, %u", name, st, got);
}

static int find_port(int usb3)
{
    for (int p = usb3 ? 4 : 2; p < (usb3 ? 8 : 4); p++) if (xhci.portsc[p] & 1) return p;
    return -1;
}

static void loopback_test(const char *logf)
{
    int lp = -1;
    for (int p = 2; p < 4; p++) if ((xhci.portsc[p] & 1) && xhci.port_dev[p] && !strcmp(xhci.port_dev[p]->name, "1-2")) lp = p;
    CHECK(lp >= 0, "loopback 1-2 on a USB 2 port");
    if (lp < 0) return;
    int slot = bring_up(lp, 64);
    uint32_t got = 0;
    uint8_t d[16];
    CHECK(ctl(slot, 0xC0, 1, 0, 0, 16, &got) == 1 && got == 5 && (gpa_read(BUF, d, 5), !memcmp(d, "vslop", 5)),
          "loopback: vendor IN request, short: %u bytes", got);
    int cc = ctl(slot, 0x40, 2, 0, 0, 0, NULL);
    CHECK(cc == 6, "loopback: a request the device stalls gives a Stall event (cc %d)", cc);
    Ev e;
    CHECK(cmd(14, 0, slot, 1, &e) == 1, "Reset Endpoint after the stall");
    CHECK(ctl(slot, 0, 9, 1, 0, 0, NULL) == 1, "loopback: control works again after the reset");
    int eps[] = { 2, 2, 512, 5, 6, 512, 7, 7, 8 };
    configure(slot, eps, 3);
    uint8_t pat[3000];
    for (int i = 0; i < 3000; i++) pat[i] = (uint8_t)(i ^ 0x5A);
    gpa_write(BUF + 0x2000, pat, sizeof pat);
    CHECK(xfer(slot, 2, BUF + 0x2000, 3000, 3000, &got) == 1 && got == 3000, "loopback: bulk OUT 3000 bytes");
    uint8_t back[3000];
    cc = xfer(slot, 5, BUF + 0x4000, 3000, 3000, &got);
    gpa_read(BUF + 0x4000, back, sizeof back);
    CHECK(cc == 1 && got == 3000 && !memcmp(back, pat, sizeof pat), "loopback: bulk IN echoes it (cc %d, %u)", cc, got);
    pipeline_test(slot, logf);
    /* an interrupt IN that never completes, then Stop Endpoint: Stopped event, unlink */
    uint64_t td = trr[slot][7].base + 16ull * (unsigned)trr[slot][7].idx;
    xfer(slot, 7, BUF + 0x6000, 8, 0, NULL);
    for (int i = 0; i < 300 && !log_has(logf, "submit 1-2 ep 3 in"); i++) sleep_ms(10);
    CHECK(log_has(logf, "submit 1-2 ep 3 in"), "the interrupt IN reached the server");
    ring_put(&cmdr, 0, 0, 15u << 10 | (uint32_t)slot << 24 | 7u << 16);
    wr(XHCI_DB, 0);
    int stopped = 0, done = 0;
    for (int i = 0; i < 8 && !done; i++) {
        if (!next_ev(&e, 3000)) break;
        if (ev_type(&e) == 32 && ev_cc(&e) == 26 && e.param == td) stopped = 1;
        if (ev_type(&e) == 33) done = ev_cc(&e);
    }
    CHECK(stopped && done == 1, "Stop Endpoint on the TD in flight: Stopped event at its TRB (%d), command done (%d)", stopped, done);
    uint32_t c2 = ctx_get(OUTCTX + 0x400ull * (unsigned)slot, 7, 2);
    CHECK((c2 & ~0xFu) == (uint32_t)td, "the dequeue pointer stays at the stopped TD (%x, TD %llx)", c2, (unsigned long long)td);
    for (int i = 0; i < 300 && !log_has(logf, "unlink"); i++) sleep_ms(10);
    CHECK(log_has(logf, "pending"), "the server got an unlink for the pending URB");
    char st[2048];
    for (int i = 0; i < 100; i++) {                        /* the unlinked URB leaves the table */
        poll1();
        usb_pass_stat(st, sizeof st);
        if (strstr(st, "1-2") && strstr(strstr(st, "1-2"), "(0 now)")) break;
        sleep_ms(10);
    }
    CHECK(strstr(st, "(0 now)") != NULL, "nothing left in flight after the unlink:\n%s", st);
}

/* ---- AUD-01 / AUD-17: a reply whose transfer completes while its data
 * is still being read. A hostile server answers an IN URB twice: the
 * first answer comes while the sender is still sending the URB (so it is
 * kept as "early"), the second one's data is dribbled; meanwhile the
 * sender finishes, completes the URB from the early answer, and the xHCI
 * frees the buffer (here: free(), as xa_free() does) and puts a new
 * transfer into the free slot. The rest of the dribbled data must land
 * nowhere, and the stale reply must not complete the new transfer. */
typedef struct { const uint8_t *d; size_t n; int calls; UsbXfer *x, *y; UsbDev *dev; int ys; } RaceRd;
static void race_collect(RaceRd *r)                        /* the vCPU's xa_collect() + the next submit */
{
    LOCK();
    int done = (int)ATOM_LOAD(&r->x->done);
    UNLOCK();
    CHECK(done, "race: the sender completed the URB from the early answer");
    if (!done) return;
    free(r->x->buf);
    r->x->buf = NULL;
    LOCK();
    CHECK(r->dev->submit(r->dev, r->y), "race: a new transfer submitted");
    UNLOCK();
    r->ys = usb_pass_fake_take(0);
    usb_pass_fake_sent(0, r->ys);                          /* sent; its own reply never comes */
}
static int race_rd(void *ctx, void *p, size_t n)
{
    RaceRd *r = (RaceRd *)ctx;
    if (r->calls++ == 0 && r->x) {                         /* the first piece of the dribble */
        usb_pass_fake_sent(0, 0);                          /* the sender gets the lock back */
        race_collect(r);
    }
    if (n > r->n) return 0;
    memcpy(p, r->d, n);                                    /* before the fix: into the freed buffer */
    r->d += n; r->n -= n;
    return 1;
}
static void put_ret(uint8_t *h, uint32_t seq, int32_t status, uint32_t actual)
{
    memset(h, 0, USBIP_HDR);
    uint32_t v[7] = { 3, seq, 0, 0, 0, (uint32_t)status, actual };
    for (int i = 0; i < 7; i++) { h[4 * i] = (uint8_t)(v[i] >> 24); h[4 * i + 1] = (uint8_t)(v[i] >> 16); h[4 * i + 2] = (uint8_t)(v[i] >> 8); h[4 * i + 3] = (uint8_t)v[i]; }
}
static int race_test(void)
{
    static UsbXfer x, y;
    UsbDev *dev = usb_pass_fake_up(0, 3);
    enum { N = 40000 };                                    /* more than one bounce-buffer piece */
    memset(&x, 0, sizeof x); memset(&y, 0, sizeof y);
    x.ep = 1; x.in = 1; x.type = USB_XT_BULK; x.len = N; x.buf = (uint8_t *)malloc(N);
    y.ep = 1; y.in = 1; y.type = USB_XT_BULK; y.len = N; y.buf = (uint8_t *)calloc(1, N);
    LOCK();
    CHECK(dev->submit(dev, &x), "race: IN transfer submitted");
    UNLOCK();
    int i = usb_pass_fake_take(0);                         /* the sender is sending it (slot 0, seq 1) */
    CHECK(i == 0, "race: the URB is being sent (slot %d)", i);
    uint8_t h[USBIP_HDR], *data = (uint8_t *)malloc(N);
    memset(data, 0xA5, N);
    RaceRd r = { data, 0, 0, NULL, NULL, dev, -1 };
    put_ret(h, 1, 0, 0);                                   /* answer 1: early, no data */
    CHECK(usb_pass_reply(0, h, race_rd, &r), "race: the early answer is taken");
    CHECK(!ATOM_LOAD(&x.done), "race: an early answer waits for the send to end");
    RaceRd r2 = { data, N, 0, &x, &y, dev, -1 };
    put_ret(h, 1, 0, N);                                   /* answer 2: the same seqnum, N bytes dribbled */
    int ok = usb_pass_reply(0, h, race_rd, &r2);
    CHECK(ok, "race: the second answer is read to its end (the stream stays in step)");
    CHECK(r2.n == 0, "race: all %d bytes of it were read (%zu left)", N, r2.n);
    CHECK(r2.ys == 0, "race: the new transfer took the freed slot (%d)", r2.ys);
    CHECK(!ATOM_LOAD(&y.done), "race: the stale answer did not complete the new transfer (AUD-17)");
    uint8_t zero[64] = { 0 };
    CHECK(!memcmp(y.buf, zero, sizeof zero), "race: nor wrote into its buffer");
    /* the new transfer's own answer still works */
    RaceRd r3 = { data, 8, 0, NULL, NULL, dev, -1 };
    put_ret(h, 2, 0, 8);
    CHECK(usb_pass_reply(0, h, race_rd, &r3) && ATOM_LOAD(&y.done) && y.actual == 8 && y.buf[0] == 0xA5,
          "race: the new transfer completes with its own answer");
    free(y.buf); free(data);
    printf("%s: USB/IP reply races: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails != 0;
}

/* ---- isochronous replies from a hostile server, on a device with no
 * connection: lengths past the packet size, sums that do not add up, a
 * packet count other than the one asked for, a full queue, stale replies
 * after a stop. */
static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
/* What happens on another thread while the receiver reads a reply: run
 * once, at the reply's first read (the race tests below). */
static void (*iso_hook)(void);
typedef struct { const uint8_t *d; size_t n; } IsoRd;
static int iso_rd(void *ctx, void *p, size_t n)
{
    IsoRd *r = (IsoRd *)ctx;
    void (*h)(void) = iso_hook;
    iso_hook = NULL;
    if (h) h();
    if (n > r->n) return 0;
    memcpy(p, r->d, n);
    r->d += n; r->n -= n;
    return 1;
}
/* "send" the next URB; answer it with npk packets of plen[k] bytes (each
 * filled with its index), header actual `actual` (~0: the sum) and
 * number_of_packets hnpk. Returns usb_pass_reply()'s result. */
static int iso_answer(UsbDev *dev, uint32_t seq, uint32_t hnpk, uint32_t npk, const uint32_t *plen, uint32_t actual)
{
    static uint8_t buf[64 * 1024 + 32 * 16];
    uint32_t off = 0;
    for (uint32_t k = 0; k < npk; k++) { memset(buf + off, (int)k, plen[k]); off += plen[k]; }
    if (actual == ~0u) actual = off;
    for (uint32_t k = 0; k < npk; k++) {
        uint8_t *d = buf + off + 16 * k;
        be32(d, k * 1024); be32(d + 4, 1024); be32(d + 8, plen[k]); be32(d + 12, 0);
    }
    uint8_t h[USBIP_HDR];
    put_ret(h, seq, 0, actual);
    be32(h + 32, hnpk);
    (void)dev;
    IsoRd r = { buf, off + 16 * npk };
    if (actual != off) r.n = actual + 16 * npk;            /* what the header announces follows */
    return usb_pass_reply(1, h, iso_rd, &r);
}
static int iso_send_next(void)                             /* the next URB "sent": its seqnum, -1 none */
{
    int i = usb_pass_fake_take(1);
    if (i < 0) return -1;
    uint32_t seq = usb_pass_fake_seq(1, i);
    usb_pass_fake_sent(1, i);
    return (int)seq;
}
/* The races of a reply's read against the sender and the vCPU, step by
 * step: the hook runs while the receiver has the lock released. */
static int iso_race_slot;
static UsbDev *iso_race_dev;
static void hook_sent(void) { usb_pass_fake_sent(1, iso_race_slot); }   /* the sender finishes meanwhile */
static void hook_restart(void)                                          /* the guest restarts the stream */
{
    LOCK();
    iso_race_dev->iso_stop(iso_race_dev, 1);
    iso_race_dev->iso_start(iso_race_dev, 1, 1024, 1);
    UNLOCK();
}
static void iso_race_test(UsbDev *dev, uint32_t *len)
{
    uint8_t got[1024];
    uint32_t n;
    char st[4096];
    for (int k = 0; k < 32; k++) len[k] = 7;
    /* 1: the reply comes while the URB is still being sent, the send ends during its read */
    iso_race_slot = usb_pass_fake_take(1);
    uint32_t seq = usb_pass_fake_seq(1, iso_race_slot);
    iso_race_dev = dev;
    iso_hook = hook_sent;
    CHECK(iso_race_slot >= 0 && iso_answer(dev, seq, 32, 32, len, ~0u), "iso race: a reply while its URB is being sent");
    int k = 0;
    LOCK();
    while (dev->iso_take(dev, 1, got, sizeof got, &n) && n == 7) k++;
    UNLOCK();
    CHECK(k == 32, "iso race: its 32 packets queued once (%d)", k);
    /* 2: the same, the send ending only after the reply */
    iso_race_slot = usb_pass_fake_take(1);
    seq = usb_pass_fake_seq(1, iso_race_slot);
    CHECK(iso_answer(dev, seq, 32, 32, len, ~0u), "iso race: an early reply");
    usb_pass_fake_sent(1, iso_race_slot);
    k = 0;
    LOCK();
    while (dev->iso_take(dev, 1, got, sizeof got, &n)) k++;
    UNLOCK();
    CHECK(k == 32, "iso race: an early reply's packets queued once (%d)", k);
    /* 3: the guest stops and restarts the stream while a reply's data is read:
     * the old stream's packets must not land in the new one */
    seq = (uint32_t)iso_send_next();
    iso_hook = hook_restart;
    CHECK(iso_answer(dev, seq, 32, 32, len, ~0u), "iso race: a reply read across a restart");
    LOCK();
    CHECK(!dev->iso_take(dev, 1, got, sizeof got, &n), "iso race: nothing of it in the restarted stream");
    UNLOCK();
    usb_pass_stat(st, sizeof st);
    CHECK(strstr(st, "streaming"), "iso race: the restarted stream runs:\n%s", st);
}
static void iso_reply_test(void)
{
    UsbDev *dev = usb_pass_fake_up(1, 3);
    uint32_t len[32];
    char st[4096];
    LOCK();
    CHECK(!dev->iso_start(dev, 1, PASS_ISO_PKT_MAX + 1, 1), "iso: a packet size past the limit is refused");
    CHECK(!dev->iso_start(dev, 0, 1024, 1) && !dev->iso_start(dev, 16, 1024, 1), "iso: endpoint 0 and 16 refused");
    CHECK(dev->iso_start(dev, 1, 1024, 1), "iso: endpoint 1 streams");
    UNLOCK();
    for (int k = 0; k < 32; k++) len[k] = 100;
    int seq = iso_send_next();
    CHECK(seq == 1 && iso_answer(dev, 1, 32, 32, len, ~0u), "iso: 32 packets of 100 bytes taken");
    uint8_t got[1024];
    uint32_t n = 0;
    int good = 1;
    LOCK();
    for (int k = 0; k < 32; k++) good &= dev->iso_take(dev, 1, got, sizeof got, &n) && n == 100 && got[0] == k && got[99] == k;
    CHECK(good && !dev->iso_take(dev, 1, got, sizeof got, &n), "iso: the 32 packets come out in order, then none");
    UNLOCK();
    seq = iso_send_next();
    CHECK(iso_answer(dev, (uint32_t)seq, 32, 32, len, 3300), "iso: lengths that do not add up: the URB's packets dropped, the stream goes on");
    seq = iso_send_next();
    len[5] = 2000;
    CHECK(iso_answer(dev, (uint32_t)seq, 32, 32, len, ~0u), "iso: a packet longer than asked for: dropped, the stream goes on");
    LOCK();
    CHECK(!dev->iso_take(dev, 1, got, sizeof got, &n), "iso: nothing of those two queued");
    UNLOCK();
    for (int k = 0; k < 32; k++) len[k] = 1;
    int ok = 1;
    for (int r = 0; r < 65 && ok; r++) { seq = iso_send_next(); ok = seq > 0 && iso_answer(dev, (uint32_t)seq, 32, 32, len, ~0u); }
    usb_pass_stat(st, sizeof st);
    CHECK(ok && strstr(st, "dropped: 32 guest too slow (queue full), 0 server errors, 64 bad replies") && strstr(st, "queue 2048/2048"),
          "iso: a full queue drops and counts:\n%s", st);
    int pending = iso_send_next();                         /* at the server when the stream stops */
    LOCK();
    CHECK(dev->iso_take(dev, 1, got, 0, &n) && n == 0 && strstr((usb_pass_stat(st, sizeof st), st), "1 cut to the TD"),
          "iso: a packet longer than the TD is cut and counted");
    dev->iso_stop(dev, 1);
    UNLOCK();
    usb_pass_stat(st, sizeof st);
    CHECK(strstr(st, "stopped") && strstr(st, "2047 flushed at stop"), "iso: stop flushes the queue:\n%s", st);
    CHECK(pending > 0 && iso_answer(dev, (uint32_t)pending, 32, 32, len, ~0u), "iso: a reply after the stop is read and ignored");
    usb_pass_stat(st, sizeof st);
    CHECK(strstr(st, "queue 0/0"), "iso: nothing queued after the stop");
    LOCK();
    CHECK(dev->iso_start(dev, 1, 1024, 1), "iso: endpoint 1 streams again");
    UNLOCK();
    iso_race_test(dev, len);
    seq = iso_send_next();
    CHECK(seq > 0 && !iso_answer(dev, (uint32_t)seq, 5, 0, len, 0), "iso: another packet count: protocol error");
    printf("%s: isochronous replies: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
}

/* ---- a fake UVC camera (3-1) through Isoch TDs: SET_INTERFACE to alt 2
 * (1024-byte packets), an isochronous IN endpoint, frames whose counter
 * goes up by one; then a guest that stops taking packets (drops counted),
 * and Stop Endpoint (the stream stops, its URBs are unlinked). */
static void iso_test(uint16_t port, const char *logf)
{
    char msg[600], st[4096];
    CHECK(usb_pass_attach("3-1", 0x7F000001u, port, msg, sizeof msg), "usb attach 3-1 (camera): %s", msg);
    int p = -1;
    for (int i = 0; i < 200 && p < 0; i++) {
        poll1();
        for (int k = 2; k < 4; k++) if ((xhci.portsc[k] & 1) && xhci.port_dev[k] && !strcmp(xhci.port_dev[k]->name, "3-1")) p = k;
        if (p < 0) sleep_ms(5);
    }
    CHECK(p >= 0, "camera plugged in");
    if (p < 0) return;
    int slot = bring_up(p, 64);
    CHECK(ctl(slot, 0, 9, 1, 0, 0, NULL) == 1, "camera: SET_CONFIGURATION");
    CHECK(ctl(slot, 1, 11, 2, 1, 0, NULL) == 1, "camera: SET_INTERFACE(1, alt 2) passes through");
    uint8_t z[0x400] = { 0 };
    gpa_write(INCTX, z, sizeof z);
    Ring *r = &trr[slot][3];
    r->base = RINGS + 0x100ull * (unsigned)(slot * 32 + 3); r->idx = 0; r->cyc = 1;
    gpa_write(r->base, z, 0x100);
    ctx_put(INCTX, 4, 0, 0);                               /* interval 2^0 microframes */
    ctx_put(INCTX, 4, 1, 5u << 3 | 1024u << 16);           /* Isoch IN, 1024 bytes */
    ctx_put(INCTX, 4, 2, (uint32_t)r->base | 1);
    ctx_put(INCTX, 4, 4, 1024u << 16);                     /* Max ESIT Payload */
    ctx_put(INCTX, 0, 1, 1u | 1u << 3);
    ctx_put(INCTX, 1, 0, 3u << 27);
    Ev e;
    CHECK(cmd(12, INCTX, slot, 0, &e) == 1, "camera: Configure Endpoint (isochronous IN)");
    /* 2 frames = 1600 microframes: Isoch TDs 14 at a time */
    uint32_t frames[8], nf = 0, packets = 0, bytes = 0, bad = 0;
    uint8_t pk[1024];
    for (int round = 0; round < 200 && nf < 3; round++) {
        uint64_t at[14];
        for (int k = 0; k < 14; k++)
            at[k] = ring_put(r, BUF + 1024ull * (unsigned)k, 1024, 5u << 10 | 1u << 5 | 1u << 2 | 1u << 31);   /* Isoch, IOC, ISP, SIA */
        wr(XHCI_DB + 4u * (unsigned)slot, 3);
        for (int k = 0; k < 14; k++) {
            if (!wait_ev(32, &e, 3000)) { bad++; break; }
            if (e.param != at[k] || (ev_cc(&e) != 1 && ev_cc(&e) != 13)) bad++;
            uint32_t got = 1024 - (e.status & 0xFFFFFF);
            gpa_read(BUF + 1024ull * (unsigned)k, pk, got);
            packets++; bytes += got;
            if (got < 2 || pk[0] != 2 || !(pk[1] & 0x80)) bad++;
            if (got >= 2 + 26 && !memcmp(pk + 2 + 6, "VSLOPCAM", 8) && nf < 8)
                frames[nf++] = (uint32_t)pk[2 + 18] | (uint32_t)pk[2 + 19] << 8 | (uint32_t)pk[2 + 20] << 16 | (uint32_t)pk[2 + 21] << 24;
        }
    }
    CHECK(!bad && nf >= 3 && frames[1] == frames[0] + 1 && frames[2] == frames[1] + 1,
          "camera: %u packets (%u bytes) through Isoch TDs, %u frame starts, counters %u %u %u, %u bad",
          packets, bytes, nf, nf > 0 ? frames[0] : 0, nf > 1 ? frames[1] : 0, nf > 2 ? frames[2] : 0, bad);
    /* the guest stops taking packets: the queue (2048 packets, 256 ms) fills, then drops are counted */
    int dropped = 0;
    for (int i = 0; i < 100 && !dropped; i++) {
        sleep_ms(20);
        poll1();
        usb_pass_stat(st, sizeof st);
        const char *d = strstr(st, "dropped: ");
        dropped = d && atoi(d + 9) > 0;
    }
    CHECK(dropped, "camera: a guest too slow for the stream: drops counted:\n%s", st);
    ring_put(&cmdr, 0, 0, 15u << 10 | (uint32_t)slot << 24 | 3u << 16);   /* Stop Endpoint */
    wr(XHCI_DB, 0);
    int done = 0;
    for (int i = 0; i < 16 && !done; i++) { if (!next_ev(&e, 3000)) break; if (ev_type(&e) == 33) done = ev_cc(&e); }
    CHECK(done == 1, "camera: Stop Endpoint (%d)", done);
    for (int i = 0; i < 300 && !log_has(logf, "unlink"); i++) sleep_ms(10);
    usb_pass_stat(st, sizeof st);
    CHECK(strstr(st, "iso in ep 1: stopped") && log_has(logf, "unlink"), "camera: the stream stopped, its URBs unlinked:\n%s", st);
    printf("%s", st);
    CHECK(cmd(10, 0, slot, 0, &e) == 1, "camera: Disable Slot");
    CHECK(usb_pass_detach("3-1", msg, sizeof msg), "camera: detach: %s", msg);
    for (int i = 0; i < 200 && usb_pass_attached(); i++) { poll1(); sleep_ms(5); }
    for (int i = 0; i < 50; i++) { poll1(); sleep_ms(2); }
}

/* ---- AUD-17: while an attach imports (the server is slow), the slot is
 * "attaching": not attached, not detachable, not taken twice. */
typedef struct { uint16_t port; int ok; char msg[600]; } AttachArg;
static void *attach_thread(void *a)
{
    AttachArg *t = (AttachArg *)a;
    t->ok = usb_pass_attach("1-2", 0x7F000001u, t->port, t->msg, sizeof t->msg);
    return NULL;
}
static void slowimport_test(uint16_t port)
{
    AttachArg t = { port, 0, "" };
    pthread_t th;
    pthread_create(&th, NULL, attach_thread, &t);
    char st[2048], msg[600];
    int seen = 0;
    for (int i = 0; i < 200 && !seen; i++) { usb_pass_stat(st, sizeof st); seen = strstr(st, "1-2: attaching") != NULL; if (!seen) sleep_ms(5); }
    CHECK(seen, "slowimport: stat shows the attach in progress:\n%s", st);
    CHECK(!usb_pass_attach("1-2", 0x7F000001u, port, msg, sizeof msg) && strstr(msg, "being attached"),
          "slowimport: a second attach while importing is refused: %s", msg);
    CHECK(!usb_pass_detach("1-2", msg, sizeof msg) && strstr(msg, "being attached"),
          "slowimport: a detach while importing is refused: %s", msg);
    pthread_join(th, NULL);
    CHECK(t.ok, "slowimport: the attach completes: %s", t.msg);
    usb_pass_stat(st, sizeof st);
    CHECK(strstr(st, "1-2: 1209:0002") != NULL, "slowimport: attached afterwards:\n%s", st);
    CHECK(usb_pass_detach("1-2", msg, sizeof msg), "slowimport: detach: %s", msg);
    for (int i = 0; i < 200 && usb_pass_attached(); i++) { poll1(); sleep_ms(5); }
    for (int i = 0; i < 50; i++) { poll1(); sleep_ms(2); }
}

static void fault_test(const char *fault, uint16_t port)
{
    if (!strcmp(fault, "slowimport")) { slowimport_test(port); return; }
    char msg[600], st[2048];
    int ok = usb_pass_attach("1-2", 0x7F000001u, port, msg, sizeof msg);
    if (!strcmp(fault, "badversion")) {
        CHECK(!ok && strstr(msg, "version"), "badversion: attach refused: %s", msg);
        return;
    }
    CHECK(ok, "%s: attached: %s", fault, msg);
    if (!ok) return;
    for (int i = 0; i < 50; i++) poll1();
    int p = -1;
    for (int k = 2; k < 4; k++) if ((xhci.portsc[k] & 1) && xhci.port_dev[k] && !strcmp(xhci.port_dev[k]->name, "1-2")) p = k;
    CHECK(p >= 0, "%s: plugged in", fault);
    if (p < 0) return;
    int slot = bring_up(p, 64);
    int eps[] = { 2, 2, 512, 5, 6, 512 };
    configure(slot, eps, 2);
    uint8_t pat[1024];
    memset(pat, 0x77, sizeof pat);
    gpa_write(BUF + 0x2000, pat, sizeof pat);
    xfer(slot, 2, BUF + 0x2000, 1024, 3000, NULL);
    if (!strcmp(fault, "dribble")) {                       /* its data trickles in; Stop Endpoint meanwhile */
        xfer(slot, 5, BUF + 0x4000, 1024, 0, NULL);
        sleep_ms(60);
        ring_put(&cmdr, 0, 0, 15u << 10 | (uint32_t)slot << 24 | 5u << 16);
        wr(XHCI_DB, 0);
        Ev e;
        int done = 0;
        for (int i = 0; i < 8 && !done; i++) { if (!next_ev(&e, 3000)) break; if (ev_type(&e) == 33) done = ev_cc(&e); }
        CHECK(done == 1, "dribble: Stop Endpoint while the data comes (%d)", done);
    } else
        xfer(slot, 5, BUF + 0x4000, 1024, 1000, NULL);     /* the fault comes here; whatever the event */
    int gone = 0;
    for (int i = 0; i < 300 && !gone; i++) {
        poll1();
        usb_pass_stat(st, sizeof st);
        gone = !(xhci.portsc[p] & 1) && strstr(st, "1-2: not attached") == NULL && strstr(st, "1-2:") == NULL;
        if (!(xhci.portsc[p] & 1)) gone = 1;
        sleep_ms(10);
    }
    CHECK(gone, "%s: the device is unplugged from the guest", fault);
    usb_pass_stat(st, sizeof st);
    printf("  %s -> %s", fault, strstr(st, "1-2") ? strstr(st, "1-2") : "(gone)\n");
    CHECK(strstr(st, "1-2") == NULL || strstr(st, "not attached") != NULL, "%s: stat says it is not attached", fault);
    Ev e;
    CHECK(cmd(10, 0, slot, 0, &e) == 1, "%s: Disable Slot afterwards", fault);
    usb_pass_detach("1-2", msg, sizeof msg);               /* forget it, for the next server */
    for (int i = 0; i < 100; i++) { poll1(); sleep_ms(5); }
}

int main(int argc, char **argv)
{
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
    if (argc == 2 && !strcmp(argv[1], "race")) { race_test(); iso_reply_test(); return fails != 0; }
    if (argc < 3) { fprintf(stderr, "usage: test_usb_pass PORT LOG [FAULT:PORT...] | race\n"); return 2; }
    const char *logf = argv[2];
    char a1[80], a2[80], a3[80];
    snprintf(a1, sizeof a1, "usbip:127.0.0.1:%s,busid=1-1", argv[1]);
    snprintf(a2, sizeof a2, "usbip::%s,busid=2-1", argv[1]);
    snprintf(a3, sizeof a3, "usbip:localhost:%s,busid=1-2", argv[1]);
    char *av[] = { "x", "-usbdev", a1, "-usbdev", a2, "-usbdev", a3, NULL };
    for (int i = 1; i < 7; i++) { int k = i; CHECK(usb_pass_option(7, av, &k) == 1, "-usbdev %s", av[i + 1]); i = k; }

    uint32_t ip; uint16_t port; char id[32], err[300];
    CHECK(!usb_pass_parse("usbip:1.2.3:9,busid=1-1", &ip, &port, id, sizeof id, err, sizeof err), "bad host refused");
    CHECK(!usb_pass_parse("usbip:127.0.0.1:70000,busid=1-1", &ip, &port, id, sizeof id, err, sizeof err), "bad port refused");
    CHECK(!usb_pass_parse("1-1;rm", &ip, &port, id, sizeof id, err, sizeof err), "bad bus ID refused");
    CHECK(usb_pass_parse("3-7", &ip, &port, id, sizeof id, err, sizeof err) && ip == 0x7F000001u && port == 3240 && !strcmp(id, "3-7"),
          "a bare bus ID: 127.0.0.1:3240");

    stub_machine(1);                                       /* xHCI; -usbdev imports here */
    machine_reset();                                       /* the PCI functions */
    int hs = find_port(0), ss = find_port(1);
    CHECK(hs == 2 && ((xhci.portsc[2] >> 10) & 15) == 3, "1-1 on port 3, high speed (portsc %08x)", xhci.portsc[2]);
    CHECK(ss == 4 && ((xhci.portsc[4] >> 10) & 15) == 4, "2-1 on port 5, SuperSpeed (portsc %08x)", xhci.portsc[4]);
    CHECK(xhci.portsc[3] & 1, "1-2 on port 4");
    controller_start();
    char st[2048];
    usb_pass_stat(st, sizeof st);
    printf("%s", st);
    CHECK(strstr(st, "usb device 1-1: 1209:0001 high speed") && strstr(st, "usb device 2-1: 1209:0003 super speed"), "stat lines");

    char *lst = (char *)malloc(16384);
    CHECK(usb_pass_list(0x7F000001u, (uint16_t)atoi(argv[1]), lst, 16384) && strstr(lst, "5 devices") &&
          strstr(lst, "1-1 1209:0001 high speed, class 00, interfaces 08, attached here") && strstr(lst, "1-2 1209:0002"),
          "usb list:\n%s", lst);
    CHECK(!usb_pass_list(0x7F000001u, 1, lst, 16384) && strstr(lst, "no USB/IP server"), "usb list with no server: %s", lst);
    free(lst);

    storage_test(hs, "high speed");
    storage_test(ss, "SuperSpeed");
    CHECK(log_has(logf, "reset 1-1"), "the guest's port reset reset the device on the server");
    loopback_test(logf);

    CHECK(!snap_dev_check(), "snapshot refused while host devices are attached");
    CHECK(!snap_dev_lasting() && strstr(snap_err, "usb detach"), "snapshot check says so too: %s", snap_err);

    /* detach and attach at run time */
    char msg[600];
    int before = port_changes;
    CHECK(usb_pass_detach("1-2", msg, sizeof msg), "usb detach 1-2: %s", msg);
    int unplugged = 0;
    for (int i = 0; i < 200 && !unplugged; i++) { poll1(); unplugged = !(xhci.portsc[3] & 1); sleep_ms(5); }
    CHECK(unplugged && (xhci.portsc[3] & (1u << 17)), "port 4 shows the disconnect (portsc %08x)", xhci.portsc[3]);
    Ev e;
    next_ev(&e, 200);
    CHECK(port_changes > before || ev_type(&e) == 34, "a Port Status Change event");
    for (int i = 0; i < 100; i++) { poll1(); sleep_ms(5); }
    CHECK(usb_pass_attach("1-2", 0x7F000001u, (uint16_t)atoi(argv[1]), msg, sizeof msg), "usb attach 1-2: %s", msg);
    CHECK(!usb_pass_attach("1-2", 0x7F000001u, (uint16_t)atoi(argv[1]), msg, sizeof msg) && strstr(msg, "already"), "attached twice refused: %s", msg);
    UsbipDev dv[USBIP_MAX_DEVS];
    int here[USBIP_MAX_DEVS], all = usb_pass_devs(0x7F000001u, (uint16_t)atoi(argv[1]), 0, dv, here, USBIP_MAX_DEVS, msg, sizeof msg), at = -1;
    for (int i = 0; i < all; i++) if (!strcmp(dv[i].busid, "1-2")) { CHECK(at < 0, "usb_pass_devs: 1-2 once"); at = i; }
    CHECK(at >= 0 && here[at] && dv[at].vid, "usb_pass_devs: 1-2 is listed as attached here (%d devices)", all);
    int own = usb_pass_devs(0x7F000001u, (uint16_t)atoi(argv[1]), 1, dv, here, USBIP_MAX_DEVS, msg, sizeof msg);
    CHECK(own == usb_pass_attached() && own <= all && here[0], "usb_pass_devs: only those attached here (%d)", own);
    CHECK(!usb_pass_devs(0x7F000001u, 1, 1, dv, here, USBIP_MAX_DEVS, msg, sizeof msg), "usb_pass_devs: none from another server");
    CHECK(usb_pass_devs(0x7F000001u, 1, 0, dv, here, USBIP_MAX_DEVS, msg, sizeof msg) == -1 && strstr(msg, "no USB/IP server"), "usb_pass_devs: no server: %s", msg);
    int plugged = 0;
    for (int i = 0; i < 200 && !plugged; i++) { poll1(); plugged = xhci.portsc[3] & 1; sleep_ms(5); }
    CHECK(plugged, "port 4 has it again");
    CHECK(!usb_pass_attach("9-9", 0x7F000001u, (uint16_t)atoi(argv[1]), msg, sizeof msg) && strstr(msg, "refused"), "an unknown bus ID: %s", msg);
    /* the loopback again, for the fault servers' turn: detach everything */
    CHECK(usb_pass_detach("1-2", msg, sizeof msg) && usb_pass_detach("1-1", msg, sizeof msg) && usb_pass_detach("2-1", msg, sizeof msg),
          "detach all");
    for (int i = 0; i < 200 && usb_pass_attached(); i++) { poll1(); sleep_ms(5); }
    CHECK(!usb_pass_attached(), "all detached");
    CHECK(!usb_pass_devs(0x7F000001u, (uint16_t)atoi(argv[1]), 1, dv, here, USBIP_MAX_DEVS, msg, sizeof msg), "usb_pass_devs: none here once detached");
    for (int i = 0; i < 50; i++) { poll1(); sleep_ms(2); }
    CHECK(snap_dev_check(), "snapshots allowed again");
    iso_test((uint16_t)atoi(argv[1]), logf);

    for (int i = 3; i < argc; i++) {
        char f[32];
        const char *c = strchr(argv[i], ':');
        if (!c || (size_t)(c - argv[i]) >= sizeof f) continue;
        memcpy(f, argv[i], (size_t)(c - argv[i])); f[c - argv[i]] = 0;
        fault_test(f, (uint16_t)atoi(c + 1));
    }
    printf("%s: USB/IP passthrough: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails != 0;
}
