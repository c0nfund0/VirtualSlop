/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ui_seamless.h - seamless mode's decisions, without a window system
 * (docs/SEAMLESS_DESIGN.md): whether it may start, the guest's window
 * list made into the rectangles the window's region is built from, where
 * the picture lies on the host's screens, and the host key + drag that
 * moves it. The Windows window (src/seam_win.h) does the rest;
 * tests/test_agent.c tests these. Header-only, like ui_vmwin.h.
 *
 * The list comes from the guest (untrusted): agp_parse_winlist() has
 * already clipped every rectangle to the guest screen and capped their
 * number; here they are clipped again to the window's size, so nothing the
 * guest says reaches outside the window.
 */
#ifndef VSLOP_UI_SEAMLESS_H
#define VSLOP_UI_SEAMLESS_H
#include <stdint.h>
#include <string.h>
#include "ctl/agent_proto.h"

typedef struct { int x, y, w, h; } UiSeamRect;
typedef struct {
    int n;                           /* rectangles in r; -1: no list yet, the whole guest screen shows */
    UiSeamRect r[AGP_WIN_MAX];
    uint64_t hash;                   /* of n and r: an unchanged list is not applied again */
} UiSeam;

/* Why seamless mode cannot start, or NULL. agent: the guest agent's port
 * exists (-agent); up: an agent is connected; able: it names
 * AGP_CAP_WINDOWS; tablet: the guest reads an absolute pointer (USB or
 * virtio tablet); gw, gh: the guest's framebuffer (0: text mode). */
static inline const char *ui_seam_refuse(int agent, int up, int able, int tablet, int gw, int gh)
{
    if (!agent) return "it needs the guest agent (this VM runs with -agent off)";
    if (!up) return "the guest agent is not running in the guest";
    if (!able) return "this guest agent cannot report its windows (update the guest tools; a Wayland desktop cannot)";
    if (!tablet) return "it needs a USB or virtio tablet in the guest (the mouse must not be captured)";
    if (gw <= 0 || gh <= 0) return "the guest shows no graphical screen";
    return NULL;
}

/* l's rectangles (NULL: none) clipped to aw x ah (the window) into out. */
static inline void ui_seam_fit(const AgpWinList *l, int aw, int ah, UiSeam *out)
{
    uint64_t h = 1469598103934665603ull;
    out->n = 0;
    for (uint32_t i = 0; l && i < l->n && i < AGP_WIN_MAX; i++) {
        int64_t x0 = l->r[i].x, y0 = l->r[i].y, x1 = x0 + l->r[i].w, y1 = y0 + l->r[i].h;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > aw) x1 = aw;
        if (y1 > ah) y1 = ah;
        if (x1 <= x0 || y1 <= y0) continue;
        UiSeamRect *r = &out->r[out->n++];
        r->x = (int)x0; r->y = (int)y0; r->w = (int)(x1 - x0); r->h = (int)(y1 - y0);
        const int v[4] = { r->x, r->y, r->w, r->h };
        for (int k = 0; k < 4; k++) { h ^= (uint32_t)v[k]; h *= 1099511628211ull; }
    }
    h ^= (uint64_t)out->n; h *= 1099511628211ull;
    out->hash = h;
}

/* ---- where the picture lies: (x, y) is the screen position of the guest
 * screen's top left pixel */

/* One axis: a length g at p moved as little as needed to lie in m0..m1, or
 * when it is longer, to cover it */
static inline int ui_seam_axis(int p, int g, int m0, int m1)
{
    int lo = m0, hi = m1 - g;
    if (hi < lo) { lo = m1 - g; hi = m0; }
    return p < lo ? lo : p > hi ? hi : p;
}
/* A w x h picture (or window) at *x, *y, shifted as little as needed onto
 * the monitor: inside its work area (without the host's taskbar) where it
 * fits there, else inside the monitor, else covering the monitor. */
static inline void ui_seam_place(int *x, int *y, int w, int h, const UiSeamRect *mon, const UiSeamRect *work)
{
    const UiSeamRect *a = w <= work->w ? work : mon, *b = h <= work->h ? work : mon;
    *x = ui_seam_axis(*x, w, a->x, a->x + a->w);
    *y = ui_seam_axis(*y, h, b->y, b->y + b->h);
}

