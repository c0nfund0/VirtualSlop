/* SPDX-License-Identifier: GPL-3.0-or-later */
/* fastview.c - see fastview.h. The checks are the ones the research host
 * (tools/gpup-hcs/gpup_hcs_fastview.c) ran against the guest service on
 * the owner's host, made exact: a body must be exactly what its header
 * and rectangles say. */
#include "core/fastview.h"
#include <string.h>
#if defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
#include <tmmintrin.h>
#define FV_SSSE3 1
#endif

uint64_t fv_msg_limit(uint32_t type, uint32_t w, uint32_t h)
{
    switch (type) {
    case FV_FRAME:
    case FV_FRAME24:
        if (w > FV_MAX_W || h > FV_MAX_H) return 0;
        /* rectangles may overlap (moved areas), but never cover the
         * screen more than once each: at most every rectangle's header
         * plus the whole screen's pixels at 4 bytes */
        return sizeof(struct fv_frame) + (uint64_t)FV_MAX_RECTS * sizeof(struct fv_rect) + (uint64_t)w * h * 4u;
    case FV_SHAPE: return sizeof(struct fv_shape) + (uint64_t)FV_MAX_SHAPE;
    case FV_HELLO: return sizeof(struct fv_hello);
    case FV_POINTER: return sizeof(struct fv_pointer);
    case FV_PONG: return sizeof(struct fv_ping);
    case FV_MARKACK: return sizeof(struct fv_markack);
    case FV_PTRMODE: return sizeof(struct fv_ptrmode);
    case FV_CAPTURE: return sizeof(struct fv_capture);
    default: return FV_TEXT_MAX;
    }
}

int fv_fixed_parse(const uint8_t *p, uint32_t n, void *out, size_t size)
{
    if (!p || n != size) return 0;
    memcpy(out, p, size);
    return 1;
}

int fv_hello_parse(const uint8_t *p, uint32_t n, struct fv_hello *out)
{
    struct fv_hello h;
    if (!fv_fixed_parse(p, n, &h, sizeof h)) return 0;
    if (h.w < 1 || h.h < 1 || h.w > FV_MAX_W || h.h > FV_MAX_H || !h.qpc_freq) return 0;
    if (h.capture != 1 && h.capture != 2) return 0;
    if (h.hz > 1000) return 0;
    *out = h;
    return 1;
}

#ifdef FV_SSSE3
/* w pixels of 3 bytes to 4, four at a time; returns how many it did. Each
 * step reads 16 bytes of which it uses 12, so it stops while 16 are left:
 * nothing past the row is read. */
__attribute__((target("ssse3"))) static uint32_t fv_row24_ssse3(uint8_t *d, const uint8_t *q, uint32_t w)
{
    const __m128i spread = _mm_setr_epi8(0, 1, 2, -1, 3, 4, 5, -1, 6, 7, 8, -1, 9, 10, 11, -1);
    const __m128i alpha = _mm_set1_epi32((int)0xff000000u);
    uint32_t c = 0;
    for (; w - c >= 6; c += 4, d += 16, q += 12) {
        __m128i v = _mm_loadu_si128((const __m128i *)(const void *)q);
        _mm_storeu_si128((__m128i *)(void *)d, _mm_or_si128(_mm_shuffle_epi8(v, spread), alpha));
    }
    return c;
}
#endif

static void fv_row(uint8_t *d, const uint8_t *q, uint32_t w, int bpp)
{
    uint32_t c = 0;
    if (bpp == 4) {
        memcpy(d, q, (size_t)w * 4u);
        return;
    }
#ifdef FV_SSSE3
    if (__builtin_cpu_supports("ssse3")) {
        c = fv_row24_ssse3(d, q, w);
        d += (size_t)c * 4u;
        q += (size_t)c * 3u;
    }
#endif
    for (; c < w; c++, d += 4, q += 3) {
        d[0] = q[0];
        d[1] = q[1];
        d[2] = q[2];
        d[3] = 0xff;
    }
}

