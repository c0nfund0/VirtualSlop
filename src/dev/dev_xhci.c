/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_xhci.c - see dev_xhci.h. */
#include "dev/dev_xhci.h"
#include "core/guest_mem.h"
#include "core/bus.h"
#include "core/kbd_layout.h"
#include "dev/usb_pass.h"
#define XHCI_SLOT    0x05          /* PCI device number */
#define XHCI_EXTCAP  0x800
#define XHCI_DB      0x2000

/* TRB types */
enum { TRB_NORMAL = 1, TRB_SETUP, TRB_DATA, TRB_STATUS, TRB_ISOCH, TRB_LINK, TRB_EVDATA, TRB_NOOP,
       TRB_ENABLE_SLOT, TRB_DISABLE_SLOT, TRB_ADDRESS_DEV, TRB_CONFIG_EP, TRB_EVAL_CTX, TRB_RESET_EP,
       TRB_STOP_EP, TRB_SET_TR_DEQ, TRB_RESET_DEV, TRB_NOOP_CMD = 23,
       TRB_EV_TRANSFER = 32, TRB_EV_CMD, TRB_EV_PORT };
/* completion codes */
enum { CC_SUCCESS = 1, CC_DATA_BUFFER = 2, CC_TX_ERROR = 4, CC_TRB_ERROR = 5, CC_STALL = 6,
       CC_NO_SLOTS = 9, CC_SLOT_NOT_ENABLED = 11, CC_EP_NOT_ENABLED = 12, CC_SHORT = 13,
       CC_PARAMETER = 17, CC_CONTEXT_STATE = 19, CC_CMD_RING_STOPPED = 24, CC_STOPPED = 26 };

Xhci xhci;

static volatile atom_t xhci_input_waiting;
/* asynchronous devices (the section after the transfers) */
static void xa_cancel(int slot, int dci, int stopped);
static void xa_cancel_slot(int slot);
static void xa_cancel_dev(const UsbDev *d);
static int xiso_is(int slot, int dci);
static int xa_pending(int slot, int dci, int *ready);
static void xa_service(int slot, int dci, uint64_t now);
#define XRA_DEPTH   24
static uint32_t xra_len[XHCI_SLOTS + 1][32];  /* bulk IN read-ahead size on (slot, dci); 0 = off (see xra_stop()) */
static uint8_t xra_slot[XHCI_SLOTS + 1];      /* a UVC commit was seen on the slot: arm at the next completion */
static uint32_t xra_last[XHCI_SLOTS + 1][32]; /* the last read-ahead size (stat) */
/* Statistics per IN endpoint of a host device (index dci / 2), for stat
 * (xhci_async_stat()): where the time goes between the device's answer
 * and the guest's next TD. Cleared when the slot is enabled. */
#define XA_HIST 24                             /* log2 buckets of microseconds: < 1 us .. >= 4 s */
typedef struct {
    uint64_t tds;                  /* TDs completed into the guest */
    uint64_t depth_sum;            /* TDs still in flight right after each completion (and refill) */
    uint32_t depth_max;            /* most in flight at once */
    uint64_t empty;                /* completions after which nothing was in flight: the guest had no TD queued */
    uint64_t full;                 /* completions after which XHCI_PIPE were in flight */
    uint64_t t_empty;              /* host_ns() since nothing is in flight (0 = something is) */
    uint64_t empty_ns, empty_max;  /* time with nothing in flight, in all and the longest stretch */
    uint32_t lat[XA_HIST];         /* the device's answer -> the guest's event */
    uint64_t ra_bound;             /* the guest's TDs that took data read ahead */
    uint64_t ra_lost;              /* reads ahead answered with data, then dropped (a stop, another TD length) */
    uint32_t ra_ready_max;         /* most reads ahead answered and waiting for the guest's TDs */
    uint64_t lat_max;              /* the longest answer -> event, us */
} XaStat;
static XaStat xa_st[XHCI_SLOTS + 1][16];
static int xa_running;                         /* xa_collect() runs now (xhci_async_run() does not nest) */

/* ---- guest memory (DMA): only while the guest lets the device master the bus */
static uint8_t *xhci_ptr(uint64_t a, uint64_t n)
{
    if (!xhci.pci || !(xhci.pci->cfg[0x04] & 4)) return NULL;   /* bus mastering off */
    return gpa_ptr(a, n);
}
static int xhci_read(uint64_t a, void *buf, uint32_t n)
{
    uint8_t *p = xhci_ptr(a, n);
    if (!p) { memset(buf, 0, n); return 0; }
    memcpy(buf, p, n);
    return 1;
}
static int xhci_write(uint64_t a, const void *buf, uint32_t n)
{
    uint8_t *p = xhci_ptr(a, n);
    if (!p) return 0;
    memcpy(p, buf, n);
    return 1;
}
static uint64_t xhci_rd64(uint64_t a) { uint64_t v; xhci_read(a, &v, 8); return v; }

typedef struct { uint64_t param; uint32_t status, ctrl; } Trb;
static int trb_type(const Trb *t) { return (t->ctrl >> 10) & 0x3F; }

/* VSLOP_DEBUG=xhci: log register writes, commands, events and interrupts
 * (the first few thousand lines, unbuffered) */
static int xhci_dbg(void)
{
    static int seen, on, left = 3000;   /* VSLOP_DEBUG=keys for long runs */
    return debug_on("xhci", &seen, &on) && left > 0 && left--;
}

/* ---- interrupts and events */
static void xhci_irq_update(void)
{
    Xhci *x = &xhci;
    if (!x->pci) return;
    int lvl = (x->iman & 3) == 3 && (x->usbcmd & 4);
    if (xhci_dbg()) fprintf(stderr, "xhci: irq update iman=%X usbcmd=%X msi=%d -> %d\n", (unsigned)x->iman,
                            (unsigned)x->usbcmd, pci_msi_on(x->pci), lvl);
    if (pci_msi_on(x->pci)) {
        if (lvl) { pci_irq(x->pci, 1); pci_irq(x->pci, 0); x->iman &= ~1u; }   /* MSI clears IP once sent */
        return;
    }
    pci_irq(x->pci, lvl);
}

/* Interrupts were just enabled (USBCMD INTE or IMAN IE 0 -> 1): events the
 * guest has not read yet must still interrupt. Without this, an event that
 * came while they were off leaves Event Handler Busy set with IP cleared by
 * the guest's own enable sequence, and no event ever interrupts again
 * (Linux root-hub suspend/resume on WHP, owner's trace 2026-12-15). */
static void xhci_irq_enabled(void)
{
    Xhci *x = &xhci;
    if (x->er_seg_size && (x->iman & 2) && (x->usbcmd & 4) && (x->erdp & ~0xFull) != x->er_enq) {
        x->erdp |= 8; x->iman |= 1;
    }
}

static void xhci_er_init(void)
{
    Xhci *x = &xhci;
    x->er_seg = 0; x->er_idx = 0; x->er_pcs = 1;
    x->er_seg_base = x->er_seg_size = 0;
    if (!x->erstsz) return;
    uint8_t e[16];
    xhci_read(x->erstba, e, 16);
    x->er_seg_base = rd32_p(e) & ~0x3Fu; x->er_seg_base |= (uint64_t)rd32_p(e + 4) << 32;
    x->er_seg_size = rd32_p(e + 8) & 0xFFFF;
    x->er_enq = x->er_seg_base;
    /* a new ring holds no events: nothing is being handled. Windows writes
     * ERDP before ERSTBA; the check above then saw "unread events" in a ring
     * not yet set up, left Event Handler Busy set, and no event ever raised
     * an interrupt (owner's Windows 11 trace, 2026-12-16). */
    x->erdp &= ~8ull;
}

static void xhci_event(uint64_t param, uint32_t status, uint32_t ctrl)
{
    Xhci *x = &xhci;
    if (!(x->usbcmd & 1) || !x->er_seg_size) return;
    /* full if the slot after this one is where the guest will read next */
    uint64_t next = x->er_enq + 16;
    if (x->er_idx + 1 >= x->er_seg_size) {
        uint8_t e[16];
        uint32_t s = (x->er_seg + 1) % (x->erstsz ? x->erstsz : 1);
        xhci_read(x->erstba + 16ull * s, e, 16);
        next = (rd32_p(e) & ~0x3Fu) | (uint64_t)rd32_p(e + 4) << 32;
    }
    if (next == (x->erdp & ~0xFull)) {
        if (!x->er_full_warned++) fprintf(stderr, "vslop: xHCI event ring full, events dropped\n");
        return;
    }
    if (xhci_dbg()) fprintf(stderr, "xhci: event type %u cc %u at %llX (erdp %llX)\n", (unsigned)((ctrl >> 10) & 0x3F),
                            (unsigned)(status >> 24), (unsigned long long)x->er_enq, (unsigned long long)x->erdp);
    uint8_t t[12];
    memcpy(t, &param, 8);
    memcpy(t + 8, &status, 4);
    ctrl = (ctrl & ~1u) | (uint32_t)x->er_pcs;
    uint8_t *ev = xhci_ptr(x->er_enq, 16);
    if (ev) {   /* the cycle bit (in ctrl) last: the driver takes the TRB the moment it flips */
        memcpy(ev, t, 12);
        gm_fence();
        gm_st32(ev + 12, ctrl);
    }
    if (++x->er_idx >= x->er_seg_size) {
        x->er_idx = 0;
        if (++x->er_seg >= x->erstsz) { x->er_seg = 0; x->er_pcs ^= 1; }
        uint8_t e[16];
        xhci_read(x->erstba + 16ull * x->er_seg, e, 16);
        x->er_seg_base = (rd32_p(e) & ~0x3Fu) | (uint64_t)rd32_p(e + 4) << 32;
        x->er_seg_size = rd32_p(e + 8) & 0xFFFF;
        x->er_enq = x->er_seg_base;
    } else x->er_enq += 16;
    x->usbsts |= 1u << 3;                          /* EINT */
    if (!(x->erdp & 8)) { x->erdp |= 8; x->iman |= 1; xhci_irq_update(); }   /* EHB, IP */
}

void xhci_cmd_done(uint64_t trb, int cc, int slot)
{
    xhci_event(trb, (uint32_t)cc << 24, (uint32_t)slot << 24 | TRB_EV_CMD << 10);
}
static void xhci_xfer_event(uint64_t trb, int cc, uint32_t left, int slot, int dci, int ed)
{
    xhci_event(trb, (uint32_t)cc << 24 | (left & 0xFFFFFF),
               (uint32_t)slot << 24 | (uint32_t)dci << 16 | TRB_EV_TRANSFER << 10 | (ed ? 4u : 0));
}

/* ---- ports */
static void xhci_port_change(int p)
{
    Xhci *x = &xhci;
    x->usbsts |= 1u << 4;                          /* PCD */
    xhci_event((uint64_t)(p + 1) << 24, CC_SUCCESS << 24, TRB_EV_PORT << 10);
}
/* Power-on / controller reset state of a port. */
static void xhci_port_init(int p)
{
    Xhci *x = &xhci;
    uint32_t v = 1u << 9;                          /* PP: always powered (HCCPARAMS1.PPC = 0) */
    if (x->port_dev[p]) {
        v |= 1 | (uint32_t)x->port_dev[p]->speed << 10 | 1u << 17;   /* CCS, speed, CSC */
        if (p >= 4) v |= 1u << 1;                  /* USB 3 port: enabled, link in U0, at once */
        else v |= 7u << 5;                         /* PLS Polling: USB 2 port, connected, not yet reset */
    } else v |= 5u << 5;                         /* RxDetect */
    x->portsc[p] = v;
}

/* VSLOP_DEBUG=keys: one line per key and per USB port suspend/resume or
 * endpoint command, small enough to run for hours (the xhci trace is used up
 * in seconds). For "the keyboard stopped working" cases. */
