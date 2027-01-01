/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * seam_win.h - seamless mode's window (docs/SEAMLESS_DESIGN.md): the VM
 * window without its frame, the guest's screen 1:1 (client = guest pixels,
 * so the tablet maps straight), shaped (SetWindowRgn) to the guest's
 * windows as its agent reports them. It starts where the guest's picture
 * was, and the host key + dragging moves it. The decisions are
 * ui_seamless.h's. Included once, by src/vslop.c, whose statics it uses
 * (vmw, win_note(), win_fitting, mouse_grab(), tab_btn, tablet_send()).
 *
 * Window thread only. Tested under Wine: tests/test_seam_win.c.
 */
#ifndef VSLOP_SEAM_WIN_H
#define VSLOP_SEAM_WIN_H
#include "ui_seamless.h"

#define SEAM_SCREENS 16

static struct {
    int on, gw, gh;                  /* the guest screen it started at: the window's size */
    LONG_PTR style;
    WINDOWPLACEMENT wp;              /* the normal window's */
    RECT mon;                        /* ... its monitor */
    int bx, by;                      /* ... where it had (or, scaled, would have had) the guest's first pixel */
    int x0, y0;                      /* where the seamless picture was put: elsewhere at the end = moved */
    int x, y;                        /* where it was last seen */
    int kept, kx, ky;                /* it was moved: its place at the end, used again while ... */
    RECT back;                       /* ... the normal window is still here */
    int check;                       /* the list or the screens changed: is a guest window still on a screen? */
    UiSeamDrag drag;
    uint32_t gen;                    /* agent_win_list()'s */
    UiSeam last;
} seam;

static UiSeamRect seam_rect(const RECT *r)
{
    UiSeamRect u = { r->left, r->top, r->right - r->left, r->bottom - r->top };
    return u;
}
/* W x H at *x, *y shifted onto monitor M (ui_seam_place()) */
static void seam_onto(HMONITOR m, int w, int h, int *x, int *y, int *top)
{
    MONITORINFO mi;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    if (!GetMonitorInfoW(m, &mi)) return;
    UiSeamRect mon = seam_rect(&mi.rcMonitor), work = seam_rect(&mi.rcWork);
    ui_seam_place(x, y, w, h, &mon, &work);
    if (top) *top = work.y;
}
typedef struct { UiSeamRect r[SEAM_SCREENS]; int n, work; } SeamScreens;
static BOOL CALLBACK seam_screen_cb(HMONITOR m, HDC dc, LPRECT r, LPARAM l)
{
    SeamScreens *s = (SeamScreens *)l;
    MONITORINFO mi;
    (void)dc; (void)r;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    if (s->n < SEAM_SCREENS && GetMonitorInfoW(m, &mi)) s->r[s->n++] = seam_rect(s->work ? &mi.rcWork : &mi.rcMonitor);
    return TRUE;
}
/* *x, *y moved so that a guest window stays on a screen (WORK: not under
 * the host's taskbar either); 1: changed */
static int seam_reach(int work, int *x, int *y)
{
    SeamScreens s;
    memset(&s, 0, sizeof s);
    s.work = work;
    EnumDisplayMonitors(NULL, NULL, seam_screen_cb, (LPARAM)&s);
    return ui_seam_keep(&seam.last, seam.gw, seam.gh, s.r, s.n, x, y);
}
/* Where the guest's first pixel is on the screen; for a scaled picture,
 * where it would be at 1:1 around the same centre */
static void seam_pic(HWND h, int gw, int gh, int *x, int *y)
{
    RECT rc;
    POINT o = { 0, 0 };
    int v[4];
    GetClientRect(h, &rc);
    ClientToScreen(h, &o);
    display_view(rc.right, rc.bottom, gw, gh, v);
    *x = o.x + v[0] + (v[2] - gw) / 2;
    *y = o.y + v[1] + (v[3] - gh) / 2;
}
/* The seamless picture's place now, whoever moved it (not while the window
 * is minimized or the menu bar shows: the last one) */
