/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * winlist_x11.h - the Linux guest agent's window list for seamless mode
 * (docs/SEAMLESS_DESIGN.md), from the text of `wmctrl -lG`, `wmctrl -d`
 * and `xwininfo -root`. Pure parsing, no X calls: the agent is a static
 * binary without Xlib, so it runs those programs; tests/test_agent.c
 * feeds these functions hostile text. Header-only, included by
 * vslop-agent.c (Linux part) and the test.
 *
 * `wmctrl -lG` lines: "0x03a00003  0 0    24   1920 1056 host Title"
 * (window id, desktop - -1 for sticky windows such as panels - x, y,
 * width, height, then the client machine and the title, which are not
 * read). A window counts when it is on the current desktop or sticky,
 * and is not a sticky window covering the whole screen at 0,0 (the file
 * manager's desktop window). Lines that do not parse are skipped; at most
 * AGP_WIN_MAX windows are kept.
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

/* `wmctrl -lG`'s text into l (screen sw x sh, the current desktop cur).
 * Returns the number of windows. */
static uint32_t wl_parse_wmctrl(const char *t, long cur, int sw, int sh, AgpWinList *l)
{
    l->n = 0;
    l->sw = (uint16_t)sw; l->sh = (uint16_t)sh;
    while (t && *t && l->n < AGP_WIN_MAX) {
        const char *p = t, *nl = strchr(t, '\n');
        long desk, x, y, w, h;
        if (p[0] == '0' && p[1] == 'x') {
            const char *id = p += 2;
            while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) p++;
            if (p > id && (*p == ' ' || *p == '\t') && wl_num(&p, -1, 1000, &desk) && wl_num(&p, -100000, 100000, &x) && wl_num(&p, -100000, 100000, &y) &&
                wl_num(&p, 0, 100000, &w) && wl_num(&p, 0, 100000, &h) && w > 0 && h > 0 &&
                (desk == cur || desk == -1) && !(desk == -1 && x == 0 && y == 0 && w == sw && h == sh)) {
                AgpRect *r = &l->r[l->n++];
                r->x = (int32_t)x; r->y = (int32_t)y; r->w = (uint32_t)w; r->h = (uint32_t)h;
            }
        }
        t = nl ? nl + 1 : NULL;
    }
    return l->n;
}

#endif /* VSLOP_WINLIST_X11_H */