#define UI_SEAM_GRIP 48   /* this much of a guest window (each way; all of a smaller one) stays on a screen */
/* The nearest place to *x, *y where one of the guest's windows (s->n < 0:
 * the gw x gh screen) is still on one of the host's nscr screens, so that
 * the picture cannot be lost. 1: *x, *y changed. */
static inline int ui_seam_keep(const UiSeam *s, int gw, int gh, const UiSeamRect *scr, int nscr, int *x, int *y)
{
    const UiSeamRect all = { 0, 0, gw, gh };
    int n = s->n < 0 ? 1 : s->n, bx = *x, by = *y;
    int64_t best = -1;
    for (int i = 0; i < n; i++) {
        const UiSeamRect *r = s->n < 0 ? &all : &s->r[i];
        int gx = r->w < UI_SEAM_GRIP ? r->w : UI_SEAM_GRIP, gy = r->h < UI_SEAM_GRIP ? r->h : UI_SEAM_GRIP;
        for (int k = 0; k < nscr; k++) {
            /* the window's left edge may go from "its last gx on the screen" to "its first gx" */
            int l = scr[k].x + gx - r->w - r->x, t = scr[k].y + gy - r->h - r->y;
            int e = scr[k].x + scr[k].w - gx - r->x, b = scr[k].y + scr[k].h - gy - r->y;
            int nx = *x < l ? l : *x > e ? e : *x, ny = *y < t ? t : *y > b ? b : *y;
            int64_t dx = (int64_t)nx - *x, dy = (int64_t)ny - *y, d = dx * dx + dy * dy;
            if (best < 0 || d < best) { best = d; bx = nx; by = ny; }
        }
    }
    if (best <= 0) return 0;
    *x = bx; *y = by;
    return 1;
}

/* ---- the host key + left button drags the picture
 * Everything from the press to the button-up is the window's, never the
 * guest's. The drag goes on when the host key is let go first. Esc puts
 * the picture back; that, a lost capture or focus and the end of seamless
 * mode leave UI_SEAM_WAIT, which eats the button-up still to come (one
 * that went elsewhere shows as a move without the button, or a new press). */
enum { UI_SEAM_IDLE = 0, UI_SEAM_DRAG, UI_SEAM_WAIT };
typedef struct {
    int state;
    int px, py;                      /* the pointer at the press (screen) */
    int x0, y0;                      /* the picture then */
    int x, y;                        /* where it should be (UI_SD_TO) */
} UiSeamDrag;
/* The events: the left button, a move, another button or the wheel, Esc,
 * and the drag cut short (LOST). */
enum { UI_SD_DOWN, UI_SD_MOVE, UI_SD_UP, UI_SD_OTHER, UI_SD_ESC, UI_SD_LOST };
/* What to do: PASS (not the drag's: on to the guest), EAT, TO (eaten, and
 * the picture goes to d->x, d->y) */
enum { UI_SD_PASS = 0, UI_SD_EAT, UI_SD_TO };
/* host (DOWN): the host key is held in seamless mode; held (MOVE): the left
 * button still is; px, py: the pointer, wx, wy (DOWN): the picture, on the
 * screen. */
static inline int ui_seam_drag(UiSeamDrag *d, int ev, int host, int held, int px, int py, int wx, int wy)
{
    if (ev == UI_SD_DOWN) {
        d->state = host ? UI_SEAM_DRAG : UI_SEAM_IDLE;
        if (!host) return UI_SD_PASS;
        d->px = px; d->py = py;
        d->x = d->x0 = wx; d->y = d->y0 = wy;
        return UI_SD_EAT;
    }
    if (d->state == UI_SEAM_IDLE) return UI_SD_PASS;
    int drag = d->state == UI_SEAM_DRAG;
    switch (ev) {
    case UI_SD_MOVE:
        if (!held) { d->state = UI_SEAM_IDLE; return UI_SD_PASS; }
        break;
    case UI_SD_UP: d->state = UI_SEAM_IDLE; break;
    case UI_SD_ESC:
        if (!drag) return UI_SD_PASS;
        d->state = UI_SEAM_WAIT;
        d->x = d->x0; d->y = d->y0;
        return UI_SD_TO;
    case UI_SD_LOST: d->state = UI_SEAM_WAIT; return UI_SD_PASS;
    default: return UI_SD_EAT;
    }
    if (!drag) return UI_SD_EAT;
    d->x = d->x0 + (px - d->px); d->y = d->y0 + (py - d->py);
    return UI_SD_TO;
}

#endif /* VSLOP_UI_SEAMLESS_H */
