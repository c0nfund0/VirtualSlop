/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fastaudio.c - see fastaudio.h. */
#include "core/fastaudio.h"
#include <string.h>

uint32_t fa_msg_limit(uint32_t type, int hello)
{
    if (!hello) return type == FA_HELLO ? (uint32_t)sizeof(struct fa_hello) : 0;
    switch (type) {
    case FA_HELLO: return 0;   /* only once (fa_hello_parse() refuses the empty one) */
    case FA_PCM: return FA_PCM_FRAMES * 4u;
    case FA_IDLE: return 0;
    case FA_REC: return (uint32_t)sizeof(struct fa_switch);
    default: return FA_TEXT_MAX;
    }
}

int fa_hello_parse(const uint8_t *p, uint32_t n, struct fa_hello *out)
{
    struct fa_hello h;
    if (!p || n != sizeof h) return 0;
    memcpy(&h, p, sizeof h);
    if (h.rate != FA_RATE || h.channels != 2 || h.bits != 16) return 0;
    *out = h;
    return 1;
}

int fa_switch_parse(const uint8_t *p, uint32_t n, int *on)
{
    struct fa_switch s;
    if (!p || n != sizeof s) return 0;
    memcpy(&s, p, sizeof s);
    if (s.on > 1) return 0;
    *on = (int)s.on;
    return 1;
}

uint32_t fa_pcm_frames(uint32_t n, uint32_t frame, uint32_t max)
{
    if (!frame || !n || n % frame || n / frame > max) return 0;
    return n / frame;
}

/* ---- the buffer */
/* The level is looked at once a take(); its steps (one packet, one period)
 * are smoothed over about a second. The correction is then a proportional
 * part - an error of E frames is worked off at E/10 frames a second - and
 * an integral one a quarter of its square, so the two together settle
 * without swinging. */
#define FA_KP 0.1                 /* 1/s */
#define FA_KI (FA_KP * FA_KP / 4) /* 1/s^2 */

void fa_buf_init(FaBuf *b)
{
    memset(b, 0, sizeof *b);
    b->target = FA_TARGET;
}

static void fa_drop_to(FaBuf *b, uint32_t level)
{
    uint32_t have = fa_buf_level(b);
    if (have <= level) return;
    b->dropped += have - level;
    b->r += have - level;
    b->avg = level;
}

void fa_buf_put(FaBuf *b, const int16_t *in, int ch, uint32_t frames)
{
    if (!frames || frames > FA_MAXQ) return;
    b->ending = 0;
    if (b->dry) {
        b->dry = 0;
        b->underruns++;
        b->calm = 0;
        b->target = b->target + 240u > FA_TARGET_MAX ? FA_TARGET_MAX : b->target + 240u;
    }
    for (uint32_t i = 0; i < frames; i++) {
        if (fa_buf_level(b) == FA_RING) { b->r++; b->dropped++; }
        int16_t *d = b->s[b->w & (FA_RING - 1)];
        d[0] = in[(size_t)i * (size_t)ch];
        d[1] = in[(size_t)i * (size_t)ch + (ch > 1 ? 1u : 0u)];
        b->w++;
    }
    if (fa_buf_level(b) > FA_MAXQ) fa_drop_to(b, b->target);
}

void fa_buf_end(FaBuf *b)
{
    b->ending = 1;
    if (b->dry) b->r = b->w;   /* the last two frames, which waited for more: no click of their own now */
    b->dry = 0;
}

static void fa_control(FaBuf *b, uint32_t n)
{
    double dt = (double)n / FA_RATE, lvl = (double)fa_buf_level(b) - b->frac;
    b->avg += (lvl - b->avg) * (dt < 1.0 ? dt : 1.0);
    double err = b->avg - (double)b->target;
    b->learnt += FA_KI * err * dt * 1e6 / FA_RATE;
    if (b->learnt > FA_DRIFT_PPM / 2) b->learnt = FA_DRIFT_PPM / 2;
    if (b->learnt < -FA_DRIFT_PPM / 2) b->learnt = -FA_DRIFT_PPM / 2;
    b->ppm = b->learnt + FA_KP * err * 1e6 / FA_RATE;
    if (b->ppm > FA_DRIFT_PPM) b->ppm = FA_DRIFT_PPM;
    if (b->ppm < -FA_DRIFT_PPM) b->ppm = -FA_DRIFT_PPM;
}

/* between p1 and p2 at t (0..1): a cubic through the four; t 0 gives p1 exactly */
static int16_t fa_cubic(int p0, int p1, int p2, int p3, double t)
{
    double a = -0.5 * p0 + 1.5 * p1 - 1.5 * p2 + 0.5 * p3;
    double c = p0 - 2.5 * p1 + 2.0 * p2 - 0.5 * p3;
    double e = -0.5 * p0 + 0.5 * p2;
    double v = ((a * t + c) * t + e) * t + p1;
    v += v < 0 ? -0.5 : 0.5;
    return v > 32767.0 ? 32767 : v < -32768.0 ? -32768 : (int16_t)v;
}

int fa_buf_take(FaBuf *b, int16_t *out, uint32_t n)
{
    uint32_t i = 0;
    if (!b->playing && fa_buf_level(b) && (fa_buf_level(b) >= b->target || b->ending)) {
        b->playing = 1;
        b->frac = 0;
        b->high = 0;
        b->avg = b->target;   /* from the learnt rate: what the last packet put over the target is no error yet */
        b->ppm = b->learnt;
    }
    if (b->playing) {
        b->high = fa_buf_level(b) > b->target + FA_HIGH ? b->high + n : 0;
        if (b->high > FA_HIGH_FOR) {
            fa_drop_to(b, b->target);
            b->high = 0;
        }
        if (!b->ending) fa_control(b, n);
        double step = 1.0 + b->ppm / 1e6;
        for (; i < n; i++) {
            uint32_t have = fa_buf_level(b);
            /* two frames ahead are needed; the last ones of a stream that ends use what is there */
            if (have < (b->ending ? 1u : 3u)) break;
            const int16_t *p1 = b->s[b->r & (FA_RING - 1)];
            const int16_t *p0 = b->s[(b->r - 1) & (FA_RING - 1)];   /* the frame before: still in the ring (or 0 at the very start) */
            const int16_t *p2 = have > 1 ? b->s[(b->r + 1) & (FA_RING - 1)] : p1;
            const int16_t *p3 = have > 2 ? b->s[(b->r + 2) & (FA_RING - 1)] : p2;
            out[2 * i] = fa_cubic(p0[0], p1[0], p2[0], p3[0], b->frac);
            out[2 * i + 1] = fa_cubic(p0[1], p1[1], p2[1], p3[1], b->frac);
            b->frac += step;
            uint32_t k = (uint32_t)b->frac;
            if (k > have) k = have;
            b->r += k;
            b->frac -= (double)(uint32_t)b->frac;
        }
        b->calm += i;
        if (i < n) {   /* dry */
            b->playing = 0;
            if (b->ending) b->r = b->w;
            else b->dry = 1;
        } else if (b->calm >= 10u * FA_RATE && b->target > FA_TARGET) {   /* 10 s without one: 1 ms closer */
            b->target -= 48u;
            b->calm = 0;
        }
    }
    if (i < n) memset(out + 2 * (size_t)i, 0, (size_t)(n - i) * 4);
    return i > 0;
}
