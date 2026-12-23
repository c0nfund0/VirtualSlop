/* SPDX-License-Identifier: GPL-3.0-or-later */
/* net_rate.c - bandwidth limits per network card: see net_rate.h. */
#include "net/net_rate.h"
#include "core/base.h"
#include "net/net_user.h"   /* NET_CARDS */

/* ------------------------------------------------------------ the bucket */
void nr_bucket_init(NrBucket *b, uint64_t bits_per_s, uint64_t now)
{
    memset(b, 0, sizeof *b);
    if (!bits_per_s) return;
    b->bps = bits_per_s / 8u;
    if (!b->bps) b->bps = 1;
    /* bps <= NR_RATE_MAX / 8 = 1.25e10: bps * NR_BURST_NS fits in 64 bits */
    b->burst = b->bps * NR_BURST_NS / 1000000000ull;
    if (b->burst < NR_BURST_MIN) b->burst = NR_BURST_MIN;
    b->credit = (int64_t)b->burst;
    b->t = now;
}
void nr_bucket_refill(NrBucket *b, uint64_t now)
{
    if (!b->bps) return;
    if (now <= b->t) return;   /* clocks of two threads may disagree by a little */
    uint64_t dt = now - b->t;
    b->t = now;
    /* whole seconds and the rest apart: frac * bps < 1e9 * 1.25e10 fits in
     * 64 bits; 16 s pay any debt (at most NR_FRAME_MAX, at least 8000 a
     * second) and fill any burst */
    uint64_t s = dt / 1000000000ull, frac = dt % 1000000000ull;
    if (s >= 16) { b->credit = (int64_t)b->burst; b->rem = 0; return; }
    uint64_t v = frac * b->bps + b->rem;
    b->rem = v % 1000000000ull;
    int64_t add = (int64_t)(s * b->bps + v / 1000000000ull);   /* < 16 * 1.25e10 + 1.25e10 */
    if (b->credit + add >= (int64_t)b->burst) { b->credit = (int64_t)b->burst; b->rem = 0; }
    else b->credit += add;
}
int nr_bucket_ready(NrBucket *b, uint64_t now)
{
    nr_bucket_refill(b, now);
    return !b->bps || b->credit >= 0;
}
void nr_bucket_spend(NrBucket *b, uint32_t n)
{
    if (b->bps) b->credit -= (int64_t)n;   /* n <= NR_FRAME_MAX: the debt stays tiny against int64 */
}
uint64_t nr_bucket_wait_ns(const NrBucket *b)
{
    if (!b->bps || b->credit >= 0) return 0;
    /* debt <= NR_FRAME_MAX + burst: debt * 1e9 fits; rem < 1e9 <= debt * 1e9 */
    uint64_t need = (uint64_t)-b->credit * 1000000000ull - b->rem;
    return (need + b->bps - 1) / b->bps;
}

/* ------------------------------------------------------------- the queue
 * Records in a byte ring: 4 bytes length, 2 bytes gso, the frame. A record
 * may wrap around the end of the ring; copies go in two pieces. */
