/* SPDX-License-Identifier: GPL-3.0-or-later */
/* screen_core.c - see screen_core.h */
#include "screen_core.h"
#include <string.h>
#if defined(__x86_64__) || defined(__i386__)
#include <smmintrin.h>
#define SCR_X86 1
#endif

#define HOLD_FIRST_MS 300u   /* nothing was lost lately */
#define HOLD_MS 1000u        /* duplications have been lost up to 0.5 s after they were made */
#define SETTLED_MS 5000u     /* live this long: a later loss starts a new count */
#define KICK_MS 500u         /* let a display change finish first */
#define KICK_GAP_MS 2000u    /* and never more often than this */

void scr_dup_init(ScrDup *s, int winlogon, uint64_t now)
{
    memset(s, 0, sizeof *s);
    s->winlogon = winlogon;
    s->how = 1;
    s->next_try = now;
}

uint64_t scr_dup_wait(const ScrDup *s, uint64_t now)
{
    return s->next_try > now ? s->next_try - now : 0;
}

void scr_dup_kick(ScrDup *s, uint64_t now)
{
    uint64_t t = now + KICK_MS;
    if (t < s->last_try + KICK_GAP_MS) t = s->last_try + KICK_GAP_MS;
    if (t < s->next_try) s->next_try = t;
}

void scr_dup_making(ScrDup *s, uint64_t now) { s->begun = now; }

void scr_dup_opened(ScrDup *s, uint64_t now)
{
    s->made_ms = now - s->begun;
    s->opened = s->last_try = now;
    s->got = s->live = s->again = 0;
}

int scr_dup_again(const ScrDup *s)
{
    static const uint8_t wait[] = { 0, 0, 50, 100, 200 };
    int most = s->losses < 6 ? 5 : 3;   /* making one can hold the desktop up */
    return s->live || s->again >= most ? -1 : wait[s->again];
}

void scr_dup_reopened(ScrDup *s, uint64_t now)
{
    int n = s->again + 1;
    scr_dup_opened(s, now);
    s->again = n;
}

static void pause_after(ScrDup *s, uint64_t now)
{
    static const uint16_t user[] = { 300, 1000, 2000, 3000, 5000 }, logon[] = { 300, 600, 5000 };
    int n = s->winlogon ? 3 : 5, i = s->losses < 1 ? 0 : s->losses - 1;
    s->next_try = now + (s->winlogon ? logon : user)[i < n ? i : n - 1];
}

void scr_dup_failed(ScrDup *s, uint64_t now)
{
    s->got = s->live = 0;
    s->losses++;
    s->how ^= 1;
    s->last_try = now;
    pause_after(s, now);
    if (s->next_try < now + 2000) s->next_try = now + 2000;
}

int scr_dup_tick(ScrDup *s, int frame, uint64_t now)
{
    if (frame) s->got = 1;
    if (s->live || !s->got || now - s->opened < (s->losses || s->again ? HOLD_MS : HOLD_FIRST_MS)) return 0;
    s->live = 1;
    s->live_since = now;
    return 1;
}

void scr_dup_lost(ScrDup *s, uint64_t now)
{
    if (s->live && now - s->live_since >= SETTLED_MS)
        s->losses = 1;
    else {
        s->losses++;
        s->how ^= 1;   /* this way did not last: the other one next */
    }
    s->got = s->live = 0;
    s->last_try = now;
    pause_after(s, now);
}

int scr_give_up(int winlogon, int losses, int ever_live, uint64_t black_ms)
{
    return !ever_live && black_ms > 3000 && losses >= (winlogon ? 3 : 10);
}

/* ---- changed areas */
void scr_dirty_add(ScrDirty *d, ScrRect r)
{
    if (d->whole || r.r <= r.l || r.b <= r.t) return;
    for (int i = 0; i < d->n; i++) {
        ScrRect *o = &d->r[i];
        if (r.l >= o->l && r.t >= o->t && r.r <= o->r && r.b <= o->b) return;
        if (r.l <= o->l && r.t <= o->t && r.r >= o->r && r.b >= o->b) {
            *o = r;
            return;
        }
    }
    if (d->n == SCR_RECTS) {
        d->whole = 1;
        d->n = 0;
        return;
    }
    d->r[d->n++] = r;
}

/* ---- the staging textures */
void scr_ring_init(ScrRing *r)
{
    memset(r, 0, sizeof *r);
    r->wait = r->pack = -1;
}

int scr_ring_next(const ScrRing *r, uint64_t now_us, int wanted)
{
    if (r->wait < 0) return SCR_ACQUIRE;
    if (!r->ready) return SCR_MAP;
    if (wanted && r->pack < 0) return SCR_GIVE;
    return now_us - r->wait_us > SCR_STALE_US ? SCR_POLL : SCR_IDLE;
}

int scr_ring_copy(ScrRing *r, uint64_t now_us, int *drop)
{
    int k = 0;
    while (k == r->wait || k == r->pack) k++;   /* two at most are taken: k < SCR_SLOTS */
    *drop = r->wait;
    r->wait = k;
    r->ready = 0;
    r->wait_us = now_us;
    return k;
}

void scr_ring_kept(ScrRing *r, uint64_t now_us)
{
    r->wait_us = now_us;
}

void scr_ring_given(ScrRing *r)
{
    r->pack = r->wait;
    r->wait = -1;
    r->ready = 0;
}

