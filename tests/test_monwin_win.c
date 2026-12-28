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
 *    while the guest has fewer monitors (an older snapshot).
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
static int g_vga_virtio = 1, g_monitors = 2;
static volatile LONG g_refresh_hz = 60;

static int st_nscan = 2, st_on[4] = { 1, 1, 1, 1 }, st_w[4] = { 1280, 1280, 1280, 1280 }, st_h[4] = { 800, 800, 800, 800 };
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
static void vgpu_host_pointer_head(int k, int on, int x, int y) { (void)k; (void)on; (void)x; (void)y; }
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
static void display_head_tablet(int k, int px, int py, int w, int h, int *tx, int *ty) { (void)k; (void)w; (void)h; *tx = px; *ty = py; }
static int input_tablet_active(void) { return 1; }
static void input_tablet_event(int x, int y, int b, int wheel) { (void)x; (void)y; (void)b; (void)wheel; }
static uint64_t host_ns(void) { return (uint64_t)GetTickCount() * 1000000ull; }
static void win_bars(HDC dc, const RECT *rc, const int v[4]) { (void)dc; (void)rc; (void)v; }
static void win_note(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(st_note, sizeof st_note, fmt, a);
    va_end(a);
}
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }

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
    CHECK(!mon_hwnd[2], "only monitors 2..-monitors get a window");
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
    st_nscan = 2;
    pump_wait(400);
    CHECK(IsWindowVisible(h), "the guest's monitors back: shown");

    DestroyWindow(h);
    DestroyWindow(g_hwnd);
    printf("%s: monitor windows under Wine: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