#define NR_REC 6u
static void nr_ring_put(NrQueue *q, uint32_t at, const uint8_t *s, uint32_t n)
{
    at %= q->cap;
    uint32_t k = q->cap - at < n ? q->cap - at : n;
    memcpy(q->p + at, s, k);
    memcpy(q->p, s + k, n - k);
}
static void nr_ring_get(const NrQueue *q, uint32_t at, uint8_t *d, uint32_t n)
{
    at %= q->cap;
    uint32_t k = q->cap - at < n ? q->cap - at : n;
    memcpy(d, q->p + at, k);
    memcpy(d + k, q->p, n - k);
}
int nr_queue_push(NrQueue *q, const uint8_t *f, uint32_t n, uint16_t gso)
{
    if (!n || n > NR_FRAME_MAX || q->frames >= NR_QUEUE_FRAMES) return 0;
    uint32_t need = NR_REC + n;
    if (!q->limit) q->limit = NR_QUEUE_MIN;
    if (q->limit < NR_QUEUE_MIN) q->limit = NR_QUEUE_MIN;
    if (q->limit > NR_QUEUE_MAX) q->limit = NR_QUEUE_MAX;
    if (q->used + need > q->limit) return 0;
    if (!q->p) {
        q->p = (uint8_t *)malloc(q->limit);
        if (!q->p) return 0;   /* no memory: the frame is dropped, nothing else changes */
        q->cap = q->limit;
        q->head = q->used = q->frames = 0;
    }
    if (q->used + need > q->cap) return 0;   /* the limit was raised after the ring was made */
    uint8_t h[NR_REC];
    h[0] = (uint8_t)n; h[1] = (uint8_t)(n >> 8); h[2] = (uint8_t)(n >> 16); h[3] = (uint8_t)(n >> 24);
    h[4] = (uint8_t)gso; h[5] = (uint8_t)(gso >> 8);
    uint32_t tail = (q->head + q->used) % q->cap;
    nr_ring_put(q, tail, h, NR_REC);
    nr_ring_put(q, tail + NR_REC, f, n);
    q->used += need;
    q->frames++;
    return 1;
}
uint32_t nr_queue_peek(const NrQueue *q, uint8_t *out, uint16_t *gso)
{
    if (!q->frames || !q->p) return 0;
    uint8_t h[NR_REC];
    nr_ring_get(q, q->head, h, NR_REC);
    uint32_t n = (uint32_t)h[0] | (uint32_t)h[1] << 8 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 24;
    if (!n || n > NR_FRAME_MAX || NR_REC + n > q->used) return 0;   /* only push() writes: cannot happen */
    if (gso) *gso = (uint16_t)(h[4] | h[5] << 8);
    if (out) nr_ring_get(q, q->head + NR_REC, out, n);
    return n;
}
void nr_queue_pop(NrQueue *q)
{
    uint32_t n = nr_queue_peek(q, NULL, NULL);
    if (!n) return;
    q->head = (q->head + NR_REC + n) % q->cap;
    q->used -= NR_REC + n;
    q->frames--;
    if (!q->frames) q->head = q->used = 0;
}
void nr_queue_clear(NrQueue *q) { q->head = q->used = q->frames = 0; }
uint32_t nr_queue_bytes(uint64_t bits_per_s)
{
    uint64_t b = bits_per_s / 8u / 5u;   /* a fifth of a second */
    if (b < NR_QUEUE_MIN) b = NR_QUEUE_MIN;
    if (b > NR_QUEUE_MAX) b = NR_QUEUE_MAX;
    return (uint32_t)b;
}

/* ----------------------------------------------------------- the options */
/* "10M" -> 10000000: digits, an optional k/K, m/M or g/G. 0 = wrong. */
static uint64_t nr_parse_rate(const char *p, size_t n)
{
    uint64_t v = 0;
    size_t i = 0;
    for (; i < n && p[i] >= '0' && p[i] <= '9'; i++) {
        if (v > NR_RATE_MAX) return 0;   /* stops long before overflow */
        v = v * 10u + (uint64_t)(p[i] - '0');
    }
    if (!i) return 0;
    uint64_t mul = 1;
    if (i < n) {
        char c = p[i++];
        if (c == 'k' || c == 'K') mul = 1000u;
        else if (c == 'm' || c == 'M') mul = 1000000u;
        else if (c == 'g' || c == 'G') mul = 1000000000u;
        else return 0;
    }
    if (i != n || v > NR_RATE_MAX / mul) return 0;
    v *= mul;
    return v >= NR_RATE_MIN && v <= NR_RATE_MAX ? v : 0;
}
int nr_parse_opt(const char *p, size_t n, uint64_t *in, uint64_t *out, char *err, size_t errn)
{
    int which;   /* 3 both, 1 in, 2 out */
    size_t k;
    if (n >= 5 && !strncmp(p, "rate=", 5)) which = 3, k = 5;
    else if (n >= 8 && !strncmp(p, "rate-in=", 8)) which = 1, k = 8;
    else if (n >= 9 && !strncmp(p, "rate-out=", 9)) which = 2, k = 9;
    else return 0;
    uint64_t v = nr_parse_rate(p + k, n - k);
    if (!v) {
        snprintf(err, errn, "%.*s: a rate in bits a second, 64k to 100G (e.g. rate=10M)", (int)(n > 40 ? 40 : n), p);
        return -1;
    }
    /* rate= sets what rate-in=/rate-out= did not (in either order) */
    if (which == 3) { if (!*in) *in = v; if (!*out) *out = v; }
    if (which == 1) *in = v;
    if (which == 2) *out = v;
    return 1;
}
void nr_format(uint64_t v, char *out, size_t n)
{
    if (v && !(v % 1000000000u)) snprintf(out, n, "%lluG", (unsigned long long)(v / 1000000000u));
    else if (v && !(v % 1000000u)) snprintf(out, n, "%lluM", (unsigned long long)(v / 1000000u));
    else if (v && !(v % 1000u)) snprintf(out, n, "%lluk", (unsigned long long)(v / 1000u));
    else snprintf(out, n, "%llu", (unsigned long long)v);
}

/* ------------------------------------------------------------ the cards */
typedef struct {
    uint64_t bits;         /* the option; 0 = no limit */
    NrBucket b;
    NrQueue q;
    int waiting;           /* q.frames != 0, for nr_active() without the lock */
    uint64_t passed, queued, dropped;
} NrDir;
static NrDir nrd[NET_CARDS][2];