static void seam_where(HWND h)
{
    RECT r;
    if (IsIconic(h) || vmw.tapped || !GetWindowRect(h, &r)) return;
    seam.x = r.left; seam.y = r.top;
}
static void seam_move(HWND h, int x, int y)
{
    if (x == seam.x && y == seam.y) return;
    seam.x = x; seam.y = y;
    SetWindowPos(h, NULL, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

static const char *seam_refuse(int *gw, int *gh)
{
    *gw = *gh = 0;
    if (display_size(gw, gh) != DISPLAY_FB) *gw = *gh = 0;
    return ui_seam_refuse(g_vser, g_vser && agent_connected(), g_vser && agent_win_able(), input_tablet_active(), *gw, *gh);
}
static int seam_able(void)
{
    int gw, gh;
    return !seam_refuse(&gw, &gh);
}

static void seam_start(HWND h)
{
    int gw, gh, x, y, fs = vmw.fullscreen;
    const char *no = seam_refuse(&gw, &gh);
    if (no) { win_note("seamless mode: %s", no); return; }
    seam_pic(h, gw, gh, &x, &y);
    HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
    if (fs) vmwin_fullscreen(h, 0);
    MONITORINFO mi;
    RECT now;
    memset(&mi, 0, sizeof mi);
    mi.cbSize = sizeof mi;
    seam.wp.length = sizeof seam.wp;
    if (!GetWindowPlacement(h, &seam.wp) || !GetWindowRect(h, &now) ||
        !GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) return;
    int r = agent_win_watch(1);
    if (r != AGENT_R_OK) { win_note("seamless mode: %s", agent_result_text(r)); return; }
    mouse_grab(h, 0);
    vmwin_untap(h);
    seam.mon = mi.rcMonitor;
    seam_pic(h, gw, gh, &seam.bx, &seam.by);
    int again = !fs && seam.kept && gw == seam.gw && gh == seam.gh && EqualRect(&now, &seam.back);
    seam.gw = gw; seam.gh = gh;
    seam.last.n = -1;
    if (again) { x = seam.kx; y = seam.ky; seam_reach(1, &x, &y); }   /* where it was moved to last time */
    else { seam.kept = 0; seam_onto(mon, gw, gh, &x, &y, NULL); }
    seam.style = GetWindowLongPtrW(h, GWL_STYLE) & ~(LONG_PTR)WS_MAXIMIZE;   /* seam.wp maximizes it again */
    seam.on = 1; seam.check = 0;
    seam.x = seam.x0 = x; seam.y = seam.y0 = y;
    vmw.no_fullscreen = 1;
    SetMenu(h, NULL);
    win_fitting++;
    if (IsZoomed(h)) ShowWindow(h, SW_RESTORE);
    SetWindowLongPtrW(h, GWL_STYLE, (seam.style & ~(LONG_PTR)WS_OVERLAPPEDWINDOW) | WS_POPUP);
    SetWindowPos(h, HWND_TOP, x, y, gw, gh, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
    win_fitting--;
    win_note("seamless mode: %s+S leaves, %s+drag moves the picture", UI_HOSTKEY_NAME, UI_HOSTKEY_NAME);
}

/* The normal window back at its size: where it was, or when the seamless
 * picture was moved, moved with it (all of it on the monitor, its title
 * bar in reach); a maximized one maximized on the picture's monitor. */
static void seam_end(HWND h, const char *why)
{
    seam_where(h);
    int moved = seam.x != seam.x0 || seam.y != seam.y0, max = seam.wp.showCmd == SW_SHOWMAXIMIZED;
    HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
    WINDOWPLACEMENT wp = seam.wp;
    if (moved && !max) OffsetRect(&wp.rcNormalPosition, seam.x - seam.bx, seam.y - seam.by);
    if (moved && max) {
        MONITORINFO mi;
        memset(&mi, 0, sizeof mi);
        mi.cbSize = sizeof mi;
        if (GetMonitorInfoW(mon, &mi))
            OffsetRect(&wp.rcNormalPosition, mi.rcMonitor.left - seam.mon.left, mi.rcMonitor.top - seam.mon.top);
    }
    seam.on = 0;
    ui_seam_drag(&seam.drag, UI_SD_LOST, 0, 0, 0, 0, 0, 0);
    if (seam.drag.state && GetCapture() == h) ReleaseCapture();
    vmw.no_fullscreen = 0;
    agent_win_watch(0);
    SetWindowRgn(h, NULL, TRUE);
    win_fitting++;
    SetWindowLongPtrW(h, GWL_STYLE, seam.style);
    SetMenu(h, vmw.always ? vmw.bar : NULL);
    SetWindowPlacement(h, &wp);
    RECT r;
    int x = 0, y = 0, top = 0, put = moved && !max && GetWindowRect(h, &r);
    if (put) {
        x = r.left; y = r.top; top = r.top;
        seam_onto(mon, r.right - r.left, r.bottom - r.top, &x, &y, &top);
        if (y < top) y = top;
    }
    SetWindowPos(h, NULL, x, y, 0, 0, (put ? 0 : SWP_NOMOVE) | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    win_fitting--;
    if (moved) { seam.kept = GetWindowRect(h, &seam.back) != 0; seam.kx = seam.x; seam.ky = seam.y; }
    if (why) win_note("seamless mode off: %s", why);
}
static void seam_set(HWND h, int on, const char *why)
{
    if (!on == !seam.on) return;
    if (on) seam_start(h);
    else seam_end(h, why);
    InvalidateRect(h, NULL, FALSE);
}

/* A new window list becomes the window's region */
static void seam_shape(HWND h)
{
    AgpWinList l;
    int r = agent_win_list(&l, &seam.gen);
    if (!r) return;
    if (r < 0) {   /* no list (yet): the whole screen */
        if (seam.last.n >= 0) SetWindowRgn(h, NULL, TRUE);
        seam.last.n = -1;
        return;
    }
    UiSeam s;
    ui_seam_fit(&l, seam.gw, seam.gh, &s);
    if (!s.n) {   /* no window open: the guest's whole screen, or nothing would be left to see or click */
        const UiSeamRect all = { 0, 0, seam.gw, seam.gh };
        s.r[s.n++] = all;
    }
    if (s.n == seam.last.n && s.hash == seam.last.hash) return;
    seam.last = s;
    seam.check = 1;
    HRGN rg = CreateRectRgn(0, 0, 0, 0);
    for (int i = 0; rg && i < s.n; i++) {
        HRGN one = CreateRectRgn(s.r[i].x, s.r[i].y, s.r[i].x + s.r[i].w, s.r[i].y + s.r[i].h);
        if (one) { CombineRgn(rg, rg, one, RGN_OR); DeleteObject(one); }
    }
    if (rg && !SetWindowRgn(h, rg, TRUE)) DeleteObject(rg);   /* on success Windows owns it */
}
/* From WM_TIMER: the guest's windows followed; seamless mode ends by
 * itself when it cannot go on. */
static void seam_tick(HWND h)
{
    if (!seam.on) return;
    int gw = 0, gh = 0;
    if (!agent_connected() || !agent_win_able()) { seam_set(h, 0, "the guest agent went away"); return; }
    if (display_size(&gw, &gh) != DISPLAY_FB || gw != seam.gw || gh != seam.gh) { seam_set(h, 0, "the guest screen changed size"); return; }
    if (!input_tablet_active()) { seam_set(h, 0, "the guest stopped reading its tablet"); return; }
    seam_shape(h);
    /* the last guest window on a screen was closed, or its monitor is gone */
    if (!seam.check || seam.drag.state || vmw.tapped || IsIconic(h)) return;
    seam.check = 0;
    seam_where(h);
    int x = seam.x, y = seam.y;
    if (seam_reach(0, &x, &y)) seam_move(h, x, y);
}

/* From the window procedure, before the host key's keys (vmwin_msg()) and
 * the guest's mouse: the host key + dragging with the left button moves the
 * picture. 1: the message was the drag's. */
static int seam_msg(HWND h, UINT m, WPARAM w, LPARAM l)
{
    int ev, was = seam.drag.state;
    switch (m) {
    case WM_LBUTTONDOWN: ev = UI_SD_DOWN; break;
    case WM_MOUSEMOVE: ev = UI_SD_MOVE; break;
    case WM_LBUTTONUP: ev = UI_SD_UP; break;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MOUSEWHEEL: ev = UI_SD_OTHER; break;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: if (w != VK_ESCAPE) return 0; ev = UI_SD_ESC; break;
    case WM_CAPTURECHANGED: if ((HWND)l == h) return 0; ev = UI_SD_LOST; break;
    case WM_KILLFOCUS: ev = UI_SD_LOST; break;
    default: return 0;
    }
    if (!was && ev != UI_SD_DOWN) return 0;
    int host = ev == UI_SD_DOWN && seam.on && !vmw.tapped && !vmw.in_loop && vmw_host_click();
    POINT p = { (short)LOWORD(l), (short)HIWORD(l) };
    ClientToScreen(h, &p);
    if (host) {
        seam_where(h);
        if (tab_btn) { tab_btn = 0; tablet_send(h, l, 0); }   /* the guest must not keep another button down */
    }
    int r = ui_seam_drag(&seam.drag, ev, host, (w & MK_LBUTTON) != 0, p.x, p.y, seam.x, seam.y);
    if (r == UI_SD_TO) {
        int x = seam.drag.x, y = seam.drag.y;
        seam_reach(1, &x, &y);
        seam_move(h, x, y);
    }
    if (host) { SetCapture(h); SetCursor(LoadCursor(NULL, IDC_SIZEALL)); }
    else if (was && (ev == UI_SD_LOST || !seam.drag.state) && GetCapture() == h) ReleaseCapture();
    if (ev == UI_SD_ESC && r == UI_SD_TO) {   /* vmwin_msg() eats this Esc, its repeats and its key-up */
        ui_hostkey_eat(&vmw.hk, (int)((l >> 16) & 0x1FF));
        return 0;
    }
    return r != UI_SD_PASS;
}

#endif /* VSLOP_SEAM_WIN_H */
