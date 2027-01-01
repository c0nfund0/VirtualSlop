/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * winlist_x11.h - the Linux guest agent's window list for seamless mode
 * (docs/SEAMLESS_DESIGN.md), from the text of `wmctrl -lG`, `wmctrl -d`,
 * `xwininfo -root`, `xwininfo -root -tree` and `xprop -id`. Pure parsing,
 * no X calls: the agent is a static binary without Xlib, so it runs those
 * programs; tests/test_agent.c feeds these functions hostile text.
 * Header-only, included by vslop-agent.c (Linux part) and the test.
 *
 * `wmctrl -lG` lines: "0x03a00003  0 0    24   1920 1056 host Title"
 * (window id, desktop - -1 for sticky windows such as panels - x, y,
 * width, height, then the client machine and the title, which are not
 * read). A window counts when it is on the current desktop or sticky. Its
 * x and y are NOT used: wmctrl adds the window's offset in its parent once
 * more, so a window without a frame of its own (GNOME's) at 70,27 is said
 * to be at 140,54 (owner, 2027-01-01). The place is `xwininfo -root -tree`'s.
 * Lines that do not parse are skipped; at most AGP_WIN_MAX windows are kept.
 */
#ifndef VSLOP_WINLIST_X11_H
#define VSLOP_WINLIST_X11_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "ctl/agent_proto.h"

/* A decimal number from *p (leading blanks, an optional '-'), within
 * lo..hi: 1 = taken (*p past it). */
static int wl_num(const char **p, long lo, long hi, long *out)
{
    const char *s = *p;
    while (*s == ' ' || *s == '\t') s++;
    int neg = *s == '-';
    if (neg) s++;
    if (*s < '0' || *s > '9') return 0;
    long v = 0;
    while (*s >= '0' && *s <= '9') {
        if (v > 100000000L) return 0;                 /* far past any screen: refused before it can overflow */
        v = v * 10 + (*s++ - '0');
    }
    if (neg) v = -v;
    if (v < lo || v > hi || (*s && *s != ' ' && *s != '\t' && *s != '\n' && *s != '\r')) return 0;
    *out = v;
    *p = s;
    return 1;
}

/* The current desktop from `wmctrl -d` (the line with '*' after the
 * number), or -2 when none is marked. */
static long wl_cur_desktop(const char *t)
{
    while (t && *t) {
        const char *p = t;
        long d;
        if (wl_num(&p, 0, 1000, &d)) {
            while (*p == ' ') p++;
            if (*p == '*') return d;
        }
        t = strchr(t, '\n');
        if (t) t++;
    }
    return -2;
}

/* The root window's size from `xwininfo -root` ("  Width: 1920"). 1 = both. */
static int wl_root_size(const char *t, int *w, int *h)
{
    long a = -1, b = -1;
    const char *p;
    if ((p = strstr(t, "Width:"))) { p += 6; if (!wl_num(&p, 1, AGP_WIN_SCREEN_MAX, &a)) a = -1; }
    if ((p = strstr(t, "Height:"))) { p += 7; if (!wl_num(&p, 1, AGP_WIN_SCREEN_MAX, &b)) b = -1; }
    if (a < 1 || b < 1) return 0;
    *w = (int)a; *h = (int)b;
    return 1;
}

typedef struct {
    uint32_t id;
    int sticky, placed;              /* placed: the tree has it */
    long x, y, w, h;                 /* on the screen, without the window manager's frame */
} WlWin;
/* What `xprop` says of a window. ext: the visible frame around it, shadow:
 * the invisible edge inside it (left, right, top, bottom). */
typedef struct {
    uint32_t id;
    long w, h;                       /* the window's size when it was asked */
    int desktop, hidden;             /* the desktop's own window; minimized */
    long ext[4], shadow[4];
} WlProp;

/* "0x3a00003" at *p: 1 = taken */
static int wl_id(const char **p, uint32_t *id)
{
    const char *s = *p;
    uint32_t v = 0;
    int n = 0;
    if (s[0] != '0' || s[1] != 'x') return 0;
    for (s += 2; n <= 8; s++, n++) {
        int d = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10 : *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : -1;
        if (d < 0) break;
        v = v << 4 | (uint32_t)d;
    }
    if (!n || n > 8 || (*s != ' ' && *s != '\t')) return 0;
    *p = s; *id = v;
    return 1;
}

/* `wmctrl -lG`'s text: the windows on desktop cur, and the sticky ones */
static uint32_t wl_parse_wmctrl(const char *t, long cur, WlWin *v)
{
    uint32_t n = 0;
    while (t && *t && n < AGP_WIN_MAX) {
        const char *p = t, *nl = strchr(t, '\n');
        long desk, x, y, w, h;
        uint32_t id;
        if (wl_id(&p, &id) && wl_num(&p, -1, 1000, &desk) && wl_num(&p, -100000, 100000, &x) && wl_num(&p, -100000, 100000, &y) &&
            wl_num(&p, 0, 100000, &w) && wl_num(&p, 0, 100000, &h) && w > 0 && h > 0 && (desk == cur || desk == -1)) {
            memset(&v[n], 0, sizeof v[n]);
            v[n].id = id; v[n].sticky = desk == -1;
            v[n].w = w; v[n].h = h;
            n++;
        }
        t = nl ? nl + 1 : NULL;
    }
    return n;
}

/* "70", "-201" at *p up to the character end: 1 = taken, *p past it */
static int wl_part(const char **p, const char *stop, char end, long *out)
{
    const char *s = *p;
    int neg = s < stop && *s == '-';
    long v = 0;
    if (neg) s++;
    if (s >= stop || *s < '0' || *s > '9') return 0;
    while (s < stop && *s >= '0' && *s <= '9') if ((v = v * 10 + (*s++ - '0')) > 100000) return 0;
    if (s < stop ? *s != end : end != 0) return 0;
    *p = s < stop ? s + 1 : s;
    *out = neg ? -v : v;
    return 1;
}
/* `xwininfo -root -tree`'s text: where v's windows are. A line is
 *   0x260000a "Title": ("name" "Class")  1210x773+70+27  +70+27
 * size and place in the parent, then the place on the screen. Read from
 * the line's end: the title may hold anything. */
static void wl_parse_tree(const char *t, WlWin *v, uint32_t n)
{
    while (t && *t) {
        const char *p = t, *nl = strchr(t, '\n'), *e = nl ? nl : t + strlen(t);
        uint32_t id, i;
        while (*p == ' ') p++;
        if (wl_id(&p, &id)) {
            for (i = 0; i < n && (v[i].id != id || v[i].placed); i++) {}
            const char *a = e, *g;
            while (a > p && a[-1] != ' ') a--;            /* "+70+27" */
            for (g = a; g > p && g[-1] == ' '; g--) {}
            const char *ge = g;
            while (g > p && g[-1] != ' ') g--;            /* "1210x773+70+27" */
            long x, y, w, h;
            if (i < n && a < e && *a++ == '+' && wl_part(&a, e, '+', &x) && wl_part(&a, e, 0, &y) &&
                wl_part(&g, ge, 'x', &w) && wl_part(&g, ge, '+', &h) && w > 0 && h > 0) {
                v[i].x = x; v[i].y = y; v[i].w = w; v[i].h = h;
                v[i].placed = 1;
            }
        }
        t = nl ? nl + 1 : NULL;
    }
}

/* "... = 0, 0, 37, 0" into v; anything else: zeros */
static void wl_four(const char *p, const char *e, long *v)
{
    long k[4];
    for (int i = 0; i < 4; i++) {
        while (p < e && *p == ' ') p++;
        if (!wl_part(&p, e, i < 3 ? ',' : 0, &k[i]) || k[i] < 0 || k[i] > 500) return;
    }
    memcpy(v, k, sizeof k);
}
/* `xprop -id ID _NET_WM_WINDOW_TYPE _NET_WM_STATE _NET_FRAME_EXTENTS
 * _GTK_FRAME_EXTENTS`'s text into p (all but id, w and h) */
static void wl_parse_xprop(const char *t, WlProp *p)
{
    p->desktop = p->hidden = 0;
    memset(p->ext, 0, sizeof p->ext);
    memset(p->shadow, 0, sizeof p->shadow);
    while (t && *t) {
        const char *nl = strchr(t, '\n'), *e = nl ? nl : t + strlen(t), *q = strstr(t, " = ");
        if (q && q < e) {
            const char *d;
            if (!strncmp(t, "_NET_WM_WINDOW_TYPE(ATOM)", 25)) p->desktop = (d = strstr(q, "_NET_WM_WINDOW_TYPE_DESKTOP")) && d < e;
            else if (!strncmp(t, "_NET_WM_STATE(ATOM)", 19)) p->hidden = (d = strstr(q, "_NET_WM_STATE_HIDDEN")) && d < e;
            else if (!strncmp(t, "_NET_FRAME_EXTENTS(CARDINAL)", 28)) wl_four(q + 3, e, p->ext);
            else if (!strncmp(t, "_GTK_FRAME_EXTENTS(CARDINAL)", 28)) wl_four(q + 3, e, p->shadow);
        }
        t = nl ? nl + 1 : NULL;
    }
}

/* The windows as the host gets them: v[i] with its frame and without its
 * shadow (p[i], the same order), on a screen of sw x sh. Left out: one the
 * tree does not have (just closed), a minimized one, and the desktop's own
 * (the file manager's, one per monitor; without xprop: a sticky one that
 * covers the whole screen). None left: the whole screen, for an empty list
 * would make the host's window invisible. Returns the number. */
static uint32_t wl_list(const WlWin *v, const WlProp *p, uint32_t n, int sw, int sh, AgpWinList *l)
{
    l->n = 0;
    l->sw = (uint16_t)sw; l->sh = (uint16_t)sh;
    for (uint32_t i = 0; i < n && l->n < AGP_WIN_MAX; i++) {
        if (!v[i].placed || p[i].desktop || p[i].hidden) continue;
        if (v[i].sticky && !v[i].x && !v[i].y && v[i].w == sw && v[i].h == sh) continue;
        long k[4];
        for (int j = 0; j < 4; j++) k[j] = p[i].ext[j] - p[i].shadow[j];
        long w = v[i].w + k[0] + k[1], h = v[i].h + k[2] + k[3];
        if (w <= 0 || h <= 0) continue;
        AgpRect *r = &l->r[l->n++];
        r->x = (int32_t)(v[i].x - k[0]); r->y = (int32_t)(v[i].y - k[2]);
        r->w = (uint32_t)w; r->h = (uint32_t)h;
    }
    if (!l->n) {
        l->r[0].x = l->r[0].y = 0;
        l->r[0].w = (uint32_t)sw; l->r[0].h = (uint32_t)sh;
        l->n = 1;
    }
    return l->n;
}

#endif /* VSLOP_WINLIST_X11_H */
