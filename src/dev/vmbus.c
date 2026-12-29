/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmbus.c - the VMBus host (vmbus.h; docs/GPUP_PLAN.md). The channel
 * messages arrive by the guest's HvPostMessage hypercall and leave as
 * SynIC messages (VmbusOps.post); each open channel has two rings in a
 * guest GPADL, signalled by HvSignalEvent one way and an event flag
 * (VmbusOps.signal) the other. Everything the guest gives is copied once
 * and checked in the copy; guest memory only through core/guest_mem.h.
 * All state is under the device lock.
 */
#include "dev/vmbus.h"
#include "core/guest_mem.h"
#include "dev/dev_ioapic.h"   /* g_ncpu */

/* Channel messages (vmbus_channel_message_type) */
enum {
    CM_OFFERCHANNEL = 1, CM_RESCIND = 2, CM_REQUESTOFFERS = 3, CM_ALLOFFERS_DELIVERED = 4,
    CM_OPENCHANNEL = 5, CM_OPENCHANNEL_RESULT = 6, CM_CLOSECHANNEL = 7, CM_GPADL_HEADER = 8,
    CM_GPADL_BODY = 9, CM_GPADL_CREATED = 10, CM_GPADL_TEARDOWN = 11, CM_GPADL_TORNDOWN = 12,
    CM_RELID_RELEASED = 13, CM_INITIATE_CONTACT = 14, CM_VERSION_RESPONSE = 15, CM_UNLOAD = 16,
    CM_UNLOAD_RESPONSE = 17, CM_TL_CONNECT_REQUEST = 21, CM_MODIFYCHANNEL = 22,
    CM_TL_CONNECT_RESULT = 23, CM_MODIFYCHANNEL_RESPONSE = 24, CM_COUNT = 25
};
static const char *const CM_NAMES[CM_COUNT] = {
    "INVALID", "OFFERCHANNEL", "RESCIND_CHANNELOFFER", "REQUESTOFFERS", "ALLOFFERS_DELIVERED",
    "OPENCHANNEL", "OPENCHANNEL_RESULT", "CLOSECHANNEL", "GPADL_HEADER", "GPADL_BODY",
    "GPADL_CREATED", "GPADL_TEARDOWN", "GPADL_TORNDOWN", "RELID_RELEASED", "INITIATE_CONTACT",
    "VERSION_RESPONSE", "UNLOAD", "UNLOAD_RESPONSE", "18", "19", "20", "TL_CONNECT_REQUEST",
    "MODIFYCHANNEL", "TL_CONNECT_RESULT", "MODIFYCHANNEL_RESPONSE"
};

#define HV_MSG_VMBUS      1u          /* SynIC message type of a channel message */
#define MSG_CONN_ID       1u          /* the guest's message connection before 5.0 */
#define MSG_CONN_ID_4     4u          /* ... and from 5.0 on */
#define CHAN_CONN_BASE    0x10000u    /* a channel's event connection: this + relid */
#define VER_5_0           0x50000u
#define VER_5_1           0x50001u
#define VER_5_3           0x50003u
#define VER_6_0           0x60000u    /* Windows 11 asks for this first: the response grows a feature word */
static const uint32_t VERSIONS[] = { 0x60000u, 0x50003u, 0x50002u, 0x50001u, 0x50000u, 0x40001u, 0x40000u, 0x30000u };
#define INITIATE2_LEN     56u         /* INITIATE_CONTACT with a client id (16 bytes) after the 40 */
#define RETRY_LOG_MAX     3u          /* lines per undelivered message before it is delivered or dropped */

#define ST_UNSUCCESSFUL   0xC0000001u   /* NTSTATUS in open and GPADL replies */
#define ST_INVALID_PARAM  0xC000000Du
#define ST_NO_RESOURCES   0xC000009Au

/* Bounds on what the guest can make vslop hold (docs/GPUP_PLAN.md). */
#define GPADL_MAX         128
#define GPADL_RANGES_MAX  16
#define GPADL_PFNS_MAX    65536u        /* pages in one GPADL */
#define GPADL_PFNS_TOTAL  262144u       /* pages in all of them */
#define PFN_LIMIT         (1ull << 40)  /* guest-physical page numbers below 2^52 bytes */
#define RING_PAGES_MAX    2048u         /* data pages in one ring (8 MB) */
#define UNREAD_LINES_MAX  300u          /* "unread guest data" lines in all */
#define KICK_PKTS         64u           /* packets read per signal or poll ... */
#define KICK_BYTES        (1u << 20)    /* ... or bytes */
#define MSGQ_MAX          64
#define MSG_TRIES_MAX     100000u
#define LOG_LINES_MAX     20000u

/* Ring header fields (hv_ring_buffer) */
#define RB_WRITE   0u
#define RB_READ    4u
#define RB_MASK    8u
#define RB_PENDING 12u

typedef struct {
    uint32_t id, relid;
    int state;                 /* 0 free, 1 page lists still arriving, 2 created */
    int in_use;                /* a ring of an open channel lives in it */
    uint16_t ranges_left;      /* range headers still to come */
    uint16_t nranges;
    uint32_t want;             /* page numbers still to come in the current range */
    uint32_t r0_off, r0_count; /* the first range's byte offset and count */
    uint32_t npfn;             /* page numbers received */
    uint32_t cap;              /* pages the ranges named so far: pfn's size, counted in vb.pfns_total */
    uint64_t *pfn;
} Gpadl;

typedef struct {
    const uint64_t *pfn;       /* the ring's pages in its GPADL: [0] the header, data after */
    uint32_t size;             /* data bytes */
    uint32_t idx;              /* vslop's own index: read (incoming) or write (outgoing) */
} Ring;

enum { CH_IDLE, CH_OFFERED, CH_OPEN, CH_BROKEN };
struct VmbusChan {
    VmbusDev dev;
    uint32_t relid, conn;
    int state;
    uint32_t openid, target_vp;
    Gpadl *gp;
    Ring in, out;              /* guest -> host, host -> guest */
    int more;                  /* packets left over the last pass's budget */
    int watched;               /* the platform watches its connection id (VmbusOps.watch) */
    int kick_wait;             /* a packet was written without a signal: the poll's look may signal */
    int watch_read;            /* after an unasked-for packet: the poll logs when the guest has read it all */
    unsigned kicks;            /* such signals since open (bounded) */
    uint64_t unread_at;        /* host_ns(): the next "unread guest data" line may come then */
    int rescinding;            /* the offer was withdrawn (RESCIND_CHANNELOFFER): waiting for the guest's RELID_RELEASED */
    int hidden, hide_sticky;   /* not offered (yet): vmbus_hide(); sticky: hidden again at every reset */
    uint8_t *buf;              /* one packet, VMB_PKT_MAX (while open) */
};

