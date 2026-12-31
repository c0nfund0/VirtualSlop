/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_monwin_win.c - the windows of monitors 2-4 (src/monwin_win.h) on
 * stand-in machine functions, under Wine (or on Windows):
 *  - a minimized monitor window stays minimized while the guest changes
 *    that monitor's mode and the window's timers and repaints run (the
 *    window is only shown when it is hidden, never restored);
 *  - its X disconnects the monitor (vgpu_monitor_set(k, 0)) and hides the
 *    window, which stays hidden through display updates; connecting it
 *    again (Devices > Monitors: mon_connect()) shows it;
 *  - the window follows the monitor's state when something else changes
 *    it (the control port, a snapshot load): hidden, shown again; hidden
 *    while the guest has fewer monitors (an older snapshot);
 *  - a drag crosses windows (mon_drag_move()): pressed in monitor 2's
 *    window, which then has the capture, moves over monitor 3's window
 *    and the main window go to those monitors, the button-up lands on
 *    monitor 3 and ends the capture; off every window the pressed one
 *    keeps it; a hidden window is not entered; from the main window too.
 *    display_drag_pick() is stood in (its own test: test_virtio_gpu.c
 *    test_drag()); this checks what the windows give it and do with it;
 *  - dragged by its title bar, a monitor window's move messages reach
 *    vmw_move_msg() (stood in; tested in test_vmwin_win.c).
 * Built with MinGW by tests/test_vmwin.sh.
 */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

/* ---- what monwin_win.h takes from vslop.c and the machine, stood in */
#define DISPLAY_HEADS 4
#define WIN_STYLE (WS_OVERLAPPEDWINDOW)
enum { VGPU_REQ_NONE, VGPU_REQ_SAME, VGPU_REQ_SENT, VGPU_REQ_KEPT };
static HWND g_hwnd;
static char win_name[200] = "test VM";
static int tab_btn;
static int g_vga_virtio = 1, g_monitors = 3;
static volatile LONG g_refresh_hz = 60;

static int st_nscan = 3, st_on[4] = { 1, 1, 1, 1 }, st_w[4] = { 1280, 1280, 1280, 1280 }, st_h[4] = { 800, 800, 800, 800 };
static int st_sets, st_last_on = -1, st_asks;
static unsigned st_frame[4];
static char st_note[300];
static int vgpu_monitor_on(int k) { return k >= 0 && k < st_nscan && k < 4 ? st_on[k] : -1; }
static int vgpu_monitor_set(int k, int on)
{
    st_sets++; st_last_on = on;
    if (k < 1 || k >= st_nscan) return VGPU_REQ_NONE;
    if (st_on[k] == !!on) return VGPU_REQ_SAME;
    st_on[k] = !!on;
    return VGPU_REQ_SENT;
}
static int vgpu_request_size_head(int k, int64_t w, int64_t h, uint32_t *ow, uint32_t *oh)
{
    (void)k; st_asks++;
    if (ow) *ow = (uint32_t)w;
    if (oh) *oh = (uint32_t)h;
    return VGPU_REQ_SENT;
}
static int st_hp_k = -1, st_hp_on = -1;
static void vgpu_host_pointer_head(int k, int on, int x, int y) { (void)x; (void)y; st_hp_k = k; st_hp_on = on; }
static int display_head_size(int k, int *w, int *h)
{
    if (vgpu_monitor_on(k) <= 0) return 0;
    *w = st_w[k]; *h = st_h[k];
    return 1;
}
static void display_head_render(int k, uint32_t *out, int w, int h, uint32_t ms)
{
    (void)ms;
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) out[i] = 0x203040u + (uint32_t)k;
}
static unsigned display_frame_head(int k) { return st_frame[k]; }
static int display_take_dirty_head(int k, int r[4]) { (void)k; r[0] = r[1] = r[2] = r[3] = 0; return 0; }
static void display_view(int cw, int ch, int w, int h, int r[4]) { (void)w; (void)h; r[0] = r[1] = 0; r[2] = cw; r[3] = ch; }
static int display_view_pixel(const int r[4], int w, int h, int x, int y, int *px, int *py)
{
    (void)r; (void)w; (void)h; *px = x; *py = y;
    return 1;
}
/* the tablet position says which monitor: 10000 * monitor + pixel */
static void display_head_tablet(int k, int px, int py, int w, int h, int *tx, int *ty) { (void)w; (void)h; *tx = 10000 * k + px; *ty = py; }
static int input_tablet_active(void) { return 1; }
static int st_tx = -1, st_ty = -1, st_tb = -1, st_tabs;
static void input_tablet_event(int x, int y, int b, int wheel) { (void)wheel; st_tx = x; st_ty = y; st_tb = b; st_tabs++; }
/* display_drag_pick() stood in: the same choice on the (identity) view;
 * what it was given is kept for the checks */