int keys_dbg(void)
{
    static int seen, on;
    return debug_on("keys", &seen, &on);
}
static int ep_state(int slot, int dci);
/* Where a USB device stands: port link state and its endpoints' states. */
void xhci_dev_state(const UsbDev *d, char *o, size_t n)
{
    int k = snprintf(o, n, "usbcmd %X", (unsigned)xhci.usbcmd);
    for (int p = 0; p < XHCI_PORTS; p++)
        if (xhci.port_dev[p] == d && k > 0 && (size_t)k < n)
            k += snprintf(o + k, n - (size_t)k, " port %d pls %u ped %u", p + 1,
                          (unsigned)((xhci.portsc[p] >> 5) & 0xF), (unsigned)((xhci.portsc[p] >> 1) & 1));
    for (int sl = 1; sl <= XHCI_SLOTS; sl++) {
        if (!xhci.slot_on[sl] || xhci.slot_dev[sl] != d) continue;
        if (k > 0 && (size_t)k < n) k += snprintf(o + k, n - (size_t)k, " slot %d config %d ep", sl, (int)d->config);
        for (int dci = 3; dci < 32 && k > 0 && (size_t)k < n; dci += 2)
            if (ep_state(sl, dci)) k += snprintf(o + k, n - (size_t)k, " %d:%d", dci, ep_state(sl, dci));
    }
}
static void xhci_port_write(int p, uint32_t v)
{
    Xhci *x = &xhci;
    uint32_t old = x->portsc[p], s = old;
    s &= ~(v & 0x00FE0000u);                       /* write-1-to-clear change bits (CSC..CEC) */
    s = (s & ~0x0E00C000u) | (v & 0x0E00C000u);    /* WCE/WDE/WOE, port indicator */
    if (v & 2) s &= ~2u;                           /* PED: writing 1 disables */
    if ((v & (1u << 16)) && (s & 1)) {             /* LWS: link state write */
        uint32_t pls = (v >> 5) & 0xF;
        uint32_t cur = (s >> 5) & 0xF;
        s = (s & ~(0xFu << 5)) | pls << 5;
        if (pls == 0 && cur == 3) s |= 1u << 22;   /* resumed to U0: PLC */
        if (keys_dbg()) fprintf(stderr, "keys: port %d link state %u -> %u%s\n", p + 1, (unsigned)cur, (unsigned)pls,
                                pls == 3 ? " (suspended)" : "");
    }
    int changed = 0;
    if (((v & 0x10) || (v & 0x80000000u)) && (s & 1)) {   /* PR (or WPR): reset the device, enable the port */
        UsbDev *d = x->port_dev[p];
        if (d) xa_cancel_dev(d);                   /* a host device's transfers in flight end with the reset */
        if (d && d->reset) d->reset(d);
        s = (s & ~(0xFu << 5)) | 1u << 1;          /* PED, PLS U0 */
        s |= 1u << 21;                             /* PRC */
        if (v & 0x80000000u) s |= 1u << 19;        /* WRC */
        changed = 1;
    }
    s &= ~0x80000010u;                             /* PR and WPR read back 0: the reset is done */
    x->portsc[p] = s;
    if (changed || (s & ~old & 0x00FE0000u)) xhci_port_change(p);
}

/* ---- device contexts */
static uint64_t xhci_devctx(int slot) { return xhci_rd64(xhci.dcbaap + 8ull * (unsigned)slot) & ~0x3Full; }
static uint32_t ctx_rd(uint64_t ctx, int idx, int dw) { uint32_t v = 0; xhci_read(ctx + 32ull * (unsigned)idx + 4u * (unsigned)dw, &v, 4); return v; }
static void ctx_wr(uint64_t ctx, int idx, int dw, uint32_t v) { xhci_write(ctx + 32ull * (unsigned)idx + 4u * (unsigned)dw, &v, 4); }
/* A slot whose DCBAA entry is 0 has no output context (review D13): its
 * endpoints read as Disabled and nothing is written for it (no context at
 * guest-physical 0); the commands that need one answer Context State Error. */
static int ep_state(int slot, int dci)
{
    uint64_t c = xhci_devctx(slot);
    return c ? (int)(ctx_rd(c, dci, 0) & 7) : 0;
}
static void ep_set_state(int slot, int dci, int st)
{
    uint64_t c = xhci_devctx(slot);
    if (c) ctx_wr(c, dci, 0, (ctx_rd(c, dci, 0) & ~7u) | (uint32_t)st);
}
/* The ring's dequeue pointer into the output endpoint context. */
static void ep_sync(int slot, int dci)
{
    uint64_t c = xhci_devctx(slot);
    XhciRing *r = &xhci.ep[slot][dci];
    if (!c) return;
    uint64_t v = (r->deq & ~0xFull) | (uint64_t)(r->ccs & 1);
    ctx_wr(c, dci, 2, (uint32_t)v);
    ctx_wr(c, dci, 3, (uint32_t)(v >> 32));
}
static void ep_load(int slot, int dci)   /* ring position from the output context */
{
    uint64_t c = xhci_devctx(slot);
    if (!c) return;
    uint64_t v = ctx_rd(c, dci, 2) | (uint64_t)ctx_rd(c, dci, 3) << 32;
    xhci.ep[slot][dci].deq = v & ~0xFull;
    xhci.ep[slot][dci].ccs = (int)(v & 1);
}

/* Read the TRB at a ring's dequeue pointer, following Link TRBs. 0 = no TRB
 * for the controller yet (cycle bit not ours). */
static int ring_peek(XhciRing *r, Trb *t, uint64_t *at)
{
    for (int hops = 0; hops < 8; hops++) {
        const uint8_t *b = xhci_ptr(r->deq, 16);
        if (!b) return 0;
        /* ctrl (the cycle bit) first, the rest only once it is ours: the
         * driver writes a TRB's other fields before it flips the bit */
        t->ctrl = gm_ld32(b + 12);
        if ((int)(t->ctrl & 1) != r->ccs) return 0;
        gm_fence();
        memcpy(&t->param, b, 8); t->status = gm_ld32(b + 8);
        if (trb_type(t) == TRB_LINK) {
            r->deq = t->param & ~0xFull;
            if (t->ctrl & 2) r->ccs ^= 1;
            continue;
        }
        *at = r->deq;
        return 1;
    }
    return 0;
}

/* ---- commands */
static int cmd_address(const Trb *t, int slot)
{
    Xhci *x = &xhci;
    uint64_t in = t->param & ~0xFull, out = xhci_devctx(slot);
    int bsr = (t->ctrl >> 9) & 1;
    if (!out) return CC_CONTEXT_STATE;
    uint32_t ictl1 = ctx_rd(in, 0, 1);
    if ((ictl1 & 3) != 3) return CC_PARAMETER;   /* A0 and A1 must be set */
    int port = (int)((ctx_rd(in, 1, 1) >> 16) & 0xFF) - 1;
    if (port < 0 || port >= XHCI_PORTS || !x->port_dev[port] || !(x->portsc[port] & 2)) return CC_TX_ERROR;
    xa_cancel_slot(slot);
    uint8_t buf[64];
    xhci_read(in + 32, buf, 64);                 /* slot context + EP0 context */
    xhci_write(out, buf, 64);
    x->slot_dev[slot] = x->port_dev[port];
    uint32_t s3 = ctx_rd(out, 0, 3) & ~0xF80000FFu;
    s3 |= bsr ? 1u << 27 : (2u << 27 | (uint32_t)slot);   /* Default, or Addressed with address = slot */
    ctx_wr(out, 0, 3, s3);
    ep_set_state(slot, 1, 1);
    ep_load(slot, 1);
    for (int i = 2; i < 32; i++) x->ep[slot][i].deq = 0;
    return CC_SUCCESS;
}

static int cmd_configure(const Trb *t, int slot)
{
    uint64_t out = xhci_devctx(slot), in = t->param & ~0xFull;
    if (!out) return CC_CONTEXT_STATE;
    uint32_t st = ctx_rd(out, 0, 3) >> 27;
    if (st < 2) return CC_CONTEXT_STATE;
    if (t->ctrl & (1u << 9)) {                   /* deconfigure */
        for (int i = 2; i < 32; i++) { xa_cancel(slot, i, 0); ep_set_state(slot, i, 0); }
        ctx_wr(out, 0, 3, (ctx_rd(out, 0, 3) & ~0xF8000000u) | 2u << 27);
        return CC_SUCCESS;
    }
    uint32_t drop = ctx_rd(in, 0, 0), add = ctx_rd(in, 0, 1);
    for (int i = 2; i < 32; i++) {
        if ((drop | add) & (1u << i)) xa_cancel(slot, i, 0);
        if (drop & (1u << i)) ep_set_state(slot, i, 0);
        if (add & (1u << i)) {
            uint8_t e[32];
            xhci_read(in + 32ull * (unsigned)(i + 1), e, 32);
            xhci_write(out + 32ull * (unsigned)i, e, 32);
            ep_set_state(slot, i, 1);
            ep_load(slot, i);
        }
    }
    if (add & 1) {                               /* slot context: context entries */
        uint32_t ce = ctx_rd(in, 1, 0) & 0xF8000000u;
        ctx_wr(out, 0, 0, (ctx_rd(out, 0, 0) & ~0xF8000000u) | ce);
    }
    int any = 0;
    for (int i = 2; i < 32; i++) if (ep_state(slot, i)) any = 1;
    ctx_wr(out, 0, 3, (ctx_rd(out, 0, 3) & ~0xF8000000u) | (any ? 3u : 2u) << 27);
    return CC_SUCCESS;
}

static int cmd_evaluate(const Trb *t, int slot)
{
    uint64_t out = xhci_devctx(slot), in = t->param & ~0xFull;
    if (!out) return CC_CONTEXT_STATE;
    uint32_t add = ctx_rd(in, 0, 1);
    if (add & 1) {
        ctx_wr(out, 0, 1, (ctx_rd(out, 0, 1) & ~0xFFFFu) | (ctx_rd(in, 1, 1) & 0xFFFF));   /* max exit latency */
        ctx_wr(out, 0, 2, (ctx_rd(out, 0, 2) & ~0xFFC00000u) | (ctx_rd(in, 1, 2) & 0xFFC00000u));  /* interrupter */
    }
    if (add & 2)                                 /* EP0 max packet size */
        ctx_wr(out, 1, 1, (ctx_rd(out, 1, 1) & 0xFFFFu) | (ctx_rd(in, 2, 1) & 0xFFFF0000u));
    return CC_SUCCESS;
}