typedef struct { uint32_t vp, sint, tries; uint8_t m[VMB_MSG_SIZE]; } QMsg;

static struct {
    const VmbusOps *ops;
    VmbusChan ch[VMB_MAX_CHANNELS];
    int nch;
    int connected;
    uint32_t version, msg_vp, msg_sint;
    Gpadl gp[GPADL_MAX];
    uint32_t pfns_total;
    QMsg q[MSGQ_MAX];
    int qhead, qn;
    uint32_t log_lines, retry_lines, polled_finds;
    uint64_t next_look;        /* host_ns(): the poll's next look at the open rings */
    int told_polled, told_fired;
    int told_post, told_signal;
    uint32_t unread_lines;
} vb;

/* ------------------------------------------------------------ helpers */
static uint16_t le16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t le64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* The bus's log: the first LOG_LINES_MAX lines, then one note. */
static int log_ok(void)
{
    if (vb.log_lines < LOG_LINES_MAX) { vb.log_lines++; return 1; }
    if (vb.log_lines == LOG_LINES_MAX) {
        vb.log_lines++;
        vlog(LOG_NOTE, "vmbus: %u lines logged: no more channel messages are logged", LOG_LINES_MAX);
    }
    return 0;
}
#define VLOG(...) do { if (log_ok()) vlog(LOG_NOTE, __VA_ARGS__); } while (0)

static const char *cm_name(uint32_t t) { return t < CM_COUNT ? CM_NAMES[t] : "unknown"; }
static void ver_str(uint32_t v, char *b, size_t n) { snprintf(b, n, "%u.%u", (unsigned)(v >> 16), (unsigned)(v & 0xFFFF)); }

static VmbusChan *chan_by_relid(uint32_t relid)
{
    if (relid == 0 || relid > (uint32_t)vb.nch) return NULL;
    return &vb.ch[relid - 1];
}

/* ------------------------------------------------- messages to the guest */
/* Deliver queued messages in order; stop at the first busy slot. */
static void q_flush(void)
{
    while (vb.qn > 0 && vb.ops) {
        QMsg *q = &vb.q[vb.qhead];
        int r = vb.ops->post(q->vp, q->sint, q->m);
        if (r == 1 && ++q->tries < MSG_TRIES_MAX) {
            if (q->tries <= RETRY_LOG_MAX) {
                vb.retry_lines++;
                VLOG("vmbus: %s to CPU %u SINT %u not delivered (try %u): retried from the poll%s",
                     cm_name(le32(q->m + 16)), (unsigned)q->vp, (unsigned)q->sint, (unsigned)q->tries,
                     q->tries == RETRY_LOG_MAX ? "; the next line says when it gets through" : "");
            }
            return;
        }
        if (r == 0 && q->tries > RETRY_LOG_MAX) {
            vb.retry_lines++;
            VLOG("vmbus: %s to CPU %u SINT %u delivered after %u tries", cm_name(le32(q->m + 16)),
                 (unsigned)q->vp, (unsigned)q->sint, (unsigned)q->tries + 1);
        }
        if (r != 0) VLOG("vmbus: %s to CPU %u %s: dropped", cm_name(le32(q->m + 16)), (unsigned)q->vp,
                         r == 1 ? "stayed undeliverable (the guest never freed its message slot)" : "refused by the hypervisor");
        vb.qhead = (vb.qhead + 1) % MSGQ_MAX;
        vb.qn--;
    }
}

/* A channel message (payload: header and body, len <= 240) to the guest. */
static void send_msg(const uint8_t *payload, uint32_t len)
{
    if (len > VMB_PAYLOAD_MAX) return;
    if (vb.qn == MSGQ_MAX) {
        VLOG("vmbus: message queue full: %s dropped", cm_name(le32(payload)));
        return;
    }
    QMsg *q = &vb.q[(vb.qhead + vb.qn) % MSGQ_MAX];
    memset(q, 0, sizeof *q);
    q->vp = vb.msg_vp;
    q->sint = vb.msg_sint;
    put32(q->m, HV_MSG_VMBUS);
    q->m[4] = (uint8_t)len;
    memcpy(q->m + 16, payload, len);
    vb.qn++;
    q_flush();
}

/* ---------------------------------------------------------------- GPADLs */
static void gpadl_free(Gpadl *g)
{
    vb.pfns_total = vb.pfns_total >= g->cap ? vb.pfns_total - g->cap : 0;
    free(g->pfn);
    memset(g, 0, sizeof *g);
}
static Gpadl *gpadl_find(uint32_t id)
{
    for (int i = 0; i < GPADL_MAX; i++) if (vb.gp[i].state && vb.gp[i].id == id) return &vb.gp[i];
    return NULL;
}
static void gpadl_reply(uint32_t relid, uint32_t id, uint32_t status)
{
    uint8_t m[20];
    memset(m, 0, sizeof m);
    put32(m, CM_GPADL_CREATED);
    put32(m + 8, relid); put32(m + 12, id); put32(m + 16, status);
    VLOG("vmbus: -> GPADL_CREATED relid %u gpadl 0x%X status 0x%X", (unsigned)relid, (unsigned)id, (unsigned)status);
    send_msg(m, sizeof m);
}

/* One 8-byte word of a GPADL's range list: a range header (byte count,
 * byte offset) or a page number. 0 = taken, else the NTSTATUS to refuse
 * the GPADL with. */
static uint32_t gpadl_word(Gpadl *g, uint64_t w)
{
    if (g->want == 0) {
        if (g->ranges_left == 0) return ST_INVALID_PARAM;   /* more words than the ranges hold */
        uint32_t count = (uint32_t)w, off = (uint32_t)(w >> 32);
        if (count == 0 || off >= 4096) return ST_INVALID_PARAM;
        uint64_t pages = ((uint64_t)off + count + 4095) >> 12;
        /* both totals are reserved here, before any page number arrives, so
         * GPADLs whose lists interleave cannot overrun them */
        if (pages > GPADL_PFNS_MAX - g->cap || pages > GPADL_PFNS_TOTAL - vb.pfns_total) return ST_NO_RESOURCES;
        uint64_t *np = realloc(g->pfn, (size_t)(g->cap + pages) * sizeof *np);
        if (!np) return ST_NO_RESOURCES;
        g->pfn = np;
        g->cap += (uint32_t)pages;
        vb.pfns_total += (uint32_t)pages;
        if (g->ranges_left == g->nranges) { g->r0_off = off; g->r0_count = count; }
        g->ranges_left--;
        g->want = (uint32_t)pages;
        return 0;
    }
    if (w >= PFN_LIMIT) return ST_INVALID_PARAM;
    g->pfn[g->npfn++] = w;   /* npfn < cap: want counts the room left */
    g->want--;
    return 0;
}
static int gpadl_complete(const Gpadl *g) { return g->ranges_left == 0 && g->want == 0; }

