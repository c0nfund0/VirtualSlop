// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_usb_pass.c - host USB devices over USB/IP (src/dev/usb_pass.c,
 * src/net/usbip.c, the xHCI's asynchronous path in src/dev/dev_xhci.c) on
 * the stub machine, with real sockets and threads and tests/usbip_fake.py
 * as the server. The test plays an xHCI driver: rings in guest memory,
 * doorbells, events. No hypervisor. Run by tests/test_usb_pass.sh:
 *
 *   test_usb_pass PORT LOG FAULT:PORT...
 *
 * PORT: a fake server without faults (its --log is LOG); each FAULT:PORT
 * one with --fault FAULT (bigreply, badseq, dropmid, garbage, badversion)
 * or "close:PORT" (--close-after 2).
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <time.h>
static pthread_mutex_t g_mtx;
#define STUB_OWN_LOCK
void plat_lock(void) { pthread_mutex_lock(&g_mtx); }
void plat_unlock(void) { pthread_mutex_unlock(&g_mtx); }
#define STUB_REAL_SOCKETS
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
/* The next event (polling the xHCI), 0 = none within ms. */
static int next_ev(Ev *e, int ms)
{
    for (int t = 0; t <= ms; t++) {
        poll1();
        uint8_t b[16];
        gpa_read(EVRING + 16ull * (unsigned)ev_idx, b, 16);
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

static void fault_test(const char *fault, uint16_t port)
{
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
    xfer(slot, 5, BUF + 0x4000, 1024, 1000, NULL);         /* the fault comes here; whatever the event */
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
    if (argc < 3) { fprintf(stderr, "usage: test_usb_pass PORT LOG [FAULT:PORT...]\n"); return 2; }
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_mtx, &ma);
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
    CHECK(usb_pass_list(0x7F000001u, (uint16_t)atoi(argv[1]), lst, 16384) && strstr(lst, "3 devices") &&
          strstr(lst, "1-1 1209:0001 high speed, class 00, interfaces 08, attached here") && strstr(lst, "1-2 1209:0002"),
          "usb list:\n%s", lst);
    CHECK(!usb_pass_list(0x7F000001u, 1, lst, 16384) && strstr(lst, "no USB/IP server"), "usb list with no server: %s", lst);
    free(lst);

    storage_test(hs, "high speed");
    storage_test(ss, "SuperSpeed");
    CHECK(log_has(logf, "reset 1-1"), "the guest's port reset reset the device on the server");
    loopback_test(logf);

    CHECK(!snap_dev_check(), "snapshot refused while host devices are attached");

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
    int plugged = 0;
    for (int i = 0; i < 200 && !plugged; i++) { poll1(); plugged = xhci.portsc[3] & 1; sleep_ms(5); }
    CHECK(plugged, "port 4 has it again");
    CHECK(!usb_pass_attach("9-9", 0x7F000001u, (uint16_t)atoi(argv[1]), msg, sizeof msg) && strstr(msg, "refused"), "an unknown bus ID: %s", msg);
    /* the loopback again, for the fault servers' turn: detach everything */
    CHECK(usb_pass_detach("1-2", msg, sizeof msg) && usb_pass_detach("1-1", msg, sizeof msg) && usb_pass_detach("2-1", msg, sizeof msg),
          "detach all");
    for (int i = 0; i < 200 && usb_pass_attached(); i++) { poll1(); sleep_ms(5); }
    CHECK(!usb_pass_attached(), "all detached");
    for (int i = 0; i < 50; i++) { poll1(); sleep_ms(2); }
    CHECK(snap_dev_check(), "snapshots allowed again");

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
