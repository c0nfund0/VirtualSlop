/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ui_seamless.h - seamless mode's decisions, without a window system
 * (docs/SEAMLESS_DESIGN.md): whether it may start, and the guest's window
 * list made into the rectangles the window's region is built from. The
 * Windows window (src/vslop.c) builds the region; tests/test_agent.c tests
 * these. Header-only, like ui_vmwin.h.
 *
 * The list comes from the guest (untrusted): agp_parse_winlist() has
 * already clipped every rectangle to the guest screen and capped their
 * number; here they are clipped again to the area the window can cover
 * (the monitor, when the guest screen is larger), so nothing the guest
 * says reaches outside the monitor the window is on.
 */
#ifndef VSLOP_UI_SEAMLESS_H
#define VSLOP_UI_SEAMLESS_H
#include <stdint.h>
#include <string.h>
#include "ctl/agent_proto.h"

typedef struct { int x, y, w, h; } UiSeamRect;
typedef struct {
    int n;                           /* rectangles in r */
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

/* l's rectangles (NULL: none) clipped to aw x ah (the area the window can
 * cover from the guest screen's corner) into out. */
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

#endif /* VSLOP_UI_SEAMLESS_H */