/* Feed up to n words from p; on refusal the GPADL is replied to and freed.
 * Words after the last page number are padding and ignored: a message is
 * filled to its 240 bytes (Windows 11's header carries 26 page numbers in
 * 212 bytes and 4 bytes more, test32), and a body's last words may be
 * unused. */
static void gpadl_feed(Gpadl *g, const uint8_t *p, uint32_t n)
{
    uint32_t st = 0;
    for (uint32_t i = 0; i < n && !st && !gpadl_complete(g); i++) st = gpadl_word(g, le64(p + 8u * i));
    if (st) {
        uint32_t relid = g->relid, id = g->id;
        gpadl_free(g);
        gpadl_reply(relid, id, st);
        return;
    }
    if (gpadl_complete(g)) {
        g->state = 2;
        VLOG("vmbus: GPADL 0x%X of relid %u: %u range(s), %u page(s), first range offset %u, %u bytes",
             (unsigned)g->id, (unsigned)g->relid, (unsigned)g->nranges, (unsigned)g->npfn,
             (unsigned)g->r0_off, (unsigned)g->r0_count);
        gpadl_reply(g->relid, g->id, 0);
    }
}

static void on_gpadl_header(const uint8_t *m, uint32_t len)
{
    uint32_t relid = le32(m + 8), id = le32(m + 12);
    uint16_t buflen = le16(m + 16), nr = le16(m + 18);
    VLOG("vmbus: <- GPADL_HEADER relid %u gpadl 0x%X ranges %u range bytes %u (%u in this message)",
         (unsigned)relid, (unsigned)id, (unsigned)nr, (unsigned)buflen, (unsigned)(len - 20));
    VmbusChan *c = chan_by_relid(relid);
    if (!c || c->state == CH_IDLE) { VLOG("vmbus: GPADL_HEADER for unknown relid %u: dropped", (unsigned)relid); return; }
    if (id == 0 || gpadl_find(id)) { gpadl_reply(relid, id, ST_INVALID_PARAM); return; }
    /* the range list may continue in GPADL_BODY messages; a part word at the end is padding */
    if (nr == 0 || nr > GPADL_RANGES_MAX || len < 28) { gpadl_reply(relid, id, ST_INVALID_PARAM); return; }
    Gpadl *g = NULL;
    for (int i = 0; i < GPADL_MAX && !g; i++) if (!vb.gp[i].state) g = &vb.gp[i];
    if (!g) { gpadl_reply(relid, id, ST_NO_RESOURCES); return; }
    memset(g, 0, sizeof *g);
    g->id = id; g->relid = relid; g->state = 1;
    g->nranges = g->ranges_left = nr;
    gpadl_feed(g, m + 20, (len - 20) / 8);
}

static void on_gpadl_body(const uint8_t *m, uint32_t len)
{
    uint32_t id = le32(m + 12);
    Gpadl *g = gpadl_find(id);
    if (!g || g->state != 1 || len < 24) {
        VLOG("vmbus: <- GPADL_BODY gpadl 0x%X (%u bytes): no such GPADL awaiting pages, or no page number in it: dropped",
             (unsigned)id, (unsigned)len);
        return;
    }
    gpadl_feed(g, m + 16, (len - 16) / 8);
}

/* ------------------------------------------------------------------ rings */
static uint8_t *ring_field(const Ring *r, uint32_t off) { return gpa_ptr((r->pfn[0] << 12) + off, 4); }
static int ring_ld(const Ring *r, uint32_t off, uint32_t *v)
{
    const uint8_t *p = ring_field(r, off);
    if (!p) return 0;
    *v = gm_ld32(p);
    return 1;
}
static int ring_st(const Ring *r, uint32_t off, uint32_t v)
{
    uint8_t *p = ring_field(r, off);
    if (!p) return 0;
    gm_st32(p, v);
    return 1;
}
/* n bytes at data offset off (< size), wrapping; src NULL writes zeros. */
static int ring_copy(const Ring *r, uint32_t off, uint8_t *dst, const uint8_t *src, uint32_t n)
{
    static const uint8_t zero[8];
    while (n) {
        uint32_t page = off >> 12, po = off & 0xFFFu;
        uint32_t chunk = 4096u - po;
        if (chunk > n) chunk = n;
        uint64_t gpa = (r->pfn[1 + page] << 12) | po;
        int ok = dst ? gpa_read(gpa, dst, chunk) : gpa_write(gpa, src ? src : zero, chunk);
        if (!ok) return 0;
        if (dst) dst += chunk;
        else if (src) src += chunk;
        n -= chunk;
        off += chunk;
        if (off >= r->size) off = 0;
    }
    return 1;
}

static void chan_signal(const VmbusChan *c)
{
    if (vb.ops && vb.ops->signal(c->target_vp, vb.msg_sint, c->relid) != 0)
        VLOG("vmbus: event flag %u to CPU %u refused by the hypervisor", (unsigned)c->relid, (unsigned)c->target_vp);
}
static void chan_break(VmbusChan *c, const char *why)
{
    if (c->state != CH_OPEN) return;
    c->state = CH_BROKEN;
    c->more = 0;
    VLOG("vmbus: channel %u (%s) stopped: %s; it stays quiet until the guest closes it",
         (unsigned)c->relid, c->dev.name, why);
}