static void xhci_commands(void)
{
    Xhci *x = &xhci;
    Trb t;
    uint64_t at;
    if (xhci_dbg()) fprintf(stderr, "xhci: command ring at %llX, cycle %d\n", (unsigned long long)x->cr.deq, (int)x->cr.ccs);
    for (int n = 0; n < 256 && (x->usbcmd & 1) && ring_peek(&x->cr, &t, &at); n++) {
        x->cr.deq = at + 16;
        int type = trb_type(&t), slot = (int)(t.ctrl >> 24), cc = CC_SUCCESS;
        if (xhci_dbg()) fprintf(stderr, "xhci: command type %d slot %d at %llX\n", type, slot, (unsigned long long)at);
        if (keys_dbg() && type != 23)        /* not No Op */
            fprintf(stderr, "keys: xhci command type %d slot %d dci %d\n", type, slot, (int)((t.ctrl >> 16) & 0x1F));
        int dci = (int)((t.ctrl >> 16) & 0x1F);
        int slot_ok = slot >= 1 && slot <= XHCI_SLOTS && x->slot_on[slot];
        switch (type) {
        case TRB_ENABLE_SLOT:
            slot = 0;
            for (int i = 1; i <= XHCI_SLOTS && !slot; i++) if (!x->slot_on[i]) slot = i;
            if (!slot) { cc = CC_NO_SLOTS; break; }
            x->slot_on[slot] = 1; x->slot_dev[slot] = NULL;
            memset(x->ep[slot], 0, sizeof x->ep[slot]);
            memset(xa_st[slot], 0, sizeof xa_st[slot]);
            memset(xra_len[slot], 0, sizeof xra_len[slot]);
            memset(xra_last[slot], 0, sizeof xra_last[slot]);
            xra_slot[slot] = 0;
            break;
        case TRB_DISABLE_SLOT:
            if (!slot_ok) { cc = CC_SLOT_NOT_ENABLED; break; }
            xa_cancel_slot(slot);
            x->slot_on[slot] = 0; x->slot_dev[slot] = NULL;
            if (xhci_devctx(slot)) {
                for (int i = 1; i < 32; i++) ep_set_state(slot, i, 0);
                ctx_wr(xhci_devctx(slot), 0, 3, 0);
            }
            break;
        case TRB_ADDRESS_DEV: cc = slot_ok ? cmd_address(&t, slot) : CC_SLOT_NOT_ENABLED; break;
        case TRB_CONFIG_EP:   cc = slot_ok ? cmd_configure(&t, slot) : CC_SLOT_NOT_ENABLED; break;
        case TRB_EVAL_CTX:    cc = slot_ok ? cmd_evaluate(&t, slot) : CC_SLOT_NOT_ENABLED; break;
        case TRB_RESET_EP:
            if (!slot_ok) { cc = CC_SLOT_NOT_ENABLED; break; }
            if (dci < 1 || ep_state(slot, dci) != 2) { cc = CC_CONTEXT_STATE; break; }
            ep_set_state(slot, dci, 3);          /* Halted -> Stopped */
            break;
        case TRB_STOP_EP:
            if (!slot_ok) { cc = CC_SLOT_NOT_ENABLED; break; }
            if (dci < 1 || !ep_state(slot, dci)) { cc = CC_CONTEXT_STATE; break; }
            xa_cancel(slot, dci, 1);             /* the dequeue pointer stays at the TD in flight */
            if (ep_state(slot, dci) == 1) ep_set_state(slot, dci, 3);
            ep_sync(slot, dci);
            break;
        case TRB_SET_TR_DEQ: {
            if (!slot_ok) { cc = CC_SLOT_NOT_ENABLED; break; }
            int st = dci >= 1 ? ep_state(slot, dci) : 0;
            if (st != 3 && st != 4) { cc = CC_CONTEXT_STATE; break; }
            xa_cancel(slot, dci, 0);
            x->ep[slot][dci].deq = t.param & ~0xFull;
            x->ep[slot][dci].ccs = (int)(t.param & 1);
            ep_sync(slot, dci);
            break; }
        case TRB_RESET_DEV: {
            if (!slot_ok) { cc = CC_SLOT_NOT_ENABLED; break; }
            uint64_t out = xhci_devctx(slot);
            if (!out) { cc = CC_CONTEXT_STATE; break; }
            xa_cancel_slot(slot);
            for (int i = 2; i < 32; i++) ep_set_state(slot, i, 0);
            ctx_wr(out, 0, 3, (ctx_rd(out, 0, 3) & ~0xF80000FFu) | 1u << 27);   /* Default, address 0 */
            ctx_wr(out, 0, 0, (ctx_rd(out, 0, 0) & ~0xF8000000u) | 1u << 27);
            if (x->slot_dev[slot] && x->slot_dev[slot]->reset) x->slot_dev[slot]->reset(x->slot_dev[slot]);
            break; }
        case TRB_NOOP_CMD: break;
        default: cc = CC_TRB_ERROR; slot = 0; break;
        }
        if (type != TRB_ENABLE_SLOT && type != TRB_NOOP_CMD && !(slot >= 1 && slot <= XHCI_SLOTS)) slot = 0;
        xhci_cmd_done(at, cc, type == TRB_NOOP_CMD ? 0 : slot);
    }
}

/* ---- transfers */
#define XHCI_TD_MAX 64
typedef struct { Trb t; uint64_t at; } TdTrb;

/* The TRBs of one TD starting at the ring's dequeue pointer: up to and
 * including the first TRB without the chain bit (for a control transfer: the
 * whole Setup..Status sequence). Returns the count, 0 if not all there yet,
 * -1 if the TD has more than max TRBs. */
static int td_gather(XhciRing *r, TdTrb *td, int max, int control)
{
    XhciRing p = *r;
    int n = 0;
    while (n < max) {
        if (!ring_peek(&p, &td[n].t, &td[n].at)) return 0;
        p.deq = td[n].at + 16;
        int chain = (td[n].t.ctrl >> 4) & 1;
        n++;
        if (chain) continue;
        if (control) {                           /* a control TD ends with its Status stage */
            int st = 0;
            for (int i = 0; i < n; i++) if (trb_type(&td[i].t) == TRB_STATUS) st = 1;
            if (!st) continue;
        }
        r->deq = p.deq; r->ccs = p.ccs;          /* the caller commits by keeping *r */
        return n;
    }
    return -1;
}

static uint32_t trb_len(const Trb *t) { return t->status & 0x1FFFF; }

/* Move data between a TD's data TRBs and buf; send the events the TRBs ask
 * for. `in`: device to host. `have`: bytes available (IN) or wanted (OUT).
 * Returns bytes moved. Stops at the first short packet (IN); remaining
 * data TRBs are skipped, Event Data TRBs after them still report. */
static uint32_t td_data(TdTrb *td, int from, int to, int in, uint8_t *buf, uint32_t have, int slot, int dci)
{
    uint32_t done = 0, edtla = 0;
    int short_seen = 0;
    for (int i = from; i < to; i++) {
        Trb *t = &td[i].t;
        int type = trb_type(t);
        if (type == TRB_EVDATA) {
            if (t->ctrl & (1u << 5))
                xhci_xfer_event(t->param, short_seen ? CC_SHORT : CC_SUCCESS, edtla, slot, dci, 1);
            edtla = 0;
            continue;
        }
        if (type != TRB_DATA && type != TRB_NORMAL && type != TRB_ISOCH) continue;
        if (short_seen) continue;
        uint32_t len = trb_len(t), n = len;
        if (in) {
            if (n > have - done) n = have - done;
            if (n) xhci_write(t->param, buf + done, n);
        } else {
            if (n > have - done) n = have - done;
            if (n && buf) {                      /* buf NULL: the data went already (usb_pass.h), events only */
                if (t->ctrl & (1u << 6)) memcpy(buf + done, &t->param, n > 8 ? 8 : n);   /* immediate data */
                else xhci_read(t->param, buf + done, n);
            }
        }
        done += n; edtla += n;
        if (in && n < len) {
            short_seen = 1;
            if (t->ctrl & ((1u << 2) | (1u << 5)))  /* ISP or IOC */
                xhci_xfer_event(td[i].at, CC_SHORT, len - n, slot, dci, 0);
        } else if (t->ctrl & (1u << 5))
            xhci_xfer_event(td[i].at, CC_SUCCESS, 0, slot, dci, 0);
    }
    return done;
}

static void xhci_control(int slot)
{
    Xhci *x = &xhci;
    XhciRing *r = &x->ep[slot][1];
    UsbDev *d = x->slot_dev[slot];
    TdTrb td[XHCI_TD_MAX];
    for (int guard = 0; guard < 64 && ep_state(slot, 1) == 1; guard++) {
        XhciRing save = *r;
        int n = td_gather(r, td, XHCI_TD_MAX, 1);
        if (n <= 0) { *r = save; break; }
        if (trb_type(&td[0].t) != TRB_SETUP) {   /* stray TRB: complete it with an error */
            xhci_xfer_event(td[n - 1].at, CC_TRB_ERROR, 0, slot, 1, 0);
            continue;
        }
        uint8_t setup[8];
        memcpy(setup, &td[0].t.param, 8);
        uint16_t wlen = (uint16_t)(setup[6] | setup[7] << 8);
        int in = setup[0] & 0x80;
        static uint8_t buf[65536];
        int st = 0;                              /* index of the Status TRB */
        for (int i = 1; i < n; i++) if (trb_type(&td[i].t) == TRB_STATUS) { st = i; break; }
        if (!st) st = n;
        if (td[0].t.ctrl & (1u << 5)) xhci_xfer_event(td[0].at, CC_SUCCESS, 0, slot, 1, 0);
        int res;
        if (!in) {
            uint32_t got = td_data(td, 1, st, 0, buf, wlen, slot, 1);
            (void)got;
            res = d && d->control ? d->control(d, setup, buf) : -1;
        } else {
            memset(buf, 0, wlen);
            res = d && d->control ? d->control(d, setup, buf) : -1;
            if (res >= 0) td_data(td, 1, st, 1, buf, (uint32_t)res, slot, 1);
        }
        if (res < 0) {                           /* STALL: the endpoint halts */
            xhci_xfer_event(td[st < n ? st : n - 1].at, CC_STALL, 0, slot, 1, 0);
            ep_set_state(slot, 1, 2);
            ep_sync(slot, 1);
            return;
        }
        for (int i = st; i < n; i++) {           /* status stage, and an Event Data TRB after it */
            Trb *t = &td[i].t;
            if (trb_type(t) == TRB_EVDATA) {
                if (t->ctrl & (1u << 5)) xhci_xfer_event(t->param, CC_SUCCESS, 0, slot, 1, 1);
            } else if (t->ctrl & (1u << 5)) xhci_xfer_event(td[i].at, CC_SUCCESS, 0, slot, 1, 0);
        }
    }
    ep_sync(slot, 1);
}

/* Interrupt IN endpoint: complete TDs while the device has reports. */
static void xhci_int_in(int slot, int dci)
{
    Xhci *x = &xhci;
    XhciRing *r = &x->ep[slot][dci];
    UsbDev *d = x->slot_dev[slot];
    TdTrb td[XHCI_TD_MAX];
    if (!d || !d->int_in) return;
    for (int guard = 0; guard < 64 && ep_state(slot, dci) == 1; guard++) {
        XhciRing save = *r;
        int n = td_gather(r, td, XHCI_TD_MAX, 0);
        if (n <= 0) { *r = save; break; }
        for (int p = 0; p < XHCI_PORTS; p++) if (x->port_dev[p] == d) x->t_listen[p] = host_ns();
        uint32_t total = 0;
        for (int i = 0; i < n; i++) if (trb_type(&td[i].t) == TRB_NORMAL) total += trb_len(&td[i].t);
        uint8_t buf[64];
        int len = d->int_in(d, dci / 2, buf, (int)(total < sizeof buf ? total : sizeof buf));
        if (len < 0) { *r = save; break; }       /* NAK: the TD waits */
        td_data(td, 0, n, 1, buf, (uint32_t)len, slot, dci);
    }
    ep_sync(slot, dci);
}

