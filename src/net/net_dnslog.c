/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_dnslog.c - see net_dnslog.h. */
#include "net/net_dnslog.h"
#include "net/net_user.h"
#include "net/net_pcap.h"
#include "core/capture.h"

typedef struct {
    HostTime t;
    uint16_t qtype;
    uint8_t src, len;
    char name[254];
    char ans[48];
} NdlEntry;
typedef struct {
    int used;
    uint16_t gport, id, qtype;
    uint8_t len;
    uint64_t t_ns;
    HostTime t;
    char name[254];
} NdlPend;
typedef struct {
    /* the options (start-up), kept for good */
    int on;
    const char *opt_path;
    uint32_t max_mb;
    /* the file; all under the device lock but `f`, the writer's once open */
    char path[1024];
    HostFile f;
    int open, failed, capped;
    uint8_t *q;                      /* the queue: qn bytes from qhead, NDL_QUEUE in all */
    uint32_t qhead, qn;
    uint64_t wr_off, queued, max, written;
    uint64_t lines, flood, dropped;  /* lines queued; not written for the rate; dropped (queue full) */
    uint64_t flood_note;             /* not written since the last note */
    uint64_t tokens, t_tok;          /* the rate's bucket: lines in 1e9ths, last refill */
    /* the last queries, and those waiting for the resolver */
    NdlEntry last[NDL_LAST];
    uint32_t last_n, last_next;
    NdlPend pend[NDL_PENDING];
    uint64_t answered, forwarded, no_reply;
} NdlCard;
static NdlCard ndl[NET_CARDS];
static void *ndl_ev;                 /* wakes the writer; made once, never freed */
static atom_t ndl_writing;           /* the writer is in host_pwrite() now (read by the exit drain) */

void ndl_set(int card, int on, const char *path, uint32_t max_mb)
{
    if (card < 0 || card >= NET_CARDS) return;
    ndl[card].on = on;
    ndl[card].opt_path = path;
    ndl[card].max_mb = max_mb ? max_mb : NDL_MB_DEFAULT;
}
int ndl_on(void) { return ndl[net_cur].on; }

/* ------------------------------------------------ lines */
static const char *const ndl_src_name[] = { "hosts", "sinkhole", "resolver", "isolated", "nat" };
static int ndl_time(const HostTime *t, char *o, size_t n)
{
    return snprintf(o, n, "%04d-%02d-%02dT%02d:%02d:%02d%s", t->year % 10000, t->month % 100, t->day % 100,
                    t->hour % 100, t->min % 100, t->sec % 100, g_rtc_utc ? "Z" : "");
}
/* One line (with its newline) into o (n >= 1100); its length. */
static uint32_t ndl_line(const NdlEntry *e, char *o, size_t n)
{
    char nm[NDNS_ESC_MAX], tb[16];
    net_dns_escape(e->name, e->len, nm);
    int k = ndl_time(&e->t, o, n);
    if (k < 0) return 0;
    int w = snprintf(o + k, n - (size_t)k, " %s %s %s %s\n", e->len ? net_dns_type_name(e->qtype, tb) : "-", e->len ? nm : "-",
                     e->ans, ndl_src_name[e->src < 5 ? e->src : 4]);
    if (w < 0 || (size_t)(k + w) >= n) return 0;
    return (uint32_t)(k + w);
}
static void ndl_put(NdlCard *k, const char *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; ) {
        uint32_t at = (k->qhead + k->qn) % NDL_QUEUE, m = NDL_QUEUE - at < n - i ? NDL_QUEUE - at : n - i;
        memcpy(k->q + at, p + i, m);
        k->qn += m; i += m;
    }
}
/* Queue text for the file (lock held): within the cap and the queue. */
static void ndl_queue(NdlCard *k, const char *s, uint32_t n)
{
    if (!k->open || k->failed || k->capped) return;
    if (k->queued + n > k->max) {
        k->capped = 1;
        vlog(LOG_NOTE, "dns-log: %s reached its %u MB (dns-log-max); logging to it stopped", k->path, (unsigned)(k->max >> 20));
        return;
    }
    if (NDL_QUEUE - k->qn < n) { k->dropped++; return; }
    int wake = k->qn == 0;
    ndl_put(k, s, n);
    k->queued += n;
    if (wake && ndl_ev) host_event_set(ndl_ev);
}
/* The rate: 1 = this line may be written. */
static int ndl_rate_ok(NdlCard *k, uint64_t now)
{
    const uint64_t unit = 1000000000ull, top = (uint64_t)NDL_BURST * unit;
    uint64_t dt = now > k->t_tok ? now - k->t_tok : 0;
    k->t_tok = now;
    k->tokens = dt >= top / NDL_RATE ? top : k->tokens + dt * NDL_RATE;
    if (k->tokens > top) k->tokens = top;
    if (k->tokens < unit) return 0;
    k->tokens -= unit;
    return 1;
}
static void ndl_flood_note(NdlCard *k)
{
    if (!k->flood_note) return;
    char b[160];
    int w = snprintf(b, sizeof b, "# %llu queries not logged (more than %u a second)\n", (unsigned long long)k->flood_note, NDL_RATE);
    k->flood_note = 0;
    if (w > 0) ndl_queue(k, b, (uint32_t)w);
}
/* A query's line: kept among the last, and written if the rate allows. */
static void ndl_emit(NdlCard *k, const HostTime *t, uint16_t qtype, const char *name, uint32_t len, const char *ans, int src)
{
    NdlEntry *e = &k->last[k->last_next];
    k->last_next = (k->last_next + 1) % NDL_LAST;
    if (k->last_n < NDL_LAST) k->last_n++;
    e->t = *t; e->qtype = qtype; e->src = (uint8_t)src;
    e->len = (uint8_t)(len > 253 ? 253 : len);
    memcpy(e->name, name, e->len);
    snprintf(e->ans, sizeof e->ans, "%s", ans);
    k->lines++;
    if (!k->open) return;
    if (!ndl_rate_ok(k, host_ns())) { k->flood++; k->flood_note++; return; }
    ndl_flood_note(k);   /* the rate allows lines again: first say how many were left out */
    char b[1100];
    uint32_t n = ndl_line(e, b, sizeof b);
    if (n) ndl_queue(k, b, n);
}