/* Read packets from the guest -> host ring, at most max_pkts / max_bytes. */
static void chan_drain(VmbusChan *c, uint32_t max_pkts, uint32_t max_bytes)
{
    if (c->state != CH_OPEN) return;
    Ring *r = &c->in;
    uint32_t w;
    if (!ring_ld(r, RB_WRITE, &w)) { chan_break(c, "its ring header is not RAM"); return; }
    if (w >= r->size || (w & 7)) { chan_break(c, "the guest's write index is outside the ring"); return; }
    uint32_t rd = r->idx;
    uint32_t avail0 = w >= rd ? w - rd : r->size - rd + w, avail = avail0, pkts = 0, bytes = 0;
    c->more = 0;
    while (avail >= 24) {
        if (pkts >= max_pkts || bytes >= max_bytes) { c->more = 1; break; }
        uint8_t d[16];
        if (!ring_copy(r, rd, d, NULL, 16)) { chan_break(c, "a ring page is not RAM"); return; }
        uint32_t len = (uint32_t)le16(d + 4) * 8, off = (uint32_t)le16(d + 2) * 8;
        if (len < 16 || off < 16 || off > len || len > VMB_PKT_MAX || (uint64_t)len + 8 > avail) {
            chan_break(c, "a packet's lengths do not fit what the guest wrote");
            return;
        }
        if (!ring_copy(r, rd, c->buf, NULL, len)) { chan_break(c, "a ring page is not RAM"); return; }
        uint64_t next = (uint64_t)rd + len + 8;
        if (next >= r->size) next -= r->size;
        rd = (uint32_t)next;
        r->idx = rd;
        if (!ring_st(r, RB_READ, rd)) { chan_break(c, "its ring header is not RAM"); return; }
        avail -= len + 8;
        bytes += len + 8;
        pkts++;
        VmbusPkt p;
        p.type = le16(d); p.flags = le16(d + 6); p.trans_id = le64(d + 8);
        p.data = c->buf + off; p.len = len - off;
        if (c->dev.packet) c->dev.packet(c, c->dev.ctx, &p);
        if (c->state != CH_OPEN) return;
    }
    uint32_t ps;
    if (bytes && ring_ld(r, RB_PENDING, &ps) && ps) {
        uint32_t space_before = r->size - avail0, space_now = r->size - avail;
        if (space_before <= ps && space_now > ps) chan_signal(c);
    }
}

int vmbus_send(VmbusChan *c, uint16_t type, uint16_t flags, uint64_t trans_id, const void *data, uint32_t len)
{
    if (!c || c->state != CH_OPEN || len > VMB_PKT_MAX - 16) return -1;
    Ring *r = &c->out;
    uint32_t rg;
    if (!ring_ld(r, RB_READ, &rg)) { chan_break(c, "its ring header is not RAM"); return -1; }
    if (rg >= r->size || (rg & 7)) { chan_break(c, "the guest's read index is outside the ring"); return -1; }
    uint32_t wi = r->idx;
    uint32_t space = rg > wi ? rg - wi : r->size - wi + rg;
    uint32_t dlen = (len + 7u) & ~7u, plen = 16 + dlen;
    if ((uint64_t)plen + 8 >= space) return -1;
    uint8_t d[16];
    put16(d, type); put16(d + 2, 2); put16(d + 4, (uint16_t)(plen / 8)); put16(d + 6, flags); put64(d + 8, trans_id);
    uint8_t tr[8];
    put64(tr, (uint64_t)wi << 32);
    uint32_t at = wi;
    int ok = ring_copy(r, at, NULL, d, 16);
    at = (at + 16) % r->size;
    if (ok && len) { ok = ring_copy(r, at, NULL, data, len); at = (uint32_t)(((uint64_t)at + len) % r->size); }
    if (ok && dlen > len) { ok = ring_copy(r, at, NULL, NULL, dlen - len); at = (uint32_t)(((uint64_t)at + dlen - len) % r->size); }
    if (ok) { ok = ring_copy(r, at, NULL, tr, 8); at = (at + 8) % r->size; }
    if (!ok) { chan_break(c, "a ring page is not RAM"); return -1; }
    gm_fence();
    if (!ring_st(r, RB_WRITE, at)) { chan_break(c, "its ring header is not RAM"); return -1; }
    r->idx = at;
    gm_fence();
    uint32_t mask = 1, rg2 = 0;
    int sig = ring_ld(r, RB_MASK, &mask) && !mask && ring_ld(r, RB_READ, &rg2) && rg2 == wi;
    if (sig) chan_signal(c);
    else c->kick_wait = 1;   /* the poll signals again if the guest leaves it unread with interrupts on */
    VLOG("vmbus: -> ring %u: type %u, %u bytes, write %u -> %u, guest read %u, interrupt mask %u: %s", (unsigned)c->relid,
         (unsigned)type, (unsigned)plen + 8, (unsigned)wi, (unsigned)at, (unsigned)rg2, (unsigned)mask,
         sig ? "signalled" : "not signalled (the guest is still reading, or masked)");
    return 0;
}

int vmbus_kick(VmbusChan *c)
{
    uint32_t mask = 1;
    if (!c || c->state != CH_OPEN) return 0;
    c->watch_read = 1;   /* the poll says when the guest has read up to here */
    if (!ring_ld(&c->out, RB_MASK, &mask) || mask) return 0;
    chan_signal(c);
    c->kick_wait = 0;
    VLOG("vmbus: -> ring %u: signalled again (write %u)", (unsigned)c->relid, (unsigned)c->out.idx);
    return 1;
}

/* -------------------------------------------------------------- channels */
static void chan_close(VmbusChan *c, const char *why)
{
    if (c->state != CH_OPEN && c->state != CH_BROKEN) return;
    VLOG("vmbus: channel %u (%s) closed: %s", (unsigned)c->relid, c->dev.name, why);
    if (c->watched && vb.ops && vb.ops->watch) vb.ops->watch(c->conn, 0);
    c->watched = 0;
    c->state = CH_OFFERED;
    if (c->gp) c->gp->in_use = 0;
    c->gp = NULL;
    c->more = 0;
    free(c->buf);
    c->buf = NULL;
    if (c->dev.closed) c->dev.closed(c, c->dev.ctx);
}

static void open_reply(uint32_t relid, uint32_t openid, uint32_t status)
{
    uint8_t m[20];
    memset(m, 0, sizeof m);
    put32(m, CM_OPENCHANNEL_RESULT);
    put32(m + 8, relid); put32(m + 12, openid); put32(m + 16, status);
    VLOG("vmbus: -> OPENCHANNEL_RESULT relid %u openid %u status 0x%X", (unsigned)relid, (unsigned)openid, (unsigned)status);
    send_msg(m, sizeof m);
}

/* Why an OPENCHANNEL cannot be taken, or NULL. */
static const char *open_check(const VmbusChan *c, const Gpadl *g, uint32_t vp, uint32_t off)
{
    if (c->state != CH_OFFERED) return "the channel is open already";
    if (!g || g->state != 2) return "no such GPADL";
    if (g->relid != c->relid) return "the GPADL belongs to another channel";
    if (g->in_use) return "the GPADL holds another channel's rings";
    if (g->nranges != 1 || g->r0_off != 0 || (uint64_t)g->r0_count != (uint64_t)g->npfn * 4096)
        return "the GPADL is not whole pages in one range";
    if (vp >= (uint32_t)g_ncpu) return "no such CPU";
    if (g->npfn < 4) return "the GPADL is smaller than two rings of 2 pages";
    if (off < 2 || off > g->npfn - 2) return "the rings do not both fit (at least 2 pages each)";
    if (off - 1 > RING_PAGES_MAX || g->npfn - off - 1 > RING_PAGES_MAX) return "a ring is larger than 8 MB";
    return NULL;
}

