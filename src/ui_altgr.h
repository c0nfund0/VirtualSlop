/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ui_altgr.h - the left Ctrl a Windows host makes up for AltGr, kept from
 * the guest. Platform-free (tests/test_vmwin.c); the Windows windows feed
 * it (altgr_win.h).
 *
 * On a layout with AltGr (Finnish, German, ...) Windows reports AltGr as
 * two keys with the same message time: a left Ctrl (scan code 1D, no E0)
 * it makes up, then right Alt (E0 38). The guest must see only right Alt:
 * its own layout makes AltGr of it. With the made-up Ctrl too it sees
 * Ctrl+AltGr, and AltGr+7 ({), AltGr+2 (@), AltGr+< (|) type nothing.
 *
 * The right Alt is not always in the window's queue yet when the left
 * Ctrl is read: a low-level keyboard hook anywhere on the host (vslop's
 * own with -host-key win, or another program's) is called for each of
 * the two in turn before it is queued, and the window reads the Ctrl in
 * between. So a left Ctrl going down with nothing queued behind it is
 * held back (pending) until the next key, a mouse button or a short
 * timer: a right Alt going down with its time drops it, anything else
 * sends it first, in order.
 *
 * A left Ctrl going up reaches the guest only when the guest saw it go
 * down: a made-up Ctrl's key-up is dropped whichever way it arrives, and
 * a real one's is never lost, so the guest is never left holding Ctrl.
 */
#ifndef VSLOP_UI_ALTGR_H
#define VSLOP_UI_ALTGR_H
#include <stdint.h>

#define UI_ALTGR_WAIT_MS 40   /* how long a lone left Ctrl waits for its right Alt */

enum { UI_AG_OTHER = 0, UI_AG_LCTRL, UI_AG_RALT };
/* One key event: what it is, and the window message to pass on as it came */
typedef struct {
    int kind;                /* UI_AG_*: by scan code and E0 (ui_altgr_kind()) */
    int down;
    uint32_t time;           /* the message time (ms) */
    unsigned msg;            /* the platform's message, carried for replay */
    uintptr_t wp;
    intptr_t lp;
} UiAltGrKey;

typedef struct {
    int pending;             /* a left Ctrl key-down held back: pend */
    UiAltGrKey pend;
    int guest_ctrl;          /* the guest was sent a left Ctrl key-down (and no key-up since) */
    unsigned dropped;        /* made-up left Ctrls dropped (key-downs and key-ups), for -debug keys */
} UiAltGr;

/* left Ctrl is 1D without E0 (right Ctrl has E0); right Alt is E0 38 */
static inline int ui_altgr_kind(int sc, int ext)
{
    if (sc == 0x1D && !ext) return UI_AG_LCTRL;
    if (sc == 0x38 && ext) return UI_AG_RALT;
    return UI_AG_OTHER;
}

/* What is queued behind a key: */
enum { UI_AG_Q_NONE = -1,    /* nothing (yet) */
       UI_AG_Q_OTHER = 0,    /* another message */
       UI_AG_Q_RALT = 1 };   /* a right Alt going the same way, with the same time */

/* A held-back left Ctrl to send now (a timer ran out, a mouse button, the
 * next key): into *out, 1; nothing pending: 0 */
static inline int ui_altgr_flush(UiAltGr *g, UiAltGrKey *out)
{
    if (!g->pending) return 0;
    g->pending = 0;
    g->guest_ctrl = 1;
    *out = g->pend;
    return 1;
}

/* The window lost the focus: a held-back left Ctrl is forgotten (its
 * key-up goes elsewhere) */
static inline void ui_altgr_unfocus(UiAltGr *g) { g->pending = 0; }

/* Feed one key event, QUEUED what is behind it (UI_AG_Q_*). The events to
 * pass on, in order, go into out[] (at most 2); returns their number.
 * Afterwards g->pending says whether to arm the timer. */
static inline int ui_altgr_feed(UiAltGr *g, const UiAltGrKey *k, int queued, UiAltGrKey out[2])
{
    int n = 0;
    if (g->pending) {
        if (k->kind == UI_AG_RALT && k->down && k->time == g->pend.time) {
            g->pending = 0;          /* the made-up Ctrl: dropped */
            g->dropped++;
            out[n++] = *k;
            return n;
        }
        n += ui_altgr_flush(g, &out[n]);   /* a real left Ctrl: it goes first */
    }
    if (k->kind == UI_AG_LCTRL) {
        if (!k->down) {
            if (!g->guest_ctrl) { g->dropped++; return n; }   /* its key-down never went: a made-up one */
            g->guest_ctrl = 0;
            out[n++] = *k;
            return n;
        }
        if (queued == UI_AG_Q_RALT) { g->dropped++; return n; }   /* AltGr's: right Alt is behind it */
        if (!g->guest_ctrl && queued == UI_AG_Q_NONE) {           /* right Alt may still be coming */
            g->pending = 1;
            g->pend = *k;
            return n;
        }
        g->guest_ctrl = 1;           /* held already (a repeat), or something else is behind it: real */
        out[n++] = *k;
        return n;
    }
    out[n++] = *k;
    return n;
}

#endif /* VSLOP_UI_ALTGR_H */