void ndl_answered(const NdnsQuery *q, const char *answer, int src)
{
    NdlCard *k = &ndl[net_cur];
    if (!k->on) return;
    HostTime t;
    host_time(&t);
    if (src == NDL_RESOLVER) k->forwarded++; else k->answered++;
    ndl_emit(k, &t, q->ok ? q->qtype : 0, q->name, q->ok ? q->len : 0, answer, src);
}

static void ndl_pend_done(NdlCard *k, NdlPend *p, const char *ans)
{
    ndl_emit(k, &p->t, p->qtype, p->name, p->len, ans, NDL_RESOLVER);
    p->used = 0;
}
void ndl_forwarded(uint16_t gport, const NdnsQuery *q)
{
    NdlCard *k = &ndl[net_cur];
    if (!k->on) return;
    k->forwarded++;
    NdlPend *p = NULL, *old = NULL;
    for (uint32_t i = 0; i < NDL_PENDING && !p; i++) {
        NdlPend *x = &k->pend[i];
        if (!x->used) p = x;
        else if (x->gport == gport && x->id == q->id) p = x;   /* asked again (a retry): the newer one waits */
        else if (!old || x->t_ns < old->t_ns) old = x;
    }
    if (p && p->used) ndl_pend_done(k, p, "no-reply");
    if (!p) { k->no_reply++; ndl_pend_done(k, old, "no-reply"); p = old; }   /* full: the oldest makes room */
    p->used = 1; p->gport = gport; p->id = q->id; p->qtype = q->qtype;
    p->len = (uint8_t)(q->len > 253 ? 253 : q->len);
    memcpy(p->name, q->name, p->len);
    p->t_ns = host_ns();
    host_time(&p->t);
}
void ndl_reply(uint16_t gport, const uint8_t *m, uint32_t n)
{
    NdlCard *k = &ndl[net_cur];
    if (!k->on) return;
    uint16_t id;
    unsigned rc;
    NdnsAddr ad;
    int readable = net_dns_reply(m, n, &id, &rc, &ad);
    if (n < 12) return;
    for (uint32_t i = 0; i < NDL_PENDING; i++) {
        NdlPend *p = &k->pend[i];
        if (!p->used || p->gport != gport || p->id != id) continue;
        static const char *const rcn[6] = { "NODATA", "FORMERR", "SERVFAIL", "NXDOMAIN", "NOTIMP", "REFUSED" };
        char a[48];
        if (!readable) snprintf(a, sizeof a, "unreadable");
        else if (ad.has6 && !rc && p->qtype == 28) net_dns_ip6_text(ad.ip6, a);
        else if (ad.has4 && !rc) snprintf(a, sizeof a, "%u.%u.%u.%u", ad.ip4 >> 24, (ad.ip4 >> 16) & 255, (ad.ip4 >> 8) & 255, ad.ip4 & 255);
        else if (ad.has6 && !rc) net_dns_ip6_text(ad.ip6, a);
        else if (rc < 6) snprintf(a, sizeof a, "%s", rcn[rc]);
        else snprintf(a, sizeof a, "RCODE%u", rc);
        ndl_pend_done(k, p, a);
        return;
    }
}
void ndl_poll(uint64_t now)
{
    NdlCard *k = &ndl[net_cur];
    if (!k->on) return;
    for (uint32_t i = 0; i < NDL_PENDING; i++)
        if (k->pend[i].used && now > k->pend[i].t_ns && now - k->pend[i].t_ns > NDL_WAIT_NS) { k->no_reply++; ndl_pend_done(k, &k->pend[i], "no-reply"); }
    if (k->flood_note && k->open && ndl_rate_ok(k, now)) ndl_flood_note(k);
}