/* ---- asynchronous devices (usb_pass.h, docs/USB_PASSTHROUGH.md)
 * A TD for a host device becomes one UsbXfer, handed to the device's
 * submit() and completed in xhci_poll() when the device says it is done.
 * The ring's dequeue pointer stays at the first TRB of the oldest TD in
 * flight until that one completes, so Stop Endpoint can leave it there.
 * Control, interrupt and bulk OUT endpoints have one TD in flight. Bulk
 * IN endpoints have up to XHCI_PIPE (docs/USB_PASSTHROUGH.md "Bulk IN
 * pipelining"): the TDs the guest queued go to the device one after the
 * other without waiting for each other's round trip (a webcam streaming
 * over bulk loses data while no read is pending at the real device), and
 * complete into the guest strictly in ring order. When the oldest ends in
 * an error the endpoint halts and every later TD in flight is cancelled,
 * its result thrown away (the guest's driver resets the endpoint and its
 * TDs run again from the ring), so a halted endpoint still runs nothing
 * queued behind the failed TD. Budget: XHCI_ASYNC TDs in flight, each at
 * most XHCI_ASYNC_BYTES of data and XHCI_ATD_MAX TRBs (a 1 MB bulk TD in
 * 4 KB pages has 256), at most XHCI_ASYNC_TOTAL bytes of buffers in all
 * (a TD that would pass it waits for others to complete). All of it under
 * the device lock, on a vCPU thread (doorbells, xhci_poll()) or the
 * device's receiver thread (xhci_async_run()); the buffers belong to the
 * device from submit() until x.done. */
#define XHCI_ASYNC       64
#define XHCI_PIPE        8
#define XHCI_ATD_MAX     512
#define XHCI_ASYNC_BYTES (4u << 20)
#define XHCI_ASYNC_TOTAL (64u << 20)
#define XA_WAIT          (-1)              /* xa_build(): over XHCI_ASYNC_TOTAL now, try again later */
typedef struct XhciAsync {
    UsbXfer x;
    UsbDev *dev;
    int busy;                      /* handed to dev, not yet collected */
    int dropped;                   /* cancelled: the result is thrown away */
    int phantom;                   /* read ahead, no TD yet (n 0): the guest's next TD of its length takes it */
    int slot, dci, n, st;          /* st: control, the Status TRB's index */
    uint32_t bytes;                /* x.buf's size, counted in xa_bytes */
    XhciRing next;                 /* the ring position after the TD */
    struct XhciAsync *later;       /* the next TD in flight on the same endpoint (ring order) */
    TdTrb td[XHCI_ATD_MAX];
} XhciAsync;
static XhciAsync xa[XHCI_ASYNC];
static XhciAsync *xa_ep[XHCI_SLOTS + 1][32];   /* the oldest TD in flight on each endpoint; ->later the rest */
static uint64_t xa_bytes;                      /* transfer buffers allocated now (<= XHCI_ASYNC_TOTAL) */
/* Isochronous IN endpoints of host devices (docs/USB_PASSTHROUGH.md
 * "Isochronous IN"): the device streams from the first doorbell until the
 * endpoint stops; each Isoch TD takes the next packet the device queued,
 * when there is one (no packet: the TD waits). Frame IDs and SIA are not
 * looked at: TDs are filled as packets come, in order. */
static uint8_t xiso_on[XHCI_SLOTS + 1][32];
static uint8_t xiso_buf[PASS_ISO_PKT_MAX];
#define XISO_TD_BUDGET 256                       /* TDs per endpoint per doorbell or poll; the rest from the poll */
static void xiso_stop(int slot, int dci)
{
    if (!xiso_on[slot][dci]) return;
    xiso_on[slot][dci] = 0;
    UsbDev *d = xhci.slot_dev[slot];
    if (d && d->iso_stop) d->iso_stop(d, dci / 2);
}
static volatile atom_t xa_waiting;               /* xhci_async_done() was called */
static int xa_starved;                           /* an endpoint waited for a free entry */

void xhci_async_done(void) { ATOM_XCHG(&xa_waiting, 1); kick(); }

static void xa_free(XhciAsync *a)
{
    free(a->x.buf);
    xa_bytes -= a->bytes <= xa_bytes ? a->bytes : xa_bytes;
    memset(&a->x, 0, sizeof a->x);
    a->busy = a->dropped = a->phantom = 0;
    a->bytes = 0;
    a->later = NULL;
    a->dev = NULL;
}

/* Statistics (XaStat): only IN endpoints other than the default one. */
static XaStat *xa_stat(int slot, int dci)
{
    return slot >= 1 && slot <= XHCI_SLOTS && dci >= 3 && dci <= 31 && (dci & 1) ? &xa_st[slot][dci / 2] : NULL;
}
static int xa_depth(int slot, int dci)
{
    int n = 0;
    for (const XhciAsync *a = xa_ep[slot][dci]; a; a = a->later) n++;
    return n;
}
/* After TDs completed on (slot, dci) and the next ones started: how many
 * are in flight now; none means the device has no read pending until the
 * guest queues a TD (xa_start() ends the stretch). */
static void xa_note(int slot, int dci, uint64_t now)
{
    XaStat *st = xa_stat(slot, dci);
    if (!st) return;
    int ready = 0, d = xa_pending(slot, dci, &ready);
    st->depth_sum += (uint64_t)d;
    if ((uint32_t)ready > st->ra_ready_max) st->ra_ready_max = (uint32_t)ready;
    if (!d) { st->empty++; if (!st->t_empty) st->t_empty = now ? now : 1; }
    if (xa_depth(slot, dci) >= (xra_len[slot][dci] ? XRA_DEPTH : XHCI_PIPE)) st->full++;
}

/* TD a and every one after it in its endpoint's list (already taken off
 * the list) are no longer wanted; each still completes (done) at the
 * device before xa_collect() frees its entry. */
static void xa_drop_after(XhciAsync *a)
{
    while (a) {
        XhciAsync *n = a->later;
        a->later = NULL;
        a->dropped = 1;
        if (a->dev && a->dev->cancel) a->dev->cancel(a->dev, &a->x);
        a = n;
    }
}

/* The TDs in flight on (slot, dci) are no longer wanted; with `stopped`
 * (Stop Endpoint) the oldest one's first TRB gets a Stopped event, as the
 * specification asks (the dequeue pointer stays there). */
static void xa_cancel(int slot, int dci, int stopped)
{
    if (slot < 1 || slot > XHCI_SLOTS || dci < 1 || dci > 31) return;
    xiso_stop(slot, dci);
    XhciAsync *a = xa_ep[slot][dci];
    XaStat *st = xa_stat(slot, dci);
    if (st) st->t_empty = 0;                       /* stopped: not waiting for the guest */
    if (xra_len[slot][dci]) { xra_len[slot][dci] = 0; xra_slot[slot] = 0; }   /* the stream stopped */
    if (!a) return;
    xa_ep[slot][dci] = NULL;
    if (stopped && !a->phantom) xhci_xfer_event(a->td[0].at, CC_STOPPED, trb_len(&a->td[0].t), slot, dci, 0);
    for (XhciAsync *p = a; p; p = p->later)
        if (st && p->phantom && ATOM_LOAD(&p->x.done) && p->x.actual) st->ra_lost++;
    xa_drop_after(a);
}
static void xa_cancel_slot(int slot) { for (int dci = 1; dci < 32; dci++) xa_cancel(slot, dci, 0); }
static void xa_cancel_dev(const UsbDev *d)
{
    for (int s = 1; s <= XHCI_SLOTS; s++) if (xhci.slot_dev[s] == d) xa_cancel_slot(s);
}

/* OUT data of TRBs from..to-1 into buf (max bytes), no events. */
static void td_out_copy(const TdTrb *td, int from, int to, uint8_t *buf, uint32_t max)
{
    uint32_t done = 0;
    for (int i = from; i < to && done < max; i++) {
        const Trb *t = &td[i].t;
        if (trb_type(t) != TRB_DATA && trb_type(t) != TRB_NORMAL) continue;
        uint32_t n = trb_len(t);
        if (n > max - done) n = max - done;
        if (t->ctrl & (1u << 6)) memcpy(buf + done, &t->param, n > 8 ? 8 : n);   /* immediate data */
        else xhci_read(t->param, buf + done, n);
        done += n;
    }
}

/* Fill a->x from the gathered TRBs. CC_SUCCESS, or the code to complete
 * the TD with at once. */
static int xa_build(XhciAsync *a)
{
    UsbXfer *x = &a->x;
    const Trb *t0 = &a->td[0].t;
    uint64_t out = xhci_devctx(a->slot);
    uint32_t eptype = out ? (ctx_rd(out, a->dci, 1) >> 3) & 7 : 0;
    x->interval = out ? (ctx_rd(out, a->dci, 0) >> 16) & 0xFF : 0;
    uint64_t len = 0;
    int from = 0, to = a->n;
    if (a->dci == 1) {
        if (trb_type(t0) != TRB_SETUP) return CC_TRB_ERROR;
        memcpy(x->setup, &t0->param, 8);
        x->ep = 0; x->in = (x->setup[0] & 0x80) != 0; x->type = USB_XT_CONTROL;
        len = (uint32_t)(x->setup[6] | x->setup[7] << 8);
        a->st = a->n;
        for (int i = 1; i < a->n; i++) if (trb_type(&a->td[i].t) == TRB_STATUS) { a->st = i; break; }
        from = 1; to = a->st;
    } else {
        if (eptype == 1 || eptype == 5) {
            log_once(LOG_WARN, "USB device %s: isochronous endpoints (webcams, audio) are not supported; "
                     "their transfers fail", a->dev->name ? a->dev->name : "?");
            return CC_TX_ERROR;
        }
        x->ep = a->dci / 2; x->in = a->dci & 1;
        x->type = eptype == 3 || eptype == 7 ? USB_XT_INT : USB_XT_BULK;
        for (int i = 0; i < a->n; i++) {
            int ty = trb_type(&a->td[i].t);
            if (ty == TRB_ISOCH) return CC_TX_ERROR;
            if (ty == TRB_NORMAL || ty == TRB_DATA) len += trb_len(&a->td[i].t);
        }
    }
    if (len > XHCI_ASYNC_BYTES) {
        log_once(LOG_WARN, "xHCI: a %llu-byte transfer for a host USB device is over the %u-byte limit",
                 (unsigned long long)len, XHCI_ASYNC_BYTES);
        return CC_TRB_ERROR;
    }
    if (len > XHCI_ASYNC_TOTAL - (xa_bytes < XHCI_ASYNC_TOTAL ? xa_bytes : XHCI_ASYNC_TOTAL)) return XA_WAIT;
    x->len = (uint32_t)len;
    if (len && !(x->buf = (uint8_t *)calloc(1, (size_t)len))) return CC_TX_ERROR;
    a->bytes = (uint32_t)len;
    xa_bytes += len;
    if (!x->in && len) td_out_copy(a->td, from, to, x->buf, x->len);
    return CC_SUCCESS;
}

/* The TD is finished (result cc, actual bytes): events, data, ring. */
static void xa_finish(XhciAsync *a, int cc, uint32_t actual)
{
    int slot = a->slot, dci = a->dci, n = a->n, halt = cc != CC_SUCCESS;
    UsbXfer *x = &a->x;
    if (actual > x->len) actual = x->len;
    if (dci == 1) {
        int st = a->st;
        if (trb_type(&a->td[0].t) == TRB_SETUP && (a->td[0].t.ctrl & (1u << 5)))
            xhci_xfer_event(a->td[0].at, CC_SUCCESS, 0, slot, 1, 0);
        if (!halt) {
            td_data(a->td, 1, st, x->in, x->in ? x->buf : NULL, actual, slot, 1);
            for (int i = st; i < n; i++) {       /* status stage, and an Event Data TRB after it */
                const Trb *t = &a->td[i].t;
                if (trb_type(t) == TRB_EVDATA) {
                    if (t->ctrl & (1u << 5)) xhci_xfer_event(t->param, CC_SUCCESS, 0, slot, 1, 1);
                } else if (t->ctrl & (1u << 5)) xhci_xfer_event(a->td[i].at, CC_SUCCESS, 0, slot, 1, 0);
            }
        } else xhci_xfer_event(a->td[st < n ? st : n - 1].at, cc, 0, slot, 1, 0);
    } else if (!halt) td_data(a->td, 0, n, x->in, x->in ? x->buf : NULL, actual, slot, dci);
    else {
        int k = 0;                                 /* the first data TRB: where the error happened */
        while (k < n - 1 && trb_type(&a->td[k].t) != TRB_NORMAL) k++;
        xhci_xfer_event(a->td[k].at, cc, trb_len(&a->td[k].t), slot, dci, 0);
    }
    xhci.ep[slot][dci] = a->next;
    if (halt && a->busy) ep_set_state(slot, dci, 2);   /* Halted: the driver resets it (not for a TD never sent) */
    ep_sync(slot, dci);
}