typedef struct DisplayWin { int head, x, y, cw, ch, w, h; } DisplayWin;
static DisplayWin st_win[DISPLAY_HEADS];
static int st_n = -1, st_cur = -1, st_hit = -1;
static int st_drag_in(const DisplayWin *d, int sx, int sy) { return sx >= d->x && sy >= d->y && sx < d->x + d->cw && sy < d->y + d->ch; }
static int display_drag_pick(const DisplayWin *win, int n, int cur, int hit, int sx, int sy, int *px, int *py, int *in)
{
    st_n = n; st_cur = cur; st_hit = hit;
    for (int k = 0; k < n && k < DISPLAY_HEADS; k++) st_win[k] = win[k];
    if (n < 1 || cur < 0 || cur >= n) return -1;
    int i = cur;
    if (hit >= 0 && hit < n && st_drag_in(&win[hit], sx, sy)) i = hit;
    else if (!st_drag_in(&win[cur], sx, sy))
        for (int k = 0; k < n; k++) if (st_drag_in(&win[k], sx, sy)) { i = k; break; }
    *in = st_drag_in(&win[i], sx, sy);
    *px = sx - win[i].x; *py = sy - win[i].y;
    if (*px < 0) *px = 0;
    if (*px > win[i].w - 1) *px = win[i].w - 1;
    if (*py < 0) *py = 0;
    if (*py > win[i].h - 1) *py = win[i].h - 1;
    return i;
}
static uint64_t host_ns(void) { return (uint64_t)GetTickCount() * 1000000ull; }
static void win_bars(HDC dc, const RECT *rc, const int v[4]) { (void)dc; (void)rc; (void)v; }
static void win_note(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(st_note, sizeof st_note, fmt, a);
    va_end(a);
}
static int st_let_go;
static void win_keys_let_go(void) { st_let_go++; }
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
/* vmwin_win.h's move handling stood in (its own test: test_vmwin_win.c
 * move_tests()): which window gave it which message */
static struct { volatile LONG active; } vmw_mv;
static HWND st_mv_h;
static UINT st_mv_last;
static int st_mv_moving;
static void vmw_move_msg(HWND h, UINT m, LPARAM l)
{
    (void)l;
    if (m != WM_ENTERSIZEMOVE && m != WM_EXITSIZEMOVE && m != WM_MOVING) return;
    st_mv_h = h; st_mv_last = m;
    if (m == WM_MOVING) st_mv_moving++;
    if (m == WM_ENTERSIZEMOVE) vmw_mv.active++;
    if (m == WM_EXITSIZEMOVE && vmw_mv.active > 0) vmw_mv.active--;
}

#include "monwin_win.h"

static void pump_wait(int ms)
{
    DWORD end = GetTickCount() + (DWORD)ms;
    MSG m;
    while ((LONG)(end - GetTickCount()) > 0) {
        while (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageA(&m); }
        mon_paint_step();   /* the timer thread's repaints */
        Sleep(10);
    }
}
/* the guest changes monitor k's mode: what a display update does to the window */
static void display_update(int k, int w, int h)
{
    st_w[k] = w; st_h[k] = h;
    st_frame[k]++;
    pump_wait(700);   /* MON_TIMER_FIT every 250 ms: mon_sync() and mon_fit() */
}

