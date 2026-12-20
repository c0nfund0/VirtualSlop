/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * ui_close.h - what the window's close button (X) does: -close
 * ask|background|shutdown|poweroff. Platform-free; the dialog and the
 * notification-area icon are src/close_win.h (Windows), the two-step close
 * is in src/ui_sdl.h (Linux, -display sdl).
 *
 *   ask         (default) Windows: a dialog - keep running in the
 *               background, shut down the guest, turn off now, cancel.
 *               Linux/SDL (no dialog: SDL's message box would block the
 *               vCPU thread that runs the window): the first X presses the
 *               guest's power button, a second X turns the VM off.
 *   background  the window closes, the VM keeps running (Windows only:
 *               its notification-area icon shows the window again)
 *   shutdown    the guest's ACPI power button; vslop exits when the guest
 *               switches itself off. The window stays meanwhile.
 *   poweroff    turn off at once, as before this option existed
 *
 * Only the user's X (Windows: WM_SYSCOMMAND SC_CLOSE; SDL: SDL_QUIT) goes
 * through this. A plain WM_CLOSE from another program (vslop-manager's
 * Stop, taskkill without /f) still turns the VM off without asking.
 * Unit test: tests/test_close.c.
 */
#ifndef VSLOP_UI_CLOSE_H
#define VSLOP_UI_CLOSE_H
#include <string.h>

enum { CLOSE_ASK, CLOSE_BACKGROUND, CLOSE_SHUTDOWN, CLOSE_POWEROFF, CLOSE_CANCEL,
       CLOSE_SAVESTATE };   /* the close dialog's Save state (not a -close policy) */

/* -close VALUE: the policy, or -1 */
static inline int close_parse(const char *s)
{
    if (!s) return -1;
    if (!strcmp(s, "ask")) return CLOSE_ASK;
    if (!strcmp(s, "background")) return CLOSE_BACKGROUND;
    if (!strcmp(s, "shutdown")) return CLOSE_SHUTDOWN;
    if (!strcmp(s, "poweroff")) return CLOSE_POWEROFF;
    return -1;
}

/* A window with no dialog (SDL): what this press of the X does, given the
 * policy and how many presses came before it. Never CLOSE_ASK. */
static inline int close_press_nodialog(int policy, int presses_before)
{
    switch (policy) {
    case CLOSE_POWEROFF: return CLOSE_POWEROFF;
    case CLOSE_SHUTDOWN: return CLOSE_SHUTDOWN;   /* every press: the button again (a guest may have missed one) */
    default: return presses_before ? CLOSE_POWEROFF : CLOSE_SHUTDOWN;   /* ask: power button, then off */
    }
}

#endif /* VSLOP_UI_CLOSE_H */