/* Bulk IN: several TDs in flight (XHCI_PIPE); every other kind one. */
static int xa_pipelined(int slot, int dci)
{
    uint64_t out = xhci_devctx(slot);
    return out && dci > 1 && (dci & 1) && ((ctx_rd(out, dci, 1) >> 3) & 7) == 6;
}

/* ---- read-ahead on a webcam's bulk IN stream (docs/USB_PASSTHROUGH.md
 * "Bulk IN read-ahead"). The guest's uvcvideo keeps only 5 TDs queued; a
 * camera reads a frame out in a burst (the owner's: ~100 KB in ~18 ms) and
 * drops what finds no read pending, so any guest delay of a few ms in a
 * burst loses the frame. After the guest commits a UVC streaming format
 * (VS_COMMIT_CONTROL SET_CUR succeeded on the slot) and the first TD on a
 * bulk IN endpoint completes, its length L is the endpoint's read-ahead
 * size: up to XRA_DEPTH reads of L bytes are kept at the device whatever
 * the guest has queued ("phantom" entries, no TD yet). Each TD the guest
 * queues takes the oldest phantom, in order, when its length is L (the
 * same read the device would have answered); any other TD, or a stop,
 * ends the read-ahead and the data read ahead is dropped (counted). Ended
 * by Stop Endpoint, Set TR Dequeue Pointer, Configure Endpoint, a reset,
 * SET_INTERFACE or CLEAR_FEATURE(ENDPOINT_HALT) on the slot; started again
 * only by the next commit. The guest decides all of this for its own
 * device: the worst it can do is mangle that device's data. */
#define XRA_MAX_LEN (64u << 10)

/* Drop the phantoms (entries with no TD yet) at the end of (slot, dci)'s
 * list and end its read-ahead. */
static void xra_stop(int slot, int dci)
{
    XhciAsync *keep = NULL, *a = xa_ep[slot][dci];
    XaStat *st = xa_stat(slot, dci);
    xra_len[slot][dci] = 0;
    xra_slot[slot] = 0;                            /* again only after the next commit */
    while (a && !a->phantom) { keep = a; a = a->later; }
    if (!a) return;
    if (keep) keep->later = NULL; else xa_ep[slot][dci] = NULL;
    for (XhciAsync *p = a; p; p = p->later)
        if (st && ATOM_LOAD(&p->x.done) && p->x.actual) st->ra_lost++;
    xa_drop_after(a);
}
static void xra_stop_slot(int slot)
{
    xra_slot[slot] = 0;
    for (int dci = 3; dci < 32; dci += 2) if (xra_len[slot][dci]) xra_stop(slot, dci);
}
/* A control TD completed successfully: a UVC commit arms the slot; an
 * alternate setting or an endpoint's halt cleared ends its read-ahead. */
static void xra_control(int slot, const uint8_t *s)
{
    uint16_t len = (uint16_t)(s[6] | s[7] << 8);
    if (s[0] == 0x21 && s[1] == 0x01 && s[3] == 0x02 && len >= 26) xra_slot[slot] = 1;   /* SET_CUR VS_COMMIT_CONTROL */
    else if ((s[0] == 0x01 && s[1] == 0x0B) || (s[0] == 0x02 && s[1] == 0x01)) xra_stop_slot(slot);
}
/* Entries on (slot, dci) whose read is still at the device, and phantoms
 * already answered (data ready for the guest's next TDs). */
static int xa_pending(int slot, int dci, int *ready)
{
    int n = 0, r = 0;
    for (const XhciAsync *a = xa_ep[slot][dci]; a; a = a->later) {
        if (!ATOM_LOAD(&a->x.done)) n++;
        else if (a->phantom) r++;
    }
    if (ready) *ready = r;
    return n;
}
static XhciAsync *xa_entry(void)
{
    for (int i = 0; i < XHCI_ASYNC; i++) if (!xa[i].busy) return &xa[i];
    return NULL;
}
/* The guest queued a TD (it is submitted now, or took a phantom): ends a
 * stretch with nothing pending (statistics). */
static void xa_note_start(int slot, int dci, int depth)
{
    XaStat *st = xa_stat(slot, dci);
    if (!st) return;
    if ((uint32_t)depth > st->depth_max) st->depth_max = (uint32_t)depth;
    if (st->t_empty) {
        uint64_t gap = host_ns() - st->t_empty;
        st->empty_ns += gap;
        if (gap > st->empty_max) st->empty_max = gap;
        st->t_empty = 0;
    }
}

/* One more phantom read at the end of (slot, dci)'s list (tail, depth
 * entries) while reading ahead and under XRA_DEPTH: 1 = submitted. */
static int xra_topup(int slot, int dci, UsbDev *d, XhciAsync *tail, int depth)
{
    uint32_t L = xra_len[slot][dci];
    if (!L || depth >= XRA_DEPTH) return 0;
    if (L > XHCI_ASYNC_TOTAL - (xa_bytes < XHCI_ASYNC_TOTAL ? xa_bytes : XHCI_ASYNC_TOTAL)) return 0;
    XhciAsync *a = xa_entry();
    if (!a) return 0;
    memset(&a->x, 0, sizeof a->x);
    a->slot = slot; a->dci = dci; a->dev = d; a->dropped = 0; a->later = NULL;
    a->n = 0;
    uint64_t out = xhci_devctx(slot);
    a->x.ep = dci / 2; a->x.in = 1; a->x.type = USB_XT_BULK; a->x.len = L;
    a->x.interval = out ? (ctx_rd(out, dci, 0) >> 16) & 0xFF : 0;
    if (!(a->x.buf = (uint8_t *)calloc(1, L))) return 0;
    a->bytes = L; xa_bytes += L;
    a->busy = 1; a->phantom = 1;
    if (tail) tail->later = a; else xa_ep[slot][dci] = a;
    if (d->submit(d, &a->x)) return 1;
    if (tail) tail->later = NULL; else xa_ep[slot][dci] = NULL;
    xa_free(a);
    return 0;
}

/* Start TDs on (slot, dci) while the endpoint runs and it has room: none
 * in flight, or fewer than XHCI_PIPE (XRA_DEPTH while reading ahead) on a
 * bulk IN endpoint. A TD after others completes only in ring order, so
 * one that cannot start (no entry, over a budget, refused, malformed) is
 * left on the ring until it is the oldest; only then does it fail at
 * once. While reading ahead, the guest's new TDs first take the waiting
 * phantoms; then phantoms are added up to XRA_DEPTH. */
static void xa_start(int slot, int dci)
{
    Xhci *x = &xhci;
    for (int guard = 0; guard < 64; guard++) {
        UsbDev *d = x->slot_dev[slot];
        if (!d || !d->submit || ep_state(slot, dci) != 1) return;
        XhciAsync *head = xa_ep[slot][dci], *tail = head, *bound = NULL, *ph = NULL;
        int depth = 0;
        for (XhciAsync *e = head; e; e = e->later) {
            depth++;
            tail = e;
            if (e->phantom) { if (!ph) ph = e; }
            else bound = e;
        }
        if (ph) {                                  /* the guest's next TD takes the oldest phantom */
            XhciRing p = bound ? bound->next : x->ep[slot][dci];
            int n = td_gather(&p, ph->td, XHCI_ATD_MAX, 0);
            if (!n) {                              /* no TD yet: the phantoms keep reading, one more maybe */
                if (xra_topup(slot, dci, d, tail, depth)) continue;
                return;
            }
            uint64_t len = 0;
            int ok = n > 0;
            for (int i = 0; ok && i < n; i++) {
                int ty = trb_type(&ph->td[i].t);
                if (ty == TRB_ISOCH) ok = 0;
                if (ty == TRB_NORMAL || ty == TRB_DATA) len += trb_len(&ph->td[i].t);
            }
            if (!ok || len != ph->x.len) {         /* not the read made ahead: drop them, run it as usual */
                xra_stop(slot, dci);
                continue;
            }
            ph->n = n; ph->next = p; ph->phantom = 0;
            if (ATOM_LOAD(&ph->x.done)) ph->x.t_ans = host_ns();   /* waited for the guest, not for vslop (stat) */
            XaStat *st = xa_stat(slot, dci);
            if (st) st->ra_bound++;
            xa_note_start(slot, dci, depth);
            continue;
        }
        int limit = xra_len[slot][dci] ? XRA_DEPTH : xa_pipelined(slot, dci) ? XHCI_PIPE : 1;
        if (head && (depth >= limit || !xa_pipelined(slot, dci))) return;
        XhciAsync *a = xa_entry();
        if (!a) { xa_starved = 1; return; }
        XhciRing p = tail ? tail->next : x->ep[slot][dci];
        int n = td_gather(&p, a->td, XHCI_ATD_MAX, dci == 1);
        if (!n) {                                  /* the guest has nothing more queued: read ahead */
            if (xra_topup(slot, dci, d, tail, depth)) continue;
            return;
        }
        a->slot = slot; a->dci = dci; a->dev = d; a->dropped = 0; a->later = NULL; a->phantom = 0;
        if (n < 0) {                               /* longer than we take: halt with a TRB Error */
            if (head) return;                      /* once it is the oldest */
            log_once(LOG_WARN, "xHCI: a TD of more than %d TRBs for a host USB device: endpoint halted", XHCI_ATD_MAX);
            xhci_xfer_event(x->ep[slot][dci].deq, CC_TRB_ERROR, 0, slot, dci, 0);
            ep_set_state(slot, dci, 2);
            ep_sync(slot, dci);
            return;
        }
        a->n = n; a->next = p;
        memset(&a->x, 0, sizeof a->x);
        int cc = xa_build(a);
        if (cc == XA_WAIT) { xa_starved = 1; return; }   /* buffers over budget: again when one is freed */
        if (cc == CC_SUCCESS) {
            a->busy = 1;
            if (tail) tail->later = a; else xa_ep[slot][dci] = a;
            if (d->submit(d, &a->x)) {
                xa_note_start(slot, dci, depth + 1);
                continue;                          /* bulk IN: the next one may go too */
            }
            if (tail) tail->later = NULL; else xa_ep[slot][dci] = NULL;
            cc = CC_TX_ERROR;
        }
        if (head) {                                /* not the oldest: it waits on the ring */
            xa_free(a);
            return;
        }
        xa_finish(a, cc, 0);
        xa_free(a);
    }
}

/* Complete the TDs at the front of (slot, dci)'s list that are done, in
 * ring order (a phantom waits for the guest's TD); an error halts the
 * endpoint and drops the rest. Returns how many went into the guest. */