/* screen point p as an lParam of window h's client coordinates, as a captured move brings it */
static LPARAM client_l(HWND h, POINT p)
{
    ScreenToClient(h, &p);
    return MAKELPARAM((short)p.x, (short)p.y);
}
/* a screen point inside window h's client area, (dx, dy) from its corner */
static POINT in_client(HWND h, int dx, int dy)
{
    POINT p = { dx, dy };
    ClientToScreen(h, &p);
    return p;
}
/* the index display_drag_pick() was given monitor k's window at */
static int win_index(int k)
{
    for (int i = 0; i < st_n; i++) if (st_win[i].head == k) return i;
    return -1;
}
static void test_drag(void)
{
    HWND m1 = g_hwnd, m2 = mon_hwnd[1], m3 = mon_hwnd[2];
    st_w[0] = st_w[1] = st_w[2] = 300; st_h[0] = st_h[1] = st_h[2] = 200;   /* the picture as large as the client area: identity view */
    for (int k = 0; k < 3; k++) {
        HWND hw = k ? mon_hwnd[k] : g_hwnd;
        ShowWindow(hw, SW_RESTORE);
        RECT fr = { 0, 0, 300, 200 };
        AdjustWindowRect(&fr, WIN_STYLE, FALSE);
        mon_fitting++;
        SetWindowPos(hw, NULL, 10 + 360 * k, 10, fr.right - fr.left, fr.bottom - fr.top, SWP_NOZORDER | SWP_NOACTIVATE);
        mon_fitting--;
    }
    pump_wait(300);
    CHECK(IsWindowVisible(m2) && IsWindowVisible(m3) && !IsIconic(m2), "three windows side by side");
    /* pressed in monitor 2's window: it has the capture */
    POINT p = in_client(m2, 20, 30);
    SendMessageA(m2, WM_LBUTTONDOWN, MK_LBUTTON, client_l(m2, p));
    CHECK(GetCapture() == m2 && tab_btn == 1 && st_tx == 10000 + 20 && st_ty == 30 && st_tb == 1, "pressed in monitor 2's window (%d,%d)", st_tx, st_ty);
    /* over monitor 3's window: the move goes to monitor 3 */
    p = in_client(m3, 40, 50);
    SendMessageA(m2, WM_MOUSEMOVE, MK_LBUTTON, client_l(m2, p));
    CHECK(st_n == 3 && st_cur == win_index(1), "the windows given: all three, the pressed one is monitor 2's (%d, cur %d)", st_n, st_cur);
    CHECK(st_hit >= 0 && st_hit == win_index(2), "the window on top there: monitor 3's (hit %d)", st_hit);
    CHECK(st_tx == 20000 + 40 && st_ty == 50 && st_tb == 1, "the drag goes on in monitor 3 (%d,%d)", st_tx, st_ty);
    CHECK(st_hp_k == 2 && st_hp_on == 1, "the guest's cursor drawn in monitor 3's window (%d %d)", st_hp_k, st_hp_on);
    {
        int i3 = win_index(2);
        RECT rc;
        POINT o = { 0, 0 };
        GetClientRect(m3, &rc);
        ClientToScreen(m3, &o);
        CHECK(i3 >= 0 && st_win[i3].x == o.x && st_win[i3].y == o.y && st_win[i3].cw == rc.right && st_win[i3].ch == rc.bottom &&
              st_win[i3].w == 300 && st_win[i3].h == 200, "monitor 3's client area on the screen and its picture size");
    }
    /* the reverse, onto the main window (monitor 1) */
    p = in_client(m1, 5, 6);
    SendMessageA(m2, WM_MOUSEMOVE, MK_LBUTTON, client_l(m2, p));
    CHECK(st_tx == 5 && st_ty == 6 && st_hp_k == 0, "on over monitor 1's window (%d,%d)", st_tx, st_ty);
    /* off every window: the pressed one's edge, as before */
    p = in_client(m2, 150, 600);
    SendMessageA(m2, WM_MOUSEMOVE, MK_LBUTTON, client_l(m2, p));
    CHECK(st_tx == 10000 + 150 && st_ty == 199 && st_hp_k == 1 && st_hp_on == 0, "below every window: monitor 2's bottom edge (%d,%d)", st_tx, st_ty);
    /* the button-up over monitor 3's window: lands there, the capture ends */
    p = in_client(m3, 70, 80);
    SendMessageA(m2, WM_LBUTTONUP, 0, client_l(m2, p));
    CHECK(st_tx == 20000 + 70 && st_ty == 80 && st_tb == 0, "the button-up lands in monitor 3 (%d,%d, buttons %d)", st_tx, st_ty, st_tb);
    CHECK(GetCapture() != m2 && tab_btn == 0, "the capture ends with the last button");
    /* without a button held, a move is the window's own */
    int tabs = st_tabs;
    p = in_client(m3, 10, 10);
    SendMessageA(m2, WM_MOUSEMOVE, 0, client_l(m2, p));
    CHECK(st_tabs == tabs + 1 && st_tx / 10000 == 1, "no capture: monitor 2's window keeps its move (%d)", st_tx);
    /* from the main window (vslop.c's wndproc calls mon_drag_move() the same way) */
    SetCapture(m1);
    int go = st_let_go;
    SendMessageW(m2, WM_KILLFOCUS, 0, 0);
    CHECK(st_let_go == go + 1, "the focus left a monitor window: held keys let go");
    tab_btn = 1;
    p = in_client(m2, 33, 44);
    CHECK(mon_drag_move(m1, client_l(m1, p), 0) && st_tx == 10000 + 33 && st_ty == 44 && st_cur == win_index(0),
          "pressed in the main window, over monitor 2's (%d,%d)", st_tx, st_ty);
    tab_btn = 0;
    ReleaseCapture();
    CHECK(!mon_drag_move(m1, client_l(m1, p), 0), "no capture: not a drag");
    /* a disconnected (hidden) monitor's window is not entered */
    st_on[2] = 0;
    pump_wait(400);
    CHECK(!IsWindowVisible(m3), "monitor 3 disconnected: hidden");
    p = in_client(m2, 20, 30);
    SendMessageA(m2, WM_LBUTTONDOWN, MK_LBUTTON, client_l(m2, p));
    { RECT r3; GetWindowRect(m3, &r3); p.x = r3.left + 50; p.y = r3.top + 60; }   /* where monitor 3's window is, hidden */
    SendMessageA(m2, WM_MOUSEMOVE, MK_LBUTTON, client_l(m2, p));
    CHECK(st_n == 2 && st_tx / 10000 == 1, "only the shown windows: the drag stays on monitor 2 (%d windows, %d)", st_n, st_tx);
    SendMessageA(m2, WM_LBUTTONUP, 0, client_l(m2, p));
    CHECK(GetCapture() != m2, "released");
    st_on[2] = 1;
    pump_wait(400);
}