static void on_open(const uint8_t *m)
{
    uint32_t relid = le32(m + 8), openid = le32(m + 12), gid = le32(m + 16), vp = le32(m + 20), off = le32(m + 24);
    VLOG("vmbus: <- OPENCHANNEL relid %u openid %u gpadl 0x%X CPU %u downstream page %u",
         (unsigned)relid, (unsigned)openid, (unsigned)gid, (unsigned)vp, (unsigned)off);
    VmbusChan *c = chan_by_relid(relid);
    if (!c || c->state == CH_IDLE) { VLOG("vmbus: OPENCHANNEL for unknown relid %u: dropped", (unsigned)relid); return; }
    Gpadl *g = gpadl_find(gid);
    const char *why = open_check(c, g, vp, off);
    uint8_t *buf = why ? NULL : malloc(VMB_PKT_MAX);
    if (!why && !buf) why = "out of memory";
    if (why) {
        VLOG("vmbus: OPENCHANNEL relid %u refused: %s", (unsigned)relid, why);
        open_reply(relid, openid, ST_UNSUCCESSFUL);
        return;
    }
    c->in.pfn = g->pfn;
    c->in.size = (off - 1) * 4096;
    c->out.pfn = g->pfn + off;
    c->out.size = (g->npfn - off - 1) * 4096;
    c->in.idx = c->out.idx = 0;
    if (!ring_st(&c->in, RB_READ, 0) || !ring_st(&c->out, RB_WRITE, 0)) {
        free(buf);
        VLOG("vmbus: OPENCHANNEL relid %u refused: a ring header is not RAM", (unsigned)relid);
        open_reply(relid, openid, ST_UNSUCCESSFUL);
        return;
    }
    g->in_use = 1;
    c->gp = g;
    c->buf = buf;
    c->openid = openid;
    c->target_vp = vp;
    c->more = 0;
    c->kick_wait = 0;
    c->kicks = 0;
    c->unread_at = 0;
    c->watch_read = 0;
    c->state = CH_OPEN;
    /* the guest signals the channel with HvSignalEvent on its connection id;
     * where the hypervisor keeps those to itself (WHP without a port), the
     * platform watches the id; the poll looks at the ring as well */
    c->watched = vb.ops && vb.ops->watch && vb.ops->watch(c->conn, 1);
    VLOG("vmbus: channel %u (%s): guest signals on connection 0x%X %s", (unsigned)c->relid, c->dev.name,
         (unsigned)c->conn, c->watched ? "watched (notification port), the ring polled every 10 ms too" :
         "by hypercall exit, the ring polled every 10 ms too");
    open_reply(relid, openid, 0);
    if (c->dev.opened) c->dev.opened(c, c->dev.ctx);
}

static void offer(const VmbusChan *c)
{
    uint8_t m[196];
    char g[40];
    memset(m, 0, sizeof m);
    put32(m, CM_OFFERCHANNEL);
    memcpy(m + 8, c->dev.type_guid, 16);
    memcpy(m + 24, c->dev.inst_guid, 16);
    put16(m + 56, c->dev.chn_flags);
    put16(m + 58, c->dev.mmio_mb);
    put32(m + 184, c->relid);
    put16(m + 190, 1);                 /* is_dedicated_interrupt */
    put32(m + 192, c->conn);
    const uint8_t *t = c->dev.type_guid;
    snprintf(g, sizeof g, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", (unsigned)le32(t), (unsigned)le16(t + 4),
             (unsigned)le16(t + 6), t[8], t[9], t[10], t[11], t[12], t[13], t[14], t[15]);
    VLOG("vmbus: -> OFFERCHANNEL relid %u %s {%s} mmio %u MB, connection 0x%X, flags 0x%X", (unsigned)c->relid, c->dev.name, g,
         (unsigned)c->dev.mmio_mb, (unsigned)c->conn, (unsigned)c->dev.chn_flags);
    send_msg(m, sizeof m);
}

/* Every channel closed and every GPADL freed; the connection stays. */
static void drop_all(const char *why)
{
    for (int i = 0; i < vb.nch; i++) chan_close(&vb.ch[i], why);
    for (int i = 0; i < GPADL_MAX; i++) if (vb.gp[i].state) gpadl_free(&vb.gp[i]);
    vb.pfns_total = 0;
}
static void disconnect(const char *why)
{
    drop_all(why);
    for (int i = 0; i < vb.nch; i++) { vb.ch[i].state = CH_IDLE; vb.ch[i].rescinding = 0; vb.ch[i].hidden = vb.ch[i].hide_sticky; }
    vb.connected = 0;
}

/* -------------------------------------------------- the message protocol */
/* INITIATE_CONTACT: version (+8), the CPU for messages (+12), then a
 * word that is the interrupt page before 4.0 and the target info from 4.0
 * on (SINT +16, VTL +17, feature flags +20, 6.0), monitor pages (+24,
 * +32); 56 bytes with a client id (INITIATE_CONTACT2). As Hyper-V does,
 * the guest's SINT and VTL count only in that longer form (Windows 11
 * sends 40 bytes with SINT 0): otherwise messages go to SINT 2.
 * VERSION_RESPONSE: supported (+8), connection state (+9), the message
 * connection id from 5.0 on, else the version (+12); from 6.0 on the
 * features granted (+16) - none yet. */