static int xa_drain(int slot, int dci, uint64_t now)
{
    Xhci *x = &xhci;
    XhciAsync *a;
    XaStat *xs = xa_stat(slot, dci);
    int n = 0;
    while ((a = xa_ep[slot][dci]) && !a->phantom && ATOM_LOAD(&a->x.done)) {
        xa_ep[slot][dci] = a->later;
        a->later = NULL;
        int cc = CC_TX_ERROR, live = x->slot_on[slot] && x->slot_dev[slot] == a->dev && ep_state(slot, dci) == 1;
        if (live) {
            int st = a->x.status;
            cc = st == USB_XS_OK ? CC_SUCCESS : st == USB_XS_STALL ? CC_STALL : CC_TX_ERROR;
            xa_finish(a, cc, a->x.actual);
            n++;
            if (cc == CC_SUCCESS && dci == 1) xra_control(slot, a->x.setup);
            else if (cc == CC_SUCCESS && xra_slot[slot] && !xra_len[slot][dci] && xa_pipelined(slot, dci) &&
                     a->x.len && a->x.len <= XRA_MAX_LEN)
                xra_len[slot][dci] = xra_last[slot][dci] = a->x.len;   /* a committed stream's first TD: read ahead from now */
            if (xs) {
                uint64_t us = a->x.t_ans && now > a->x.t_ans ? (now - a->x.t_ans) / 1000 : 0;
                int b = 0;
                while (us && b < XA_HIST - 1) { us >>= 1; b++; }
                if (a->x.t_ans && now > a->x.t_ans && (now - a->x.t_ans) / 1000 > xs->lat_max) xs->lat_max = (now - a->x.t_ans) / 1000;
                xs->lat[b]++;
                xs->tds++;
            }
        }
        xa_free(a);
        if (!live || cc != CC_SUCCESS) {           /* halted or gone: nothing behind it runs */
            XhciAsync *rest = xa_ep[slot][dci];
            xa_ep[slot][dci] = NULL;
            xra_len[slot][dci] = 0;
            for (XhciAsync *p = rest; p; p = p->later)
                if (xs && p->phantom && ATOM_LOAD(&p->x.done) && p->x.actual) xs->ra_lost++;
            xa_drop_after(rest);
        }
    }
    return n;
}

/* Complete what is done on (slot, dci) and start what can start, until
 * neither moves (a phantom the guest's TD just took may be done already). */
static void xa_service(int slot, int dci, uint64_t now)
{
    for (int g = 0; g < 8; g++) {
        int n = xa_drain(slot, dci, now);
        if (xhci.slot_on[slot]) xa_start(slot, dci);
        if (n) xa_note(slot, dci, now);
        XhciAsync *h = xa_ep[slot][dci];
        if (!h || h->phantom || !ATOM_LOAD(&h->x.done)) return;
    }
    ATOM_XCHG(&xa_waiting, 1);                     /* more: from the next run or poll */
}

/* Finished transfers (vCPU thread, xhci_poll(); the receiver thread,
 * xhci_async_run()). */
static void xa_collect(void)
{
    Xhci *x = &xhci;
    for (int i = 0; i < XHCI_ASYNC; i++) {
        XhciAsync *a = &xa[i];
        if (!a->busy || !ATOM_LOAD(&a->x.done)) continue;
        int slot = a->slot, dci = a->dci;
        if (a->dropped) { xa_free(a); if (x->slot_on[slot]) xa_start(slot, dci); }
        else if (!a->phantom) xa_service(slot, dci, host_ns());   /* frees a once every TD before it is done */
    }
    if (xa_starved) {                              /* an entry is free again: endpoints that waited for one */
        xa_starved = 0;
        for (int s = 1; s <= XHCI_SLOTS; s++)
            if (x->slot_on[s] && x->slot_dev[s] && x->slot_dev[s]->submit)
                for (int dci = 1; dci < 32; dci++)
                    if (ep_state(s, dci) == 1 && !(x->slot_dev[s]->iso_take && xiso_is(s, dci))) xa_start(s, dci);
    }
}

/* Isochronous IN on (slot, dci) for a host device. */
static int xiso_is(int slot, int dci)
{
    uint64_t out = xhci_devctx(slot);
    return out && (dci & 1) && ((ctx_rd(out, dci, 1) >> 3) & 7) == 5;
}
static int xiso_begin(int slot, int dci, UsbDev *d)
{
    uint64_t out = xhci_devctx(slot);
    uint32_t dw0 = ctx_rd(out, dci, 0), dw1 = ctx_rd(out, dci, 1), dw4 = ctx_rd(out, dci, 4);
    uint32_t esit = (dw4 >> 16) | (dw0 >> 24) << 16;
    uint32_t pkt = esit ? esit : (dw1 >> 16) * (((dw1 >> 8) & 0xFF) + 1) * (((dw0 >> 8) & 3) + 1);
    uint32_t exp = (dw0 >> 16) & 0xFF;            /* period 2^exp x 125 us */
    if (exp > 15) exp = 15;
    uint32_t interval = d->speed == 1 ? 1u << (exp >= 3 ? exp - 3 : 0) : 1u << exp;   /* full speed: frames */
    if (!d->iso_start(d, dci / 2, pkt, interval)) {
        log_once(LOG_WARN, "USB device %s: isochronous IN endpoint %d (%u-byte packets) refused; its transfers fail",
                 d->name ? d->name : "?", dci / 2, (unsigned)pkt);
        return 0;
    }
    xiso_on[slot][dci] = 1;
    return 1;
}
static void xiso_run(int slot, int dci)
{
    Xhci *x = &xhci;
    UsbDev *d = x->slot_dev[slot];
    XhciRing *r = &x->ep[slot][dci];
    TdTrb td[XHCI_TD_MAX];
    if (!d || !d->iso_take || ep_state(slot, dci) != 1) return;
    if (!xiso_on[slot][dci] && !xiso_begin(slot, dci, d)) {   /* refused: fail the TDs there are, bounded */
        for (int n = 0; n < XISO_TD_BUDGET; n++) {
            int k = td_gather(r, td, XHCI_TD_MAX, 0);
            if (k <= 0) break;
            xhci_xfer_event(td[k - 1].at, CC_TX_ERROR, 0, slot, dci, 0);
        }
        ep_sync(slot, dci);
        return;
    }
    int n = 0;
    for (; n < XISO_TD_BUDGET; n++) {
        XhciRing save = *r;
        int k = td_gather(r, td, XHCI_TD_MAX, 0);
        if (k == 0) { *r = save; break; }
        if (k < 0) {                               /* more TRBs than a TD may have: TRB Error, halted */
            *r = save;
            xhci_xfer_event(r->deq, CC_TRB_ERROR, 0, slot, dci, 0);
            ep_set_state(slot, dci, 2);
            break;
        }
        uint64_t cap = 0;
        for (int i = 0; i < k; i++) {
            int ty = trb_type(&td[i].t);
            if (ty == TRB_ISOCH || ty == TRB_NORMAL) cap += trb_len(&td[i].t);
        }
        uint32_t len = 0;
        if (!d->iso_take(d, dci / 2, xiso_buf, cap < sizeof xiso_buf ? (uint32_t)cap : (uint32_t)sizeof xiso_buf, &len)) {
            *r = save;                             /* no packet yet: the TD waits for the next one */
            break;
        }
        td_data(td, 0, k, 1, xiso_buf, len, slot, dci);
    }
    if (n == XISO_TD_BUDGET) { ATOM_XCHG(&xa_waiting, 1); kick(); }   /* more to do: continue from the poll */
    ep_sync(slot, dci);
}
static void xiso_poll(void)
{
    for (int s = 1; s <= XHCI_SLOTS; s++)
        if (xhci.slot_on[s])
            for (int dci = 3; dci < 32; dci += 2) if (xiso_on[s][dci]) xiso_run(s, dci);
}

/* A device's thread, no lock held (dev_xhci.h). Under the device lock as
 * every device's work is: the guest memory written here is mapped while
 * the lock is held (machine_reset() unmaps it under the lock too), and
 * the interrupt goes through pci_irq(), as the AHCI worker's does. */
void xhci_async_run(void)
{
    LOCK();
    if (g_usb && !xa_running) {
        ATOM_XCHG(&xa_waiting, 0);
        xa_running = 1;
        xa_collect();
        xiso_poll();
        xa_running = 0;
    } else ATOM_XCHG(&xa_waiting, 1);              /* (never nests; if it did, the poll takes it) */
    UNLOCK();
}

/* The latency bucket that p (0-1) of the samples are below: its top, in us. */
static uint64_t xa_pct(const uint32_t *h, uint64_t n, double p)
{
    uint64_t want = (uint64_t)((double)n * p), seen = 0;
    for (int b = 0; b < XA_HIST; b++) {
        seen += h[b];
        if (seen > want || b == XA_HIST - 1) return 1ull << b;
    }
    return 0;
}
void xhci_async_stat(const UsbDev *d, const char *name, char *o, size_t n)
{
    size_t k = 0;
    if (n) o[0] = 0;
    for (int sl = 1; sl <= XHCI_SLOTS; sl++) {
        if (!xhci.slot_on[sl] || xhci.slot_dev[sl] != d) continue;
        for (int dci = 3; dci < 32 && k < n; dci += 2) {
            const XaStat *st = &xa_st[sl][dci / 2];
            if (!st->tds) continue;
            uint64_t now = host_ns(), cur = st->t_empty && now > st->t_empty ? now - st->t_empty : 0;
            int w = snprintf(o + k, n - k, "usb device %s ep %d in: %llu TDs, in flight after a completion avg %.1f, "
                             "most %u (limit %d); device answer to guest event p50 <= %llu us, p99 <= %llu us, most %llu us; "
                             "no TD left in flight %llu times (the guest had none queued: %.1f ms in all, longest %.1f ms%s), "
                             "limit reached %llu times; read ahead %s%u-byte reads: %llu TDs took one, most %u answered "
                             "and waiting, %llu dropped\n",
                             name, dci / 2, (unsigned long long)st->tds, (double)st->depth_sum / (double)st->tds,
                             (unsigned)st->depth_max, xra_len[sl][dci] ? XRA_DEPTH : xa_pipelined(sl, dci) ? XHCI_PIPE : 1,
                             (unsigned long long)xa_pct(st->lat, st->tds, 0.5), (unsigned long long)xa_pct(st->lat, st->tds, 0.99),
                             (unsigned long long)st->lat_max,
                             (unsigned long long)st->empty, (double)(st->empty_ns + cur) / 1e6,
                             (double)(st->empty_max > cur ? st->empty_max : cur) / 1e6, cur ? ", waiting now" : "",
                             (unsigned long long)st->full, xra_len[sl][dci] ? "on, " : "off, last ", (unsigned)xra_last[sl][dci],
                             (unsigned long long)st->ra_bound, (unsigned)st->ra_ready_max, (unsigned long long)st->ra_lost);
            if (w < 0) return;
            k += (size_t)w;
        }
    }
    if (k >= n && n) o[n - 1] = 0;
}

/* ---- hot-plug: requests from any thread, carried out in xhci_poll() */
static UsbDev *xhci_want[XHCI_PORTS];             /* under the lock */
static unsigned xhci_want_gen[XHCI_PORTS], xhci_have_gen[XHCI_PORTS];
static volatile atom_t xhci_plug_waiting;

int xhci_plug(UsbDev *d, int on)
{
    LOCK();
    int port = -1;
    for (int p = 2; p < XHCI_PORTS && port < 0; p++) if (xhci_want[p] == d) port = p;
    if (on && port < 0) {
        int lo = d->speed == 4 ? 4 : 2, hi = d->speed == 4 ? XHCI_PORTS : 4;
        for (int p = lo; p < hi && port < 0; p++) if (!xhci_want[p]) port = p;
        if (port >= 0) { xhci_want[port] = d; xhci_want_gen[port]++; }
    } else if (!on && port >= 0) { xhci_want[port] = NULL; xhci_want_gen[port]++; }
    UNLOCK();
    ATOM_XCHG(&xhci_plug_waiting, 1);
    kick();
    return port;
}
static void xhci_plug_sync(void)
{
    Xhci *x = &xhci;
    for (int p = 2; p < XHCI_PORTS; p++) {
        if (x->port_dev[p] == xhci_want[p] && xhci_have_gen[p] == xhci_want_gen[p]) continue;
        xhci_have_gen[p] = xhci_want_gen[p];
        UsbDev *old = x->port_dev[p];
        if (old) {                                 /* unplugged: its slots lose their device */
            for (int s = 1; s <= XHCI_SLOTS; s++)
                if (x->slot_dev[s] == old) { xa_cancel_slot(s); x->slot_dev[s] = NULL; }
            x->port_dev[p] = NULL;
            x->portsc[p] = 1u << 9 | 5u << 5 | 1u << 17;   /* powered, RxDetect, CSC (CCS and PED 0) */
            xhci_port_change(p);
        }
        if (xhci_want[p]) {
            x->port_dev[p] = xhci_want[p];
            uint32_t keep = x->portsc[p] & 1u << 17;
            xhci_port_init(p);
            x->portsc[p] |= keep;
            xhci_port_change(p);
        }
    }
}