/* ------------------------------------------------ the file */
/* Lock held: the next piece of card c's queue into b, its offset in *off. */
static uint32_t ndl_take(NdlCard *k, uint8_t *b, uint64_t *off)
{
    uint32_t got = k->qn < NDL_CHUNK ? k->qn : NDL_CHUNK;
    if (got > NDL_QUEUE - k->qhead) got = NDL_QUEUE - k->qhead;
    if (!got) return 0;
    memcpy(b, k->q + k->qhead, got);
    k->qhead = (k->qhead + got) % NDL_QUEUE;
    k->qn -= got;
    *off = k->wr_off;
    k->wr_off += got;
    return got;
}
static void ndl_failed(NdlCard *k)   /* lock held */
{
    k->qn = 0;
    if (!k->failed++) vlog(LOG_WARN, "dns-log: writing %s failed; logging to it stopped", k->path);
}
static void ndl_writer(void *arg)
{
    (void)arg;
    uint8_t *b = (uint8_t *)malloc(NDL_CHUNK);
    for (;;) {
        NdlCard *k = NULL;
        uint64_t off = 0;
        uint32_t got = 0;
        LOCK();
        for (int c = 0; c < NET_CARDS && !got; c++) {
            if (!ndl[c].open || ndl[c].failed) continue;
            if (!b) { ndl_failed(&ndl[c]); continue; }
            if ((got = ndl_take(&ndl[c], b, &off)) != 0) k = &ndl[c];
        }
        if (got) ATOM_XCHG(&ndl_writing, 1);
        UNLOCK();
        if (!got) { host_event_wait(ndl_ev, 500); continue; }
        int ok = host_pwrite(k->f, off, b, got);
        ATOM_XCHG(&ndl_writing, 0);
        LOCK();
        if (ok) k->written += got; else ndl_failed(k);
        UNLOCK();
    }
}
/* At exit: what is queued, written by this thread (the lock is recursive;
 * the writer cannot take another piece meanwhile). */
static void ndl_atexit(void)
{
    LOCK();
    static uint8_t b[NDL_CHUNK];
    for (int i = 0; i < 100 && ATOM_LOAD(&ndl_writing); i++) host_sleep_ms(10);   /* its piece goes first */
    for (int c = 0; c < NET_CARDS; c++) {
        NdlCard *k = &ndl[c];
        if (!k->open || !k->q) continue;
        ndl_flood_note(k);
        uint64_t off;
        uint32_t got;
        while (!k->failed && (got = ndl_take(k, b, &off)) != 0)
            if (host_pwrite(k->f, off, b, got)) k->written += got; else ndl_failed(k);
    }
    UNLOCK();
}