static void on_initiate(const uint8_t *m, uint32_t len)
{
    uint32_t v = le32(m + 8), vp = le32(m + 12), flags = le32(m + 20);
    uint8_t sint = m[16], vtl = m[17];
    int named = len >= INITIATE2_LEN && v >= VER_5_0;
    uint32_t to_sint = named ? sint : VMB_SINT;
    uint8_t to_vtl = len >= INITIATE2_LEN && v >= VER_5_1 ? vtl : 0;
    char vs[16];
    ver_str(v, vs, sizeof vs);
    VLOG("vmbus: <- INITIATE_CONTACT version %s, CPU %u, SINT field %u, VTL field %u, feature flags 0x%X (%u bytes): "
         "messages on SINT %u", vs, (unsigned)vp, (unsigned)sint, (unsigned)vtl, (unsigned)(v >= VER_6_0 ? flags : 0),
         (unsigned)len, (unsigned)to_sint);
    if (vb.connected) disconnect("the guest connected again");
    int known = 0;
    for (size_t i = 0; i < sizeof VERSIONS / sizeof VERSIONS[0]; i++) known |= VERSIONS[i] == v;
    int ok = known && vp < (uint32_t)g_ncpu && to_sint < 16 && to_vtl == 0;
    vb.msg_vp = vp < (uint32_t)g_ncpu ? vp : 0;
    vb.msg_sint = to_sint < 16 ? to_sint : VMB_SINT;
    uint8_t r[20];
    memset(r, 0, sizeof r);
    put32(r, CM_VERSION_RESPONSE);
    r[8] = (uint8_t)ok;
    put32(r + 12, v >= VER_5_0 ? MSG_CONN_ID_4 : v);
    uint32_t rlen = v >= VER_6_0 ? 20u : 16u;   /* +16: features granted, 0 */
    VLOG("vmbus: -> VERSION_RESPONSE %s: %s%s", vs, ok ? "supported" : !known ? "not supported" : "refused (CPU, SINT or VTL)",
         ok && v >= VER_5_0 ? ", message connection 4" : "");
    if (ok) { vb.connected = 1; vb.version = v; }
    send_msg(r, rlen);
}

static void on_request_offers(void)
{
    VLOG("vmbus: <- REQUESTOFFERS");
    if (!vb.connected) { VLOG("vmbus: REQUESTOFFERS before INITIATE_CONTACT: dropped"); return; }
    for (int i = 0; i < vb.nch; i++) {
        VmbusChan *c = &vb.ch[i];
        if (c->hidden && c->state == CH_IDLE) continue;   /* vmbus_hide(): offered later */
        if (c->state == CH_IDLE) c->state = CH_OFFERED;
        offer(c);
    }
    uint8_t m[8];
    memset(m, 0, sizeof m);
    put32(m, CM_ALLOFFERS_DELIVERED);
    VLOG("vmbus: -> ALLOFFERS_DELIVERED");
    send_msg(m, sizeof m);
}

static void on_close(const uint8_t *m)
{
    uint32_t relid = le32(m + 8);
    VLOG("vmbus: <- CLOSECHANNEL relid %u", (unsigned)relid);
    VmbusChan *c = chan_by_relid(relid);
    if (c) chan_close(c, "the guest closed it");
}

static void on_teardown(const uint8_t *m)
{
    uint32_t relid = le32(m + 8), id = le32(m + 12);
    VLOG("vmbus: <- GPADL_TEARDOWN relid %u gpadl 0x%X", (unsigned)relid, (unsigned)id);
    Gpadl *g = gpadl_find(id);
    if (!g) { VLOG("vmbus: GPADL_TEARDOWN of unknown gpadl 0x%X: dropped", (unsigned)id); return; }
    if (g->in_use)
        for (int i = 0; i < vb.nch; i++) if (vb.ch[i].gp == g) chan_close(&vb.ch[i], "its GPADL was torn down");
    gpadl_free(g);
    uint8_t r[12];
    memset(r, 0, sizeof r);
    put32(r, CM_GPADL_TORNDOWN);
    put32(r + 8, id);
    VLOG("vmbus: -> GPADL_TORNDOWN gpadl 0x%X", (unsigned)id);
    send_msg(r, sizeof r);
}

static void on_modify(const uint8_t *m)
{
    uint32_t relid = le32(m + 8), vp = le32(m + 12);
    VmbusChan *c = chan_by_relid(relid);
    int ok = c && (c->state == CH_OPEN || c->state == CH_BROKEN) && vp < (uint32_t)g_ncpu;
    VLOG("vmbus: <- MODIFYCHANNEL relid %u CPU %u: %s", (unsigned)relid, (unsigned)vp, ok ? "taken" : "refused");
    if (ok) c->target_vp = vp;
    if (vb.version >= VER_5_3) {
        uint8_t r[16];
        memset(r, 0, sizeof r);
        put32(r, CM_MODIFYCHANNEL_RESPONSE);
        put32(r + 8, relid);
        put32(r + 12, ok ? 0 : ST_UNSUCCESSFUL);
        send_msg(r, sizeof r);
    }
}

static void on_unload(void)
{
    VLOG("vmbus: <- UNLOAD");
    disconnect("the guest unloaded the bus");
    uint8_t m[8];
    memset(m, 0, sizeof m);
    put32(m, CM_UNLOAD_RESPONSE);
    VLOG("vmbus: -> UNLOAD_RESPONSE");
    send_msg(m, sizeof m);
}

/* The smallest payload each message the guest may send needs. */
static uint32_t min_len(uint32_t t)
{
    switch (t) {
    case CM_INITIATE_CONTACT: return 24;
    case CM_REQUESTOFFERS: case CM_UNLOAD: return 8;
    case CM_GPADL_HEADER: return 28;
    case CM_GPADL_BODY: return 24;
    case CM_OPENCHANNEL: return 28;
    case CM_CLOSECHANNEL: case CM_RELID_RELEASED: return 12;
    case CM_GPADL_TEARDOWN: case CM_MODIFYCHANNEL: return 16;
    default: return 8;
    }
}

/* One channel message from the guest (a private copy, len <= 240). */
static void on_message(const uint8_t *m, uint32_t len)
{
    if (len < 8) { VLOG("vmbus: a %u-byte message (no header): dropped", (unsigned)len); return; }
    uint32_t t = le32(m);
    if (len < min_len(t)) { VLOG("vmbus: <- %s (%u) with %u bytes, too short: dropped", cm_name(t), (unsigned)t, (unsigned)len); return; }
    if (!vb.connected && t != CM_INITIATE_CONTACT && t != CM_UNLOAD) {
        VLOG("vmbus: <- %s (%u) before INITIATE_CONTACT: dropped", cm_name(t), (unsigned)t);
        return;
    }
    switch (t) {
    case CM_INITIATE_CONTACT: on_initiate(m, len); break;
    case CM_REQUESTOFFERS: on_request_offers(); break;
    case CM_GPADL_HEADER: on_gpadl_header(m, len); break;
    case CM_GPADL_BODY: on_gpadl_body(m, len); break;
    case CM_OPENCHANNEL: on_open(m); break;
    case CM_CLOSECHANNEL: on_close(m); break;
    case CM_GPADL_TEARDOWN: on_teardown(m); break;
    case CM_MODIFYCHANNEL: on_modify(m); break;
    case CM_UNLOAD: on_unload(); break;
    case CM_RELID_RELEASED: {   /* after a rescind: the relid is free, the channel may be offered again */
        VmbusChan *c = chan_by_relid(le32(m + 8));
        if (c && c->rescinding) {
            chan_close(c, "rescinded");
            c->state = CH_IDLE;
            c->rescinding = 0;
            vlog(LOG_NOTE, "vmbus: <- RELID_RELEASED relid %u (%s): released", (unsigned)c->relid, c->dev.name);
        } else VLOG("vmbus: <- RELID_RELEASED relid %u: not rescinded, ignored", (unsigned)le32(m + 8));
        break;
    }
    default: {   /* the guest's bytes in hex (numbers only), 64 at most */
        char hx[64 * 3 + 1];
        size_t at = 0;
        hx[0] = 0;
        for (uint32_t i = 0; i < len && i < 64; i++) at += (size_t)snprintf(hx + at, sizeof hx - at, "%02X%s", m[i], (i & 7) == 7 ? " " : "");
        VLOG("vmbus: <- %s (%u), %u bytes: not handled: %s", cm_name(t), (unsigned)t, (unsigned)len, hx);
        break;
    }
    }
}