static void xhci_doorbell(int slot, uint32_t v)
{
    Xhci *x = &xhci;
    if (!(x->usbcmd & 1)) return;
    if (!slot) { x->crr = 1; xhci_commands(); return; }
    if (slot > XHCI_SLOTS || !x->slot_on[slot]) return;
    int dci = (int)(v & 0xFF);
    if (dci < 1 || dci > 31 || !xhci_devctx(slot)) return;   /* no output context: no endpoints */
    if (ep_state(slot, dci) == 3) ep_set_state(slot, dci, 1);   /* ringing restarts a stopped endpoint */
    if (x->slot_dev[slot] && x->slot_dev[slot]->submit) {   /* a host device */
        if (x->slot_dev[slot]->iso_take && xiso_is(slot, dci)) xiso_run(slot, dci);
        else xa_service(slot, dci, host_ns());
        return;
    }
    if (dci == 1) xhci_control(slot);
    else if (dci & 1) xhci_int_in(slot, dci);
    else {                                       /* OUT endpoints: nothing here has one */
        Trb t; uint64_t at;
        XhciRing *r = &x->ep[slot][dci];
        /* SECURITY.md SEC-004: a ring of one Normal TRB followed by a Link
         * TRB back to it (no cycle-bit toggle) never gives ring_peek() a
         * mismatch to stop on. Bounded like every other ring walk in this
         * file (the command ring above is 256 per doorbell too). */
        for (int n = 0; n < 256 && ring_peek(r, &t, &at); n++) {
            r->deq = at + 16;
            if (t.ctrl & (1u << 5)) xhci_xfer_event(at, CC_TX_ERROR, trb_len(&t), slot, dci, 0);
        }
        ep_sync(slot, dci);
    }
}

/* Host input arrived: deliver waiting reports (vCPU thread, machine_poll()). */
void xhci_poll(void)
{
    Xhci *x = &xhci;
    if (!g_usb) return;
    if (ATOM_XCHG(&xhci_plug_waiting, 0)) xhci_plug_sync();
    if (!xa_running && ATOM_XCHG(&xa_waiting, 0)) { xa_running = 1; xa_collect(); xiso_poll(); xa_running = 0; }
    if (!ATOM_XCHG(&xhci_input_waiting, 0) || !(x->usbcmd & 1)) return;
    for (int s = 1; s <= XHCI_SLOTS; s++) {
        if (!x->slot_on[s] || !x->slot_dev[s] || x->slot_dev[s]->submit) continue;
        for (int dci = 3; dci < 32; dci += 2)
            if (ep_state(s, dci) == 1) xhci_int_in(s, dci);
    }
}
void xhci_input(void) { ATOM_XCHG(&xhci_input_waiting, 1); kick(); }

/* Is the guest reading this device right now (an interrupt TD waited on it
 * within the last second)? Decides where host keys and the pointer go. */
static int xhci_listening(const UsbDev *d)
{
    if (!g_usb || !(xhci.usbcmd & 1)) return 0;
    /* A guest driver keeps a transfer queued on the interrupt endpoint and
     * waits: an endpoint in the Running state counts as reading, however
     * long ago the last report went. */
    for (int s = 1; s <= XHCI_SLOTS; s++) {
        if (!xhci.slot_on[s] || xhci.slot_dev[s] != d || !d->config) continue;
        for (int dci = 3; dci < 32; dci += 2)
            if (ep_state(s, dci) == 1) return 1;
    }
    for (int p = 0; p < XHCI_PORTS; p++)
        if (xhci.port_dev[p] == d && xhci.t_listen[p] && host_ns() - xhci.t_listen[p] < 1000000000ull)
            return d->config != 0;
    return 0;
}
int usb_kbd_active(void) { LOCK(); int a = xhci_listening(&usb_kbd.u); UNLOCK(); return a; }
/* kbd_push(): a key for the USB keyboard instead, while the guest reads it? */
int usb_kbd_take(uint16_t key)
{
    if (!g_usb || !usb_kbd_active()) return 0;
    usb_kbd_keyword(key);
    return 1;
}
int usb_tablet_active(void) { LOCK(); int a = xhci_listening(&usb_tablet.u); UNLOCK(); return a; }

/* ---- registers */
static void xhci_reset_regs(void)
{
    Xhci *x = &xhci;
    x->usbcmd = 0; x->usbsts = 1;                /* HCHalted */
    x->dnctrl = 0; x->config = 0; x->dcbaap = 0;
    memset(&x->cr, 0, sizeof x->cr); x->crr = 0;
    for (int s = 1; s <= XHCI_SLOTS; s++) xa_cancel_slot(s);
    x->iman = 0; x->imod = 4000; x->erstsz = 0; x->erstba = 0; x->erdp = 0;
    x->er_seg_base = x->er_enq = 0; x->er_seg_size = x->er_seg = x->er_idx = 0; x->er_pcs = 1;
    memset(x->slot_on, 0, sizeof x->slot_on);
    memset(x->slot_dev, 0, sizeof x->slot_dev);
    memset(x->t_listen, 0, sizeof x->t_listen);
    for (int p = 0; p < XHCI_PORTS; p++) {
        if (x->port_dev[p] && x->port_dev[p]->reset) x->port_dev[p]->reset(x->port_dev[p]);
        xhci_port_init(p);
    }
    if (x->pci) pci_irq(x->pci, 0);
}

static uint32_t xhci_rd32(uint32_t off)
{
    Xhci *x = &xhci;
    if (off < XHCI_OP) {
        switch (off) {
        case 0x00: return 0x01000000u | XHCI_OP;            /* HCIVERSION 1.0, CAPLENGTH */
        case 0x04: return (uint32_t)XHCI_PORTS << 24 | 1u << 8 | XHCI_SLOTS;   /* HCSPARAMS1: ports, 1 interrupter, slots */
        case 0x08: return 4u << 4 | 1;                       /* HCSPARAMS2: ERST max 2^4, IST 1 */
        case 0x0C: return 0;                                 /* HCSPARAMS3: exit latencies */
        case 0x10: return (uint32_t)(XHCI_EXTCAP / 4) << 16 | 1u << 7 | 1;   /* HCCPARAMS1: xECP, NSS, AC64 */
        case 0x14: return XHCI_DB;
        case 0x18: return XHCI_RT;
        default: return 0;                                   /* HCCPARAMS2 */
        }
    }
    if (off < XHCI_OP + 0x400) {
        switch (off - XHCI_OP) {
        case 0x00: return x->usbcmd;
        case 0x04: return x->usbsts;
        case 0x08: return 1;                                 /* PAGESIZE: 4 KB */
        case 0x14: return x->dnctrl;
        case 0x18: return x->crr ? 8 : 0;                    /* CRCR: only CRR reads back */
        case 0x1C: return 0;
        case 0x30: return (uint32_t)x->dcbaap;
        case 0x34: return (uint32_t)(x->dcbaap >> 32);
        case 0x38: return x->config;
        }
        return 0;
    }
    if (off < XHCI_OP + 0x400 + 0x10 * XHCI_PORTS) {
        int p = (int)(off - XHCI_OP - 0x400) / 0x10;
        if ((off & 0xF) == 0) return x->portsc[p];
        return 0;
    }
    if (off >= XHCI_EXTCAP && off < XHCI_EXTCAP + 0x20) {   /* supported protocol capabilities */
        switch (off - XHCI_EXTCAP) {
        case 0x00: return 0x02000000u | 4u << 8 | 2;          /* USB 2.0, next in 4 dwords */
        case 0x04: return 0x20425355u;                       /* "USB " */
        case 0x08: return 4u << 8 | 1;                       /* ports 1-4 */
        case 0x10: return 0x03000000u | 2;                   /* USB 3.0, last */
        case 0x14: return 0x20425355u;
        case 0x18: return 4u << 8 | 5;                       /* ports 5-8 */
        }
        return 0;
    }
    if (off >= XHCI_RT && off < XHCI_RT + 0x40) {
        switch (off - XHCI_RT) {
        case 0x00: return (uint32_t)(host_ns() / 125000) & 0x3FFF;   /* MFINDEX: 125 us microframes */
        case 0x20: return x->iman;
        case 0x24: return x->imod;
        case 0x28: return x->erstsz;
        case 0x30: return (uint32_t)x->erstba;
        case 0x34: return (uint32_t)(x->erstba >> 32);
        case 0x38: return (uint32_t)x->erdp;
        case 0x3C: return (uint32_t)(x->erdp >> 32);
        }
        return 0;
    }
    return 0;                                                /* doorbells read 0 */
}

void xhci_wr32(uint32_t off, uint32_t v)
{
    Xhci *x = &xhci;
    if (off >= XHCI_OP && off < XHCI_OP + 0x400) {
        switch (off - XHCI_OP) {
        case 0x00: {
            if (v & 2) { xhci_reset_regs(); return; }        /* HCRST */
            uint32_t was = x->usbcmd;
            x->usbcmd = v & 0x2F0D;
            if ((v & 1) && !(was & 1)) x->usbsts &= ~1u;     /* run */
            if (!(v & 1) && (was & 1)) { x->usbsts |= 1; x->crr = 0; }   /* stop */
            if ((v & 4) && !(was & 4)) xhci_irq_enabled();
            xhci_irq_update();
            return; }
        case 0x04: x->usbsts &= ~(v & 0x041C); xhci_irq_update(); return;   /* HSE, EINT, PCD, SRE: write 1 to clear */
        case 0x14: x->dnctrl = v & 0xFFFF; return;
        case 0x18:                                           /* CRCR low */
            if (x->crr) {
                if (v & 6) {                                 /* CS or CA: stop the ring */
                    x->crr = 0;
                    xhci_cmd_done(x->cr.deq, CC_CMD_RING_STOPPED, 0);
                }
                return;
            }
            x->cr.deq = (x->cr.deq & ~0xFFFFFFFFull) | (v & ~0x3Fu);
            x->cr.ccs = (int)(v & 1);
            return;
        case 0x1C: if (!x->crr) x->cr.deq = (x->cr.deq & 0xFFFFFFFFull) | (uint64_t)v << 32; return;
        case 0x30: x->dcbaap = (x->dcbaap & ~0xFFFFFFFFull) | (v & ~0x3Fu); return;
        case 0x34: x->dcbaap = (x->dcbaap & 0xFFFFFFFFull) | (uint64_t)v << 32; return;
        case 0x38: x->config = v & 0xFF; return;
        }
        return;
    }
    if (off >= XHCI_OP + 0x400 && off < XHCI_OP + 0x400 + 0x10 * XHCI_PORTS) {
        if ((off & 0xF) == 0) xhci_port_write((int)(off - XHCI_OP - 0x400) / 0x10, v);
        return;
    }
    if (off >= XHCI_RT && off < XHCI_RT + 0x40) {
        switch (off - XHCI_RT) {
        case 0x20:                                           /* IMAN: IP is write-1-to-clear */
            {
                uint32_t was = x->iman;
                x->iman = (x->iman & ~2u & ~(v & 1)) | (v & 2);
                if ((v & 2) && !(was & 2)) xhci_irq_enabled();
            }
            xhci_irq_update();
            return;
        case 0x24: x->imod = v; return;
        case 0x28: x->erstsz = v & 0xFFFF; if (x->erstsz > 16) x->erstsz = 16; return;
        case 0x30: x->erstba = (x->erstba & ~0xFFFFFFFFull) | (v & ~0x3Fu); xhci_er_init(); return;
        case 0x34: x->erstba = (x->erstba & 0xFFFFFFFFull) | (uint64_t)v << 32; xhci_er_init(); return;
        case 0x38: case 0x3C: {
            uint64_t n = off == XHCI_RT + 0x38 ? (x->erdp & ~0xFFFFFFFFull) | v
                                                : (x->erdp & 0xFFFFFFFFull) | (uint64_t)v << 32;
            uint64_t ehb = x->erdp & 8;
            if (off == XHCI_RT + 0x38 && (v & 8)) ehb = 0;   /* EHB: write 1 to clear */
            x->erdp = (n & ~0xFull) | (n & 7) | ehb;
            /* events the guest has not read yet: interrupt again. A 64-bit
             * pointer comes as two writes, low half first (Linux): after the
             * low one the high half is still the old one, so compare only
             * the low 32 bits there, and the whole pointer after the high
             * one. Comparing it all after the low write saw a ring above
             * 4 GB as unread events, set Event Handler Busy for nothing, and
             * no event interrupted again (owner's Ubuntu 22.04, 2026-12-17). */
            int unread = off == XHCI_RT + 0x38 ? ((uint32_t)x->erdp & ~0xFu) != ((uint32_t)x->er_enq & ~0xFu)
                                               : (x->erdp & ~0xFull) != x->er_enq;
            if (!ehb && x->er_seg_size && unread) {
                x->erdp |= 8; x->iman |= 1; xhci_irq_update();
            }
            return; }
        }
        return;
    }
    if (off >= XHCI_DB && off < XHCI_DB + 4 * (XHCI_SLOTS + 1)) xhci_doorbell((int)(off - XHCI_DB) / 4, v);
}