int fv_frame_apply(FvFb *fb, const uint8_t *p, uint32_t n, int bpp, struct fv_frame *hdr, int *nonblack)
{
    struct fv_frame f;
    if (!fb || !fb->px || !fb->w || !fb->h || (bpp != 3 && bpp != 4) || !p || n < sizeof f) return 0;
    memcpy(&f, p, sizeof f);
    if (f.nrects > FV_MAX_RECTS) return 0;
    uint64_t off = sizeof f;
    int any = 0;
    for (uint32_t i = 0; i < f.nrects; i++) {
        struct fv_rect r;
        if (n - off < sizeof r) return 0;
        memcpy(&r, p + off, sizeof r);
        off += sizeof r;
        if (r.x < 0 || r.y < 0 || r.w <= 0 || r.h <= 0) return 0;
        if ((uint64_t)r.x + (uint64_t)r.w > fb->w || (uint64_t)r.y + (uint64_t)r.h > fb->h) return 0;
        uint32_t rw = (uint32_t)r.w, rh = (uint32_t)r.h;
        uint64_t row = (uint64_t)rw * (uint64_t)bpp, bytes = row * rh;   /* <= 7680*4320*4: no overflow */
        if (n - off < bytes) return 0;
        const uint8_t *q = p + off;
        for (uint32_t y = 0; y < rh; y++, q += row) {
            uint8_t *d = fb->px + (((uint64_t)(uint32_t)r.y + y) * fb->w + (uint32_t)r.x) * 4u;
            if (nonblack && !any)
                for (uint64_t k = 0; k < row; k += 7) any |= q[k] != 0;
            fv_row(d, q, rw, bpp);
        }
        off += bytes;
    }
    if (off != n) return 0;   /* trailing bytes: a malformed message */
    if (hdr) *hdr = f;
    if (nonblack) *nonblack = any;
    return 1;
}

int fv_shape_parse(const uint8_t *p, uint32_t n, struct fv_shape *out, const uint8_t **pixels)
{
    struct fv_shape s;
    if (!p || n < sizeof s) return 0;
    memcpy(&s, p, sizeof s);
    if (s.w < 1 || s.w > 256 || s.h < 1 || s.h > 512) return 0;
    if ((uint64_t)s.pitch * s.h != (uint64_t)n - sizeof s) return 0;
    if (s.type == 1) {
        if (s.h % 2 || s.pitch < (s.w + 7) / 8) return 0;
    } else if (s.type == 2 || s.type == 4) {
        if (s.pitch < s.w * 4) return 0;
    } else {
        return 0;
    }
    /* the hot spot is only a position: kept inside the cursor rather than refused */
    int32_t hmax = (int32_t)(s.type == 1 ? s.h / 2 : s.h) - 1;
    s.hot_x = s.hot_x < 0 ? 0 : s.hot_x > (int32_t)s.w - 1 ? (int32_t)s.w - 1 : s.hot_x;
    s.hot_y = s.hot_y < 0 ? 0 : s.hot_y > hmax ? hmax : s.hot_y;
    *out = s;
    if (pixels) *pixels = p + sizeof s;
    return 1;
}

int fv_capture_parse(const uint8_t *p, uint32_t n, struct fv_capture *out)
{
    struct fv_capture c;
    if (!fv_fixed_parse(p, n, &c, sizeof c)) return 0;
    c.desktop[sizeof c.desktop - 1] = 0;
    for (size_t i = 0; c.desktop[i]; i++)
        if (c.desktop[i] < 32 || c.desktop[i] > 126) c.desktop[i] = '?';
    *out = c;
    return 1;
}

size_t fv_text_clean(const uint8_t *p, uint32_t n, char *out, size_t outn)
{
    if (!outn) return 0;
    size_t k = n < outn - 1 ? n : outn - 1;
    for (size_t i = 0; i < k; i++) out[i] = p[i] >= 32 && p[i] < 127 ? (char)p[i] : '?';
    out[k] = 0;
    return k;
}