/* ---- gaps */
void scr_gap_sent(ScrGap *g, uint64_t now)
{
    if (g->last && now - g->last > g->longest) g->longest = now - g->last;
    g->last = now;
}

uint64_t scr_gap_take(ScrGap *g, uint64_t now)
{
    uint64_t m = g->longest, open = g->last && now > g->last ? now - g->last : 0;
    g->longest = 0;
    return open > m ? open : m;
}

/* ---- packing */
size_t scr_pack_row_plain(uint8_t *dst, const uint8_t *src, size_t n, int bpp, int rgba)
{
    size_t r = rgba ? 0 : 2, b = 2 - r;
    if (bpp == 4 && !rgba) {
        memcpy(dst, src, n * 4);
        return n * 4;
    }
    for (size_t i = 0; i < n; i++, src += 4, dst += bpp) {
        dst[0] = src[b];
        dst[1] = src[1];
        dst[2] = src[r];
        if (bpp == 4) dst[3] = 0xff;
    }
    return n * (size_t)bpp;
}

#ifdef SCR_X86
int scr_pack_simd(void)
{
    static int have = -1;   /* the same answer from every thread */
    if (have < 0) have = __builtin_cpu_supports("sse4.1") ? 1 : 0;
    return have;
}

/* n a multiple of 16, src 16-byte aligned */
__attribute__((target("sse4.1"))) static void pack_sse41(uint8_t *dst, const uint8_t *src, size_t n, int bpp, int rgba)
{
    const __m128i k24 = rgba ? _mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1)
                             : _mm_setr_epi8(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1);
    const __m128i k32 = _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
    for (size_t i = 0; i < n; i += 16, src += 64) {
        __m128i *s = (__m128i *)(uintptr_t)src;   /* the intrinsic's old type is not const */
        __m128i a = _mm_stream_load_si128(s), b = _mm_stream_load_si128(s + 1);
        __m128i c = _mm_stream_load_si128(s + 2), d = _mm_stream_load_si128(s + 3);
        if (bpp == 4) {
            if (rgba) {
                a = _mm_shuffle_epi8(a, k32);
                b = _mm_shuffle_epi8(b, k32);
                c = _mm_shuffle_epi8(c, k32);
                d = _mm_shuffle_epi8(d, k32);
            }
            _mm_storeu_si128((__m128i *)(void *)dst, a);
            _mm_storeu_si128((__m128i *)(void *)(dst + 16), b);
            _mm_storeu_si128((__m128i *)(void *)(dst + 32), c);
            _mm_storeu_si128((__m128i *)(void *)(dst + 48), d);
            dst += 64;
            continue;
        }
        a = _mm_shuffle_epi8(a, k24);
        b = _mm_shuffle_epi8(b, k24);
        c = _mm_shuffle_epi8(c, k24);
        d = _mm_shuffle_epi8(d, k24);
        _mm_storeu_si128((__m128i *)(void *)dst, _mm_or_si128(a, _mm_slli_si128(b, 12)));
        _mm_storeu_si128((__m128i *)(void *)(dst + 16), _mm_or_si128(_mm_srli_si128(b, 4), _mm_slli_si128(c, 8)));
        _mm_storeu_si128((__m128i *)(void *)(dst + 32), _mm_or_si128(_mm_srli_si128(c, 8), _mm_slli_si128(d, 4)));
        dst += 48;
    }
}

size_t scr_pack_row(uint8_t *dst, const uint8_t *src, size_t n, int bpp, int rgba)
{
    size_t total = n * (size_t)bpp;
    if (scr_pack_simd() && !((uintptr_t)src & 3)) {
        size_t head = (16 - ((uintptr_t)src & 15)) / 4 % 4, body;
        if (head > n) head = n;
        dst += scr_pack_row_plain(dst, src, head, bpp, rgba);
        src += head * 4;
        n -= head;
        body = n & ~(size_t)15;
        pack_sse41(dst, src, body, bpp, rgba);
        dst += body * (size_t)bpp;
        src += body * 4;
        n -= body;
    }
    scr_pack_row_plain(dst, src, n, bpp, rgba);
    return total;
}
#else
int scr_pack_simd(void) { return 0; }
size_t scr_pack_row(uint8_t *dst, const uint8_t *src, size_t n, int bpp, int rgba)
{
    return scr_pack_row_plain(dst, src, n, bpp, rgba);
}
#endif

/* ---- mouse movement that waits */
static int32_t mouse_add(int32_t a, int32_t b)
{
    int64_t v = (int64_t)a + b;
    return v > SCR_MOUSE_MAX ? SCR_MOUSE_MAX : v < -SCR_MOUSE_MAX ? -SCR_MOUSE_MAX : (int32_t)v;
}
int scr_mouse_merge(ScrMouse *a, const ScrMouse *b, int rel, uint32_t held)
{
    if (a->buttons != held || b->buttons != held || a->wheel || b->wheel) return 0;
    a->x = rel ? mouse_add(a->x, b->x) : b->x;
    a->y = rel ? mouse_add(a->y, b->y) : b->y;
    return 1;
}
int64_t scr_lateness(int64_t *best, int64_t now_us, int64_t sent_us)
{
    int64_t d = (int64_t)((uint64_t)now_us - (uint64_t)sent_us);
    if (*best != INT64_MAX) *best += 100;
    if (d < *best) *best = d;
    return (int64_t)((uint64_t)d - (uint64_t)*best);
}