int ndl_start(char *err, size_t errn)
{
    int any = 0;
    for (int c = 0; c < net_ncards() && c < NET_CARDS; c++) {
        NdlCard *k = &ndl[c];
        if (!k->on || k->open) continue;
        if (!net_cap_create) { snprintf(err, errn, "dns-log: not in this build"); return 0; }
        HostTime t;
        host_time(&t);
        char path[1024];
        int reuse = 1;
        if (k->opt_path) {
            if (strlen(k->opt_path) >= sizeof path) { snprintf(err, errn, "dns-log=: the file's path is too long"); return 0; }   /* a cut one is another file */
            snprintf(path, sizeof path, "%s", k->opt_path);
        } else {
            char ext[32];
            snprintf(ext, sizeof ext, c ? "-card%d-dns.log" : "-dns.log", c);
            if (!capture_new_path(&t, ext, path, sizeof path)) { snprintf(err, errn, "dns-log: no free name in %s", capture_dir()); return 0; }
            reuse = 0;
        }
        uint8_t *q = (uint8_t *)malloc(NDL_QUEUE);
        if (!q) { snprintf(err, errn, "dns-log: out of memory"); return 0; }
        HostFile f = 0;   /* (MSVC C4703: set by net_cap_create) */
        uint64_t epoch = 0;
        char why[1200];
        if (!net_cap_create(path, reuse, &f, &epoch, why, sizeof why)) { free(q); snprintf(err, errn, "dns-log=%s", why); return 0; }
        LOCK();
        snprintf(k->path, sizeof k->path, "%s", path);
        k->f = f; k->q = q; k->qhead = k->qn = 0; k->wr_off = k->queued = k->written = 0;
        k->max = (uint64_t)k->max_mb << 20;
        k->tokens = (uint64_t)NDL_BURST * 1000000000ull; k->t_tok = host_ns();
        k->open = 1;
        char ts[40], h[200];
        ndl_time(&t, ts, sizeof ts);
        int w = snprintf(h, sizeof h, "# vslop DNS log of network card %d, started %s; a line a query: time, type, name, answer, source\n", c, ts);
        if (w > 0 && (size_t)w < sizeof h) ndl_queue(k, h, (uint32_t)w);
        UNLOCK();
        vlog(LOG_NOTE, "dns-log: card %d's DNS queries into %s (at most %u MB)", c, path, (unsigned)k->max_mb);
        any = 1;
    }
    static int started;   /* one writer for every card's log */
    if (!any || started) return 1;
    if (!(ndl_ev = host_event_new()) || !host_thread(ndl_writer, NULL)) {
        snprintf(err, errn, "dns-log: no thread to write the log");
        return 0;
    }
    started = 1;
    atexit(ndl_atexit);
    return 1;
}

/* ------------------------------------------------ the control port */
int ndl_text(int card, unsigned n, char *out, size_t outn)
{
    out[0] = 0;
    if (card < 0 || card >= NET_CARDS || card >= net_ncards()) { snprintf(out, outn, "dns log: no network card %d", card); return 0; }
    if (n < 1) n = 1;
    if (n > NDL_LAST) n = NDL_LAST;
    LOCK();
    NdlCard *k = &ndl[card];
    if (!k->on) { UNLOCK(); snprintf(out, outn, "dns log: card %d has no dns-log", card); return 0; }
    uint32_t have = k->last_n < n ? k->last_n : n;
    size_t o = 0;
    for (uint32_t i = 0; i < have; i++) {
        const NdlEntry *e = &k->last[(k->last_next + NDL_LAST - have + i) % NDL_LAST];
        char b[1100];
        uint32_t l = ndl_line(e, b, sizeof b);
        if (!l || o + l + 1 > outn) break;
        memcpy(out + o, b, l); o += l;
        out[o] = 0;
    }
    UNLOCK();
    return 1;
}

void ndl_stat(char *out, size_t n)
{
    size_t o = 0;
    out[0] = 0;
    LOCK();
    for (int c = 0; c < NET_CARDS && c < net_ncards(); c++) {
        const NdlCard *k = &ndl[c];
        if (!k->on) continue;
        int w = snprintf(out + o, n - o, "dns-log card %d: %s, %s: %llu queries (%llu answered here, %llu forwarded, %llu without reply), "
                         "%llu not logged for the rate, %llu dropped, %.1f MB written\n", c,
                         k->failed ? "failed" : k->capped ? "stopped at dns-log-max" : k->open ? "on" : "off", k->path[0] ? k->path : "-",
                         (unsigned long long)k->lines, (unsigned long long)k->answered, (unsigned long long)k->forwarded,
                         (unsigned long long)k->no_reply, (unsigned long long)k->flood, (unsigned long long)k->dropped,
                         (double)k->written / 1048576.0);
        if (w < 0 || (size_t)w >= n - o) break;
        o += (size_t)w;
        uint32_t have = k->last_n < 3 ? k->last_n : 3;
        for (uint32_t i = 0; i < have; i++) {
            char b[1100];
            uint32_t l = ndl_line(&k->last[(k->last_next + NDL_LAST - have + i) % NDL_LAST], b, sizeof b);
            if (!l || o + l + 3 > n) break;
            out[o++] = ' '; out[o++] = ' ';
            memcpy(out + o, b, l); o += l;
            out[o] = 0;
        }
    }
    UNLOCK();
}
