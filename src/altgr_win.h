/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * altgr_win.h - AltGr's made-up left Ctrl kept from the guest, for a
 * Windows window (the VM window in vslop.c, the -attach viewer): the
 * window's key messages through ui_altgr.h, what is queued behind a left
 * Ctrl read with PeekMessage, the timer that sends a lone left Ctrl on.
 * Window thread only. Tested under Wine: tests/test_vmwin_win.c.
 *
 * Use: every WM_(SYS)KEYDOWN/UP goes to altgr_win_key(), which returns the
 * messages to handle now, in order (0, 1 or 2: the held-back left Ctrl
 * may come before the current one); the window's WM_TIMER with the id
 * given goes to altgr_win_timer(), a mouse button to altgr_win_flush(),
 * WM_KILLFOCUS to ui_altgr_unfocus().
 */
#ifndef VSLOP_ALTGR_WIN_H
#define VSLOP_ALTGR_WIN_H
#include <windows.h>
#include "ui_altgr.h"

static inline int altgr_win_is_key(UINT m)
{
    return m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_KEYUP || m == WM_SYSKEYUP;
}

/* What is queued behind the left Ctrl K: a right Alt going the same way
 * with its time, another key, or nothing */
static int altgr_win_queued(HWND h, const UiAltGrKey *k)
{
    MSG nx;
    if (!PeekMessageW(&nx, h, WM_KEYFIRST, WM_KEYLAST, PM_NOREMOVE)) return UI_AG_Q_NONE;
    if (!altgr_win_is_key(nx.message)) return UI_AG_Q_OTHER;   /* WM_CHAR and the like */
    int nx_down = nx.message == WM_KEYDOWN || nx.message == WM_SYSKEYDOWN;
    int kind = ui_altgr_kind((int)((nx.lParam >> 16) & 0xFF), (int)((nx.lParam >> 24) & 1));
    return kind == UI_AG_RALT && nx_down == k->down && nx.time == k->time ? UI_AG_Q_RALT : UI_AG_Q_OTHER;
}

static UiAltGrKey altgr_win_ev(UINT m, WPARAM w, LPARAM l, DWORD time)
{
    UiAltGrKey k;
    k.kind = ui_altgr_kind((int)((l >> 16) & 0xFF), (int)((l >> 24) & 1));
    k.down = m == WM_KEYDOWN || m == WM_SYSKEYDOWN;
    k.time = time;
    k.msg = m; k.wp = w; k.lp = l;
    return k;
}

/* One key message, TIME its message time (GetMessageTime()): the messages
 * to handle now into out[], their number returned. TIMER: the window's
 * timer id for a held-back left Ctrl. */
static int altgr_win_key(UiAltGr *g, HWND h, UINT m, WPARAM w, LPARAM l, DWORD time, UINT_PTR timer, UiAltGrKey out[2])
{
    UiAltGrKey k = altgr_win_ev(m, w, l, time);
    int had = g->pending;
    int q = k.kind == UI_AG_LCTRL && k.down ? altgr_win_queued(h, &k) : UI_AG_Q_OTHER;
    int n = ui_altgr_feed(g, &k, q, out);
    if (g->pending) SetTimer(h, timer, UI_ALTGR_WAIT_MS, NULL);   /* (a new one: from now) */
    else if (!g->pending && had) KillTimer(h, timer);
    return n;
}

/* A held-back left Ctrl to handle now (a mouse button, before the click
 * reaches the guest): 1 and *out, or 0 */
static int altgr_win_flush(UiAltGr *g, HWND h, UINT_PTR timer, UiAltGrKey *out)
{
    if (!g->pending) return 0;
    KillTimer(h, timer);
    return ui_altgr_flush(g, out);
}

/* The window's WM_TIMER: 1 = it was ours (the held-back left Ctrl, if
 * any, in *out and *n = 1) */
static int altgr_win_timer(UiAltGr *g, HWND h, WPARAM id, UINT_PTR timer, UiAltGrKey *out, int *n)
{
    if (id != timer) return 0;
    KillTimer(h, timer);
    *n = ui_altgr_flush(g, out);
    return 1;
}

#endif /* VSLOP_ALTGR_WIN_H */