int main(void)
{
    HINSTANCE inst = GetModuleHandleA(NULL);
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = inst;
    wc.lpszClassName = "vslop-test-main";
    RegisterClassA(&wc);
    g_hwnd = CreateWindowA("vslop-test-main", "main", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 10, 10, 400, 300, NULL, NULL, inst, NULL);
    CHECK(g_hwnd != NULL, "main window");
    mon_create(inst, NULL);
    HWND h = mon_hwnd[1];
    CHECK(h && IsWindowVisible(h) && !IsIconic(h), "monitor 2's window made and shown");
    CHECK(mon_hwnd[2] && !mon_hwnd[3], "only monitors 2..-monitors get a window");
    pump_wait(300);

    /* minimized: stays so through display updates, timers and repaints */
    ShowWindow(h, SW_MINIMIZE);
    pump_wait(100);
    CHECK(IsIconic(h), "minimized");
    display_update(1, 1600, 900);
    display_update(1, 1024, 768);
    CHECK(IsIconic(h) && IsWindowVisible(h), "still minimized after two display updates");
    CHECK(st_sets == 0 && st_on[1] == 1, "minimizing does not disconnect the monitor");
    int asks = st_asks;
    ShowWindow(h, SW_RESTORE);
    pump_wait(500);
    CHECK(!IsIconic(h) && IsWindowVisible(h), "restored by the user");
    CHECK(st_asks == asks && !mon_user_sized[1], "a restore is no resize: the guest is not asked for a size (%d asks)", st_asks - asks);

    /* its X: the monitor disconnected, the window hidden, and it stays hidden */
    SendMessageA(h, WM_SYSCOMMAND, SC_CLOSE, 0);
    pump_wait(100);
    CHECK(st_sets == 1 && st_last_on == 0 && st_on[1] == 0, "the X disconnects monitor 2");
    CHECK(IsWindow(h) && !IsWindowVisible(h), "the window hidden, not destroyed");
    CHECK(strstr(st_note, "monitor 2 disconnected") != NULL, "the main window says so: %s", st_note);
    display_update(1, 1280, 800);
    CHECK(!IsWindowVisible(h), "still hidden after a display update");
    /* Devices > Monitors > Monitor 2 */
    mon_connect(1, 1);
    pump_wait(100);
    CHECK(st_on[1] == 1 && IsWindowVisible(h) && !IsIconic(h), "connected again: the window is back");
    pump_wait(400);
    CHECK(st_asks == asks && !mon_user_sized[1], "shown again: no size asked (%d asks)", st_asks - asks);
    /* a real resize by the user still asks */
    SetWindowPos(h, NULL, 0, 0, 500, 400, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    pump_wait(500);
    CHECK(st_asks == asks + 1 && mon_user_sized[1], "the user's resize asks the guest once (%d asks)", st_asks - asks);
    CHECK(strstr(st_note, "monitor 2 connected") != NULL, "the main window says so: %s", st_note);

    /* changed elsewhere (control port, snapshot load): the window follows */
    st_on[1] = 0;
    pump_wait(400);
    CHECK(!IsWindowVisible(h), "disconnected by the control port: hidden");
    st_on[1] = 1;
    pump_wait(400);
    CHECK(IsWindowVisible(h), "connected by the control port: shown");
    ShowWindow(h, SW_MINIMIZE);
    st_on[1] = 0;
    pump_wait(400);
    st_on[1] = 1;
    pump_wait(400);
    CHECK(IsWindowVisible(h), "minimized, disconnected and connected elsewhere: shown again");
    st_nscan = 1;
    pump_wait(400);
    CHECK(!IsWindowVisible(h), "an older snapshot with one monitor: hidden");
    mon_connect(1, 1);
    CHECK(!IsWindowVisible(h) && strstr(st_note, "fewer monitors"), "connecting a monitor the guest lacks: refused (%s)", st_note);
    st_nscan = 3;
    pump_wait(400);
    CHECK(IsWindowVisible(h), "the guest's monitors back: shown");

    test_drag();

    /* dragged by its title bar: the move messages reach vmw_move_msg(),
     * and go on to DefWindowProc (a SetWindowPos inside the loop lands) */
    SendMessageA(h, WM_ENTERSIZEMOVE, 0, 0);
    CHECK(st_mv_h == h && st_mv_last == WM_ENTERSIZEMOVE && vmw_mv.active == 1, "a monitor window's move loop is flagged");
    RECT mr0, mr, want;
    GetWindowRect(h, &mr0);
    want = mr0;
    OffsetRect(&want, 25, 15);
    SendMessageA(h, WM_MOVING, WMSZ_LEFT, (LPARAM)&want);
    CHECK(st_mv_moving == 1, "a monitor window's WM_MOVING goes to vmw_move_msg()");
    SetWindowPos(h, NULL, want.left, want.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    GetWindowRect(h, &mr);
    CHECK(mr.left == want.left && mr.top == want.top && mr.right - mr.left == mr0.right - mr0.left,
          "inside the loop a monitor window moves where asked (%ld,%ld)", (long)mr.left, (long)mr.top);
    SendMessageA(h, WM_EXITSIZEMOVE, 0, 0);
    CHECK(st_mv_last == WM_EXITSIZEMOVE && vmw_mv.active == 0, "... and the end of the loop");
    DestroyWindow(h);
    DestroyWindow(g_hwnd);
    printf("%s: monitor windows under Wine: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