static uint64_t xhci_mmio_rd(void *ctx, uint64_t a, int sz)
{
    (void)ctx;
    uint32_t off = (uint32_t)(a - xhci.base);
    if (sz == 8) return xhci_rd32(off) | (uint64_t)xhci_rd32(off + 4) << 32;
    uint32_t v = xhci_rd32(off & ~3u) >> (8 * (off & 3));
    return sz == 4 ? v : v & ((1u << (8 * sz)) - 1);
}
static void xhci_mmio_wr(void *ctx, uint64_t a, int sz, uint64_t v)
{
    (void)ctx;
    uint32_t off = (uint32_t)(a - xhci.base);
    if (xhci_dbg()) fprintf(stderr, "xhci: write +%X size %d value %llX\n", (unsigned)off, sz, (unsigned long long)v);
    if (sz == 8) { xhci_wr32(off, (uint32_t)v); xhci_wr32(off + 4, (uint32_t)(v >> 32)); }
    else if (sz == 4) xhci_wr32(off, (uint32_t)v);
    /* narrower writes: no register here takes them */
}

/* ---- PCI */
static void xhci_cfg_written(PciFn *f)
{
    uint64_t a = pci_bar_addr(f, 0);
    xhci.base = a;
    if (a) bus_move_mmio(xhci.mmio, a, a + XHCI_BAR - 1);
    else bus_move_mmio(xhci.mmio, 1, 0);
    pci_irq(f, f->irq_level);                    /* re-evaluate INTx (interrupt disable bit) */
}

static void xhci_pci_add(void)
{
    PciFn *f = pci_fn_new(XHCI_SLOT, 0, 0x1B36, 0x000D, 0x0C033001u, 0x00);   /* class 0C0330, revision 1 */
    for (int i = 0x40; i < 0x100; i++) f->wmask[i] = 0;
    pci_put16(f, 0x2C, 0x1AF4); pci_put16(f, 0x2E, 0x1100);   /* subsystem, as QEMU's */
    pci_bar_mem(f, 0, XHCI_BAR, 1, 0);
    f->cfg[0x3D] = 1;                            /* INTA# */
    f->cfg[0x60] = 0x30;                         /* SBRN: USB 3.0 */
    f->cfg[0x61] = 0x20;                         /* FLADJ */
    pci_add_msi(f, 0x80);
    f->cfg_written = xhci_cfg_written;
    xhci.pci = f;
    xhci.base = 0;
    bus_move_mmio(xhci.mmio, 1, 0);
    xhci_reset_regs();
}

void xhci_register(void)
{
    usb_hid_init(&usb_tablet, 0);
    usb_hid_init(&usb_kbd, 1);
    xhci.port_dev[0] = &usb_tablet.u;
    xhci.port_dev[1] = &usb_kbd.u;
    xhci.mmio = bus_add_mmio(1, 0, xhci_mmio_rd, xhci_mmio_wr, NULL);
    usb_pass_register();                         /* -usbdev: host devices on ports 3-8 */
    xhci_plug_sync();                            /* plugged before the controller's first reset */
    pci_add_device(xhci_pci_add);
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ------------------------------------------------- xHCI and the USB HID */
static int snap_usb_port_of(const UsbDev *d)
{
    for (int p = 0; p < XHCI_PORTS; p++) if (d && xhci.port_dev[p] == d) return p;
    return 0xFF;
}
static void snap_put_hid(SnapBuf *b, const UsbHid *h)
{
    snap_pu8(b, h->u.config); snap_pu8(b, h->protocol); snap_pu8(b, h->idle); snap_pu8(b, h->leds);
    snap_pbytes(b, h->rep, sizeof h->rep);
    snap_pu32(b, (uint32_t)h->rn);
    snap_pbytes(b, h->cur, sizeof h->cur);
}
static int snap_get_hid(SnapRd *r, UsbHid *h)
{
    uint32_t rn;
    if (!snap_gu8(r, &h->u.config) || !snap_gu8(r, &h->protocol) || !snap_gu8(r, &h->idle) || !snap_gu8(r, &h->leds) ||
        !snap_gfixed(r, h->rep, sizeof h->rep) || !snap_gu32(r, &rn) || rn > USB_REPQ || !snap_gfixed(r, h->cur, sizeof h->cur)) return 0;
    h->rn = (int)rn;
    return 1;
}
void snap_save_xhci(SnapBuf *out)
{
    SnapBuf b = { 0 };
    const Xhci *x = &xhci;
    snap_pu8(&b, (uint8_t)(g_usb != 0));
    snap_pu32(&b, x->usbcmd); snap_pu32(&b, x->usbsts); snap_pu32(&b, x->dnctrl); snap_pu32(&b, x->config);
    snap_pu64(&b, x->dcbaap);
    snap_pu64(&b, x->cr.deq); snap_pu8(&b, (uint8_t)x->cr.ccs); snap_pu8(&b, (uint8_t)x->crr);
    snap_pu32(&b, XHCI_PORTS);
    for (int p = 0; p < XHCI_PORTS; p++) snap_pu32(&b, x->portsc[p]);
    snap_pu32(&b, x->iman); snap_pu32(&b, x->imod); snap_pu32(&b, x->erstsz);
    snap_pu64(&b, x->erstba); snap_pu64(&b, x->erdp); snap_pu64(&b, x->er_seg_base); snap_pu64(&b, x->er_enq);
    snap_pu32(&b, x->er_seg_size); snap_pu32(&b, x->er_seg); snap_pu32(&b, x->er_idx);
    snap_pu8(&b, (uint8_t)x->er_pcs); snap_pu8(&b, (uint8_t)x->er_full_warned);
    snap_pu32(&b, XHCI_SLOTS);
    for (int s = 0; s <= XHCI_SLOTS; s++) {
        snap_pu8(&b, x->slot_on[s]);
        snap_pu8(&b, (uint8_t)snap_usb_port_of(x->slot_dev[s]));
        for (int e = 0; e < 32; e++) { snap_pu64(&b, x->ep[s][e].deq); snap_pu8(&b, (uint8_t)x->ep[s][e].ccs); }
    }
    snap_put_hid(&b, &usb_tablet);
    snap_put_hid(&b, &usb_kbd);
    snap_section(out, SNAP_T_XHCI, &b);
}
int snap_load_xhci(SnapRd *r, int apply)
{
    uint8_t present, ccs, crr, pcs, warned; uint32_t np, ns;
    if (!snap_gu8(r, &present)) return 0;
    if (present != (g_usb != 0)) return snap_fail("the snapshot was taken %s -usb; this machine is the other way", present ? "with" : "without");
    for (int p = 0; p < XHCI_PORTS; p++)
        if (xhci.port_dev[p] && xhci.port_dev[p]->submit)
            return snap_fail("a host USB device is attached: detach it first (usb detach %s)", xhci.port_dev[p]->name);
    Xhci *x = (Xhci *)malloc(sizeof *x);
    UsbHid *h = (UsbHid *)malloc(2 * sizeof *h);
    int ok = x && h;
    if (!ok) { free(x); free(h); return snap_fail("out of memory"); }
    *x = xhci; h[0] = usb_tablet; h[1] = usb_kbd;
    ok = snap_gu32(r, &x->usbcmd) && snap_gu32(r, &x->usbsts) && snap_gu32(r, &x->dnctrl) && snap_gu32(r, &x->config) &&
         snap_gu64(r, &x->dcbaap) && snap_gu64(r, &x->cr.deq) && snap_gu8(r, &ccs) && snap_gu8(r, &crr) &&
         snap_gu32(r, &np) && np == XHCI_PORTS;
    for (int p = 0; ok && p < XHCI_PORTS; p++) ok = snap_gu32(r, &x->portsc[p]);
    ok = ok && snap_gu32(r, &x->iman) && snap_gu32(r, &x->imod) && snap_gu32(r, &x->erstsz) &&
         snap_gu64(r, &x->erstba) && snap_gu64(r, &x->erdp) && snap_gu64(r, &x->er_seg_base) && snap_gu64(r, &x->er_enq) &&
         snap_gu32(r, &x->er_seg_size) && snap_gu32(r, &x->er_seg) && snap_gu32(r, &x->er_idx) &&
         snap_gu8(r, &pcs) && snap_gu8(r, &warned) && snap_gu32(r, &ns) && ns == XHCI_SLOTS;
    for (int s = 0; ok && s <= XHCI_SLOTS; s++) {
        uint8_t port;
        ok = snap_gu8(r, &x->slot_on[s]) && snap_gu8(r, &port) && (port == 0xFF || port < XHCI_PORTS);
        if (ok) x->slot_dev[s] = port == 0xFF ? NULL : xhci.port_dev[port];
        for (int e = 0; ok && e < 32; e++) {
            uint8_t c;
            ok = snap_gu64(r, &x->ep[s][e].deq) && snap_gu8(r, &c);
            x->ep[s][e].ccs = c;
        }
    }
    ok = ok && snap_get_hid(r, &h[0]) && snap_get_hid(r, &h[1]);
    /* the ranges the controller's own register writes and ring walk keep */
    ok = ok && x->erstsz <= 16 && x->er_seg_size <= 0xFFFF && x->er_seg < (x->erstsz ? x->erstsz : 1) &&
         (x->er_idx < x->er_seg_size || !x->er_seg_size);
    if (ok && apply) {
        x->cr.ccs = ccs; x->crr = crr; x->er_pcs = pcs; x->er_full_warned = warned;
        memset(x->t_listen, 0, sizeof x->t_listen);
        LOCK();
        xhci = *x; usb_tablet = h[0]; usb_kbd = h[1];
        UNLOCK();
    }
    free(x); free(h);
    return ok;
}