/* ------------------------------------------------------------ hypercalls */
uint16_t vmbus_post_message(uint32_t vp, const uint8_t *in, uint32_t n)
{
    if (!vb.told_post) { vb.told_post = 1; vlog(LOG_NOTE, "vmbus: hypercall 0x5C (HvPostMessage) from CPU %u", (unsigned)vp); }
    if (!vmbus_on()) return HVS_INVALID_CONNECTION;
    if (n < 16) return HVS_INVALID_INPUT;
    uint32_t conn = le32(in), type = le32(in + 8), size = le32(in + 12);
    if (conn != MSG_CONN_ID && conn != MSG_CONN_ID_4) return HVS_INVALID_CONNECTION;
    if (type != HV_MSG_VMBUS || size > VMB_PAYLOAD_MAX || size > n - 16) return HVS_INVALID_PARAMETER;
    uint8_t m[VMB_PAYLOAD_MAX];
    memset(m, 0, sizeof m);
    memcpy(m, in + 16, size);
    on_message(m, size);
    q_flush();
    return HVS_SUCCESS;
}

uint16_t vmbus_hc_post_message(uint32_t vp, uint64_t gpa)
{
    uint8_t in[VMB_MSG_SIZE];
    if (gpa & 7) return HVS_INVALID_ALIGNMENT;
    /* the whole input lies in one page (TLFS); read it once, as far as that page allows */
    uint64_t room = 4096 - (gpa & 0xFFF);
    uint32_t n = room < VMB_MSG_SIZE ? (uint32_t)room : VMB_MSG_SIZE;
    if (!gpa_read(gpa, in, n)) return HVS_INVALID_PARAMETER;
    if (n < 16 || (le32(in + 12) <= VMB_PAYLOAD_MAX && 16 + le32(in + 12) > n)) return HVS_INVALID_ALIGNMENT;
    return vmbus_post_message(vp, in, n);
}

uint16_t vmbus_hc_signal_event(uint32_t vp, uint64_t input)
{
    if (!vb.told_signal) { vb.told_signal = 1; vlog(LOG_NOTE, "vmbus: hypercall 0x5D (HvSignalEvent) from CPU %u", (unsigned)vp); }
    if (!vmbus_on()) return HVS_INVALID_CONNECTION;
    uint32_t conn = (uint32_t)input & 0xFFFFFFu;
    if ((uint32_t)input >> 24) return HVS_INVALID_INPUT;
    VmbusChan *c = conn > CHAN_CONN_BASE ? chan_by_relid(conn - CHAN_CONN_BASE) : NULL;
    if (!c || c->state == CH_IDLE) return HVS_INVALID_CONNECTION;
    chan_drain(c, KICK_PKTS, KICK_BYTES);
    q_flush();
    return HVS_SUCCESS;
}

/* ---------------------------------------------------- devices, platform */
VmbusChan *vmbus_add(const VmbusDev *d)
{
    if (vb.nch >= VMB_MAX_CHANNELS) return NULL;
    VmbusChan *c = &vb.ch[vb.nch];
    memset(c, 0, sizeof *c);
    c->dev = *d;
    c->relid = (uint32_t)vb.nch + 1;
    c->conn = CHAN_CONN_BASE + c->relid;
    vb.nch++;
    return c;
}
uint32_t vmbus_relid(const VmbusChan *c) { return c ? c->relid : 0; }
void vmbus_set_instance(VmbusChan *c, const uint8_t inst[16]) { if (c) memcpy(c->dev.inst_guid, inst, 16); }
int vmbus_wanted(void) { return vb.nch > 0; }
void vmbus_set_ops(const VmbusOps *ops) { vb.ops = vb.nch > 0 ? ops : NULL; }
int vmbus_on(void) { return vb.ops != NULL; }

int vmbus_mmio_window(uint64_t *base, uint64_t *size)
{
    uint64_t mb = 0;
    for (int i = 0; i < vb.nch; i++) mb += vb.ch[i].dev.mmio_mb;
    if (!vmbus_on() || !vb.nch) return 0;
    mb += 64;   /* room besides the channels' own: a vPCI bus's configuration window (8 KB) and its like */
    const uint64_t gb = 1ull << 30;
    uint64_t top = RAM_HIGH_BASE + ram_high;
    uint64_t b = (top + gb - 1) & ~(gb - 1);
    if (b < 256 * gb) b = 256 * gb;
    *base = b;
    *size = ((mb << 20) + gb - 1) & ~(gb - 1);
    return 1;
}

void vmbus_reset(void)
{
    disconnect("reset");
    vb.qhead = vb.qn = 0;
    vb.version = 0;
    vb.msg_vp = 0;
    vb.msg_sint = VMB_SINT;
}

/* Does an open channel's guest -> host ring hold data vslop has not read? */
static int ring_has_data(const VmbusChan *c)
{
    uint32_t w;
    return c->state == CH_OPEN && ring_ld(&c->in, RB_WRITE, &w) && w != c->in.idx;
}

/* At most once a second per channel: the guest has written what vslop has not read. */
static void unread_note(VmbusChan *c, uint64_t now, const char *why)
{
    if (now < c->unread_at || vb.unread_lines >= UNREAD_LINES_MAX) return;
    c->unread_at = now + 1000000000u;
    vb.unread_lines++;
    vmbus_log_rings(c, why);
}