static NrDir *nr_dir(int card, int dir)
{
    if (card < 0 || card >= NET_CARDS || (dir != NR_IN && dir != NR_OUT)) return NULL;
    return &nrd[card][dir];
}
void nr_set(int card, uint64_t in_bps, uint64_t out_bps)
{
    if (card < 0 || card >= NET_CARDS) return;
    for (int d = 0; d < 2; d++) {
        NrDir *x = &nrd[card][d];
        nr_queue_clear(&x->q);
        free(x->q.p);
        memset(x, 0, sizeof *x);
        x->bits = d == NR_IN ? in_bps : out_bps;
        x->q.limit = nr_queue_bytes(x->bits);
        nr_bucket_init(&x->b, x->bits, host_ns());
    }
}
uint64_t nr_get(int card, int dir) { NrDir *x = nr_dir(card, dir); return x ? x->bits : 0; }
int nr_limited(int card, int dir) { NrDir *x = nr_dir(card, dir); return x && x->bits; }
int nr_clear(int card, int dir)
{
    NrDir *x = nr_dir(card, dir);
    if (!x || !x->bits) return 1;
    return !x->q.frames && nr_bucket_ready(&x->b, host_ns());
}
int nr_admit(int card, int dir, const uint8_t *f, uint32_t n, uint16_t gso)
{
    NrDir *x = nr_dir(card, dir);
    if (!x || !x->bits) return NR_PASS;
    if (n < 14 || n > NR_FRAME_MAX) { x->dropped++; return NR_DROPPED; }
    if (!x->q.frames && nr_bucket_ready(&x->b, host_ns())) {
        nr_bucket_spend(&x->b, n);
        x->passed++;
        return NR_PASS;
    }
    if (!nr_queue_push(&x->q, f, n, gso)) { x->dropped++; return NR_DROPPED; }
    x->queued++;
    (void)ATOM_XCHG(&x->waiting, 1);
    return NR_QUEUED;
}
uint32_t nr_next(int card, int dir, uint8_t *out, uint16_t *gso)
{
    NrDir *x = nr_dir(card, dir);
    if (!x || !x->q.frames) return 0;
    if (!nr_bucket_ready(&x->b, host_ns())) return 0;
    return nr_queue_peek(&x->q, out, gso);
}
void nr_take(int card, int dir, uint32_t n)
{
    NrDir *x = nr_dir(card, dir);
    if (!x || !x->q.frames) return;
    nr_bucket_spend(&x->b, n);
    nr_queue_pop(&x->q);
    x->passed++;
    if (!x->q.frames) (void)ATOM_XCHG(&x->waiting, 0);
}
void nr_refund(int card, int dir, uint32_t n)
{
    NrDir *x = nr_dir(card, dir);
    if (!x || !x->bits) return;
    x->b.credit += (int64_t)n;
    if (x->b.credit > (int64_t)x->b.burst) x->b.credit = (int64_t)x->b.burst;
    if (x->passed) x->passed--;
}
void nr_reset(int card)
{
    for (int d = 0; d < 2; d++) {
        NrDir *x = nr_dir(card, d);
        if (!x || !x->bits) continue;
        x->dropped += x->q.frames;
        nr_queue_clear(&x->q);
        (void)ATOM_XCHG(&x->waiting, 0);
        nr_bucket_init(&x->b, x->bits, host_ns());
    }
}
int nr_active(void)
{
    for (int c = 0; c < NET_CARDS; c++)
        for (int d = 0; d < 2; d++)
            if (ATOM_LOAD(&nrd[c][d].waiting)) return 1;
    return 0;
}
void nr_stat(char *out, size_t n)
{
    size_t k = 0;
    out[0] = 0;
    for (int c = 0; c < NET_CARDS; c++) {
        const NrDir *i = &nrd[c][NR_IN], *o = &nrd[c][NR_OUT];
        if (!i->bits && !o->bits) continue;
        char a[24], b[24];
        nr_format(i->bits, a, sizeof a); nr_format(o->bits, b, sizeof b);
        int r = snprintf(out + k, n - k, "rate card %d: in %s (%llu passed, %llu waited, %llu dropped, %u waiting), out %s (%llu passed, %llu waited, %llu dropped, %u waiting)\n",
                         c, i->bits ? a : "-", (unsigned long long)i->passed, (unsigned long long)i->queued,
                         (unsigned long long)i->dropped, i->q.frames, o->bits ? b : "-", (unsigned long long)o->passed,
                         (unsigned long long)o->queued, (unsigned long long)o->dropped, o->q.frames);
        if (r < 0 || (size_t)r >= n - k) break;
        k += (size_t)r;
    }
}
