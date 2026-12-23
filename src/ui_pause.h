/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ui_pause.h - what a paused VM's window shows: the picture shaded dark,
 * a big pause mark (two bars in a ring) in the middle, and below it
 * "Paused" and how to resume. Drawn into the window's copy of the
 * picture (display_render()'s buffer, 0x00RRGGBB) after it is rendered,
 * so the guest's own memory, VNC and recordings are untouched. Both VM
 * windows (src/vslop.c on Windows, src/ui_sdl.h) call it; it was added
 * after a pause from a typed capital P (host key Right Shift) looked
 * like a hang because only the title bar said so.
 *
 * Sizes follow the picture's height (h / 400, the text mode's height, at
 * least 1), so the mark and the words keep their size on screen when a
 * big picture is shown scaled down. Text is the 8x16 VGA font, ASCII.
 * Safe for any w, h (nothing drawn outside the buffer; w or h <= 0 is a
 * no-op).
 */
#ifndef VSLOP_UI_PAUSE_H
#define VSLOP_UI_PAUSE_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "dev/font_vga16.h"

/* the picture at 3/8 of its brightness */
static inline uint32_t ui_pause_dim(uint32_t p)
{
    return ((p >> 2) & 0x3F3F3F) + ((p >> 3) & 0x1F1F1F);
}

/* blend white over p with coverage a (0..256) */
static inline uint32_t ui_pause_mix(uint32_t p, uint32_t white, int a)
{
    if (a <= 0) return p;
    if (a >= 256) return white;
    uint32_t r = (((p >> 16) & 255) * (unsigned)(256 - a) + ((white >> 16) & 255) * (unsigned)a) >> 8;
    uint32_t g = (((p >> 8) & 255) * (unsigned)(256 - a) + ((white >> 8) & 255) * (unsigned)a) >> 8;
    uint32_t b = ((p & 255) * (unsigned)(256 - a) + (white & 255) * (unsigned)a) >> 8;
    return r << 16 | g << 8 | b;
}

/* a filled box, clipped */
static inline void ui_pause_box(uint32_t *pix, int w, int h, int x0, int y0, int x1, int y1, uint32_t c)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) pix[(size_t)y * (size_t)w + (size_t)x] = c;
}

/* one line of text, each font pixel k x k, centred on cx, top at y */
static inline void ui_pause_text(uint32_t *pix, int w, int h, int cx, int y, int k, const char *s, uint32_t c)
{
    int n = (int)strlen(s);
    int x = cx - n * 8 * k / 2;
    for (int i = 0; i < n; i++, x += 8 * k) {
        unsigned char ch = (unsigned char)s[i];
        if (ch < 32 || ch > 126) ch = '?';
        const unsigned char *g = font_vga16[ch];
        for (int gy = 0; gy < 16; gy++)
            for (int gx = 0; gx < 8; gx++)
                if (g[gy] & (0x80 >> gx))
                    ui_pause_box(pix, w, h, x + gx * k, y + gy * k, x + gx * k + k, y + gy * k + k, c);
    }
}

/* Shade the picture and draw the mark; line1 big ("Paused"), line2 and
 * line3 (may be NULL or "") the way out, below it. */
/* Where ui_pause_overlay() puts the mark, for a click on it (vslop.c: a
 * click on the pause mark resumes): 1 = (x, y) is on the ring (or within a
 * few pixels of it), for the same w, h and lines. */