/* Rescind a channel's offer (the guest closes it, tears its GPADLs down and
 * answers RELID_RELEASED), offer it again once released. */
int vmbus_rescind(VmbusChan *c)
{
    if (!c) return 0;
    if (!vb.connected || c->state == CH_IDLE) { c->rescinding = 0; c->state = CH_IDLE; return 0; }
    if (c->rescinding) return 1;
    uint8_t m[12];
    memset(m, 0, sizeof m);
    put32(m, CM_RESCIND);
    put32(m + 8, c->relid);
    c->rescinding = 1;
    vlog(LOG_NOTE, "vmbus: -> RESCIND_CHANNELOFFER relid %u (%s)", (unsigned)c->relid, c->dev.name);
    send_msg(m, sizeof m);
    return 1;
}
int vmbus_released(const VmbusChan *c) { return !c || (c->state == CH_IDLE && !c->rescinding); }
void vmbus_hide(VmbusChan *c, int sticky) { if (c) { c->hidden = 1; c->hide_sticky = sticky; } }
int vmbus_hidden(const VmbusChan *c) { return c && c->hidden; }
int vmbus_offer_again(VmbusChan *c)
{
    if (c) c->hidden = 0;   /* a later REQUESTOFFERS offers it too */
    if (!c || !vb.connected || c->state != CH_IDLE || c->rescinding) return 0;
    c->state = CH_OFFERED;
    offer(c);
    return 1;
}
void vmbus_set_flags(VmbusChan *c, uint16_t flags) { if (c) c->dev.chn_flags = flags; }
static void (*poll_hook)(uint64_t now);
void vmbus_set_poll_hook(void (*fn)(uint64_t now)) { poll_hook = fn; }

void vmbus_poll(void)
{
    if (!vb.ops) return;
    if (poll_hook) poll_hook(host_ns());
    q_flush();
    uint64_t now = host_ns();
    int look = now >= vb.next_look;
    if (look) vb.next_look = now + 10000000u;   /* every 10 ms: a safety net for a signal that never arrives */
    for (int i = 0; i < vb.nch; i++) {
        VmbusChan *c = &vb.ch[i];
        if (c->state != CH_OPEN) continue;
        if (c->watched && vb.ops->fired && vb.ops->fired(c->conn)) {
            if (!vb.told_fired) {
                vb.told_fired = 1;
                vlog(LOG_NOTE, "vmbus: channel %u (%s): first guest signal through the notification port", (unsigned)c->relid, c->dev.name);
            }
            c->more = 1;
        }
        if (!c->more && look && ring_has_data(c)) {
            vb.polled_finds++;
            unread_note(c, now, "unread guest data found by the poll's look, no signal for it");
            if (!vb.told_polled) {
                vb.told_polled = 1;
                vlog(LOG_NOTE, "vmbus: channel %u (%s): data found by polling the ring, not by a signal "
                     "(the guest's HvSignalEvent did not reach vslop)", (unsigned)c->relid, c->dev.name);
            }
            c->more = 1;
        }
        if (c->more) chan_drain(c, KICK_PKTS, KICK_BYTES);
        if (look && ring_has_data(c)) unread_note(c, now, c->more ? "guest data left over the poll's budget" : "guest data still unread after the drain");
        if (look && c->state == CH_OPEN && c->dev.tick) c->dev.tick(c, c->dev.ctx, now);
        if (c->state != CH_OPEN) continue;
        /* host -> guest: written without a signal, still unread at the 10 ms look, interrupts
         * on: signal (a guest that does not look again after unmasking would wait forever) */
        uint32_t rg;
        if (c->watch_read && ring_ld(&c->out, RB_READ, &rg)) {
            uint32_t mask = 0;
            ring_ld(&c->out, RB_MASK, &mask);
            if (rg == c->out.idx) {
                c->watch_read = 0;
                VLOG("vmbus: <- ring %u: the guest has read everything (read %u, interrupt mask %u)", (unsigned)c->relid,
                     (unsigned)rg, (unsigned)mask);
            }
        }
        if (look && c->kick_wait && c->state == CH_OPEN && ring_ld(&c->out, RB_READ, &rg)) {
            if (rg == c->out.idx) c->kick_wait = 0;
            else if (c->kicks < 1000 && vmbus_kick(c)) {
                c->kicks++;
                if (c->kicks == 1) vlog(LOG_NOTE, "vmbus: channel %u (%s): host -> guest data left unread with interrupts on: signalled again",
                                        (unsigned)c->relid, c->dev.name);
            }
        }
    }
    q_flush();
}

void vmbus_log_rings(const VmbusChan *c, const char *why)
{
    if (!c || (c->state != CH_OPEN && c->state != CH_BROKEN)) return;
    uint32_t iw = 0, ir = 0, im = 0, ip = 0, ow = 0, orr = 0, om = 0;
    int ok = ring_ld(&c->in, RB_WRITE, &iw) && ring_ld(&c->in, RB_READ, &ir) && ring_ld(&c->in, RB_MASK, &im) &&
             ring_ld(&c->in, RB_PENDING, &ip) && ring_ld(&c->out, RB_WRITE, &ow) && ring_ld(&c->out, RB_READ, &orr) &&
             ring_ld(&c->out, RB_MASK, &om);
    if (!ok) { vlog(LOG_NOTE, "vmbus: channel %u (%s): %s; its ring headers are not RAM", (unsigned)c->relid, c->dev.name, why); return; }
    vlog(LOG_NOTE, "vmbus: channel %u (%s): %s; guest -> host ring: write %u, read %u (vslop's %u), mask %u, "
         "pending send %u, size %u; host -> guest ring: write %u (vslop's %u), read %u, mask %u",
         (unsigned)c->relid, c->dev.name, why, (unsigned)iw, (unsigned)ir, (unsigned)c->in.idx, (unsigned)im, (unsigned)ip,
         (unsigned)c->in.size, (unsigned)ow, (unsigned)c->out.idx, (unsigned)orr, (unsigned)om);
}

void vmbus_forget(void)
{
    vmbus_reset();
    memset(&vb, 0, sizeof vb);
    vb.msg_sint = VMB_SINT;
}

VmbusChan *vmbus_chan(uint32_t relid) { return chan_by_relid(relid); }
unsigned vmbus_retry_lines(void) { return vb.retry_lines; }
unsigned vmbus_polled_finds(void) { return vb.polled_finds; }

int64_t vmbus_ring_index(const VmbusChan *c, int out)
{
    if (!c || (c->state != CH_OPEN && c->state != CH_BROKEN)) return -1;
    return out ? c->out.idx : c->in.idx;
}