static inline int ui_pause_hit(int w, int h, const char *line1, const char *line2, const char *line3,
                               int x, int y)
{
    if (w <= 0 || h <= 0) return 0;
    int k = h / 400 > 1 ? h / 400 : 1;
    int text_h = (line1 && *line1 ? 32 * k + 12 * k : 0) + (line2 && *line2 ? 20 * k : 0) +
                 (line3 && *line3 ? 20 * k : 0);
    int d = (w < h ? w : h) * 2 / 7;
    if (d > h - text_h - 24 * k) d = h - text_h - 24 * k;
    if (d < 24) return 0;
    int top = (h - d - 16 * k - text_h) / 2;
    if (top < 0) top = 0;
    int64_t r = d / 2 + 8, dx = x - w / 2, dy = y - (top + d / 2);
    return dx * dx + dy * dy <= r * r;
}
static inline void ui_pause_overlay(uint32_t *pix, int w, int h, const char *line1, const char *line2,
                                    const char *line3)
{
    if (!pix || w <= 0 || h <= 0) return;
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; i++) pix[i] = ui_pause_dim(pix[i]);
    int k = h / 400 > 1 ? h / 400 : 1;                  /* text scale */
    int text_h = (line1 && *line1 ? 32 * k + 12 * k : 0) + (line2 && *line2 ? 20 * k : 0) +
                 (line3 && *line3 ? 20 * k : 0);
    int d = (w < h ? w : h) * 2 / 7;                    /* the ring's diameter */
    if (d > h - text_h - 24 * k) d = h - text_h - 24 * k;
    const uint32_t white = 0xF2F2F2;
    int cx = w / 2;
    int top = (h - d - 16 * k - text_h) / 2;            /* mark + gap + text, centred together */
    if (top < 0) top = 0;
    if (d >= 24) {
        /* the ring: a soft disc, a 6% brighter ring edge, anti-aliased (coverage per pixel) */
        int r = d / 2, cy = top + r;
        int ring = d / 18 > 2 ? d / 18 : 2;
        for (int y = cy - r - 1; y <= cy + r + 1; y++) {
            if (y < 0 || y >= h) continue;
            for (int x = cx - r - 1; x <= cx + r + 1; x++) {
                if (x < 0 || x >= w) continue;
                int64_t dx = 2 * (x - cx) + 1, dy = 2 * (y - cy) + 1;   /* pixel centres, half units */
                int64_t q = dx * dx + dy * dy;
                /* distance from the centre in 1/16 pixel (integer sqrt) */
                int64_t lo = 0, hi = 4 * (int64_t)(r + 2) * 16;
                while (lo < hi) { int64_t m = (lo + hi + 1) / 2; if (m * m <= q * 64) lo = m; else hi = m - 1; }
                int dist16 = (int)lo;                       /* = sqrt(q)/2 * 16 */
                int outer = (r * 16 - dist16) * 16;         /* > 0 inside, 256 a pixel in */
                if (outer <= 0) continue;
                if (outer > 256) outer = 256;
                int inner = (dist16 - (r - ring) * 16) * 16;
                if (inner < 0) inner = 0;
                if (inner > 256) inner = 256;
                size_t o = (size_t)y * (size_t)w + (size_t)x;
                int a = 40 + (200 - 40) * inner / 256;       /* disc 16%, ring edge ~78% */
                pix[o] = ui_pause_mix(pix[o], white, a * outer / 256);
            }
        }
        /* the two bars */
        int bw = d * 3 / 20, bh = d * 9 / 20, gap = d / 8;
        int by = cy - bh / 2;
        ui_pause_box(pix, w, h, cx - gap / 2 - bw, by, cx - gap / 2, by + bh, white);
        ui_pause_box(pix, w, h, cx + gap / 2, by, cx + gap / 2 + bw, by + bh, white);
        top += d + 16 * k;
    }
    if (line1 && *line1) { ui_pause_text(pix, w, h, cx, top, 2 * k, line1, white); top += 32 * k + 12 * k; }
    if (line2 && *line2) { ui_pause_text(pix, w, h, cx, top, k, line2, 0xD8D8D8); top += 20 * k; }
    if (line3 && *line3) ui_pause_text(pix, w, h, cx, top, k, line3, 0xA8A8A8);
}

/* A snapshot being saved or loaded (0.5): the picture shaded as for a
 * pause, line ("Saving snapshot... 42%") in big letters, and under it a
 * bar across the middle filled to pct (0..100, clamped). */
static inline void ui_progress_overlay(uint32_t *pix, int w, int h, const char *line, int pct)
{
    if (!pix || w <= 0 || h <= 0) return;
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; i++) pix[i] = ui_pause_dim(pix[i]);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int k = h / 400 > 1 ? h / 400 : 1;
    int tk = line && (int)strlen(line) * 16 * k <= w * 9 / 10 ? 2 * k : k;   /* big unless it would not fit */
    int bw = w * 3 / 5, bh = 14 * k, edge = k > 1 ? k : 1;
    if (bh > h / 6) bh = h / 6 > 2 ? h / 6 : 2;
    int text_h = line && *line ? 16 * tk + 12 * k : 0;
    int top = (h - text_h - bh) / 2;
    if (top < 0) top = 0;
    const uint32_t white = 0xF2F2F2;
    if (line && *line) { ui_pause_text(pix, w, h, w / 2, top, tk, line, white); top += text_h; }
    int x0 = (w - bw) / 2, x1 = x0 + bw, y1 = top + bh;
    ui_pause_box(pix, w, h, x0, top, x1, y1, white);                                  /* the frame */
    ui_pause_box(pix, w, h, x0 + edge, top + edge, x1 - edge, y1 - edge, 0x303030);   /* the track */
    int fill = (int)((int64_t)(bw - 4 * edge) * pct / 100);
    ui_pause_box(pix, w, h, x0 + 2 * edge, top + 2 * edge, x0 + 2 * edge + fill, y1 - 2 * edge, white);
}

#endif
