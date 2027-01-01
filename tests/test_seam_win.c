/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_seam_win.c - seamless mode's window (src/seam_win.h) with the real
 * host key code (src/vmwin_win.h) on stand-in machine functions, under
 * Wine (or on Windows):
 *  - switched on, the guest's first pixel stays where it was (1:1), a
 *    scaled or maximized window keeps its centre, a window partly off the
 *    screen is shifted on; a guest larger than the monitor is not scaled;
 *  - the host key + dragging moves it, the guest sees none of it, letting
 *    the key go is no tap; Esc, a lost capture and the end of seamless
 *    mode meanwhile; it cannot be dragged off every screen;
 *  - switched off: the normal window where it was, or moved along with the
 *    picture, at its size; on again: the picture's place kept;
 *  - a new window list during the drag; the last window in reach closed.
 * Messages are sent, not typed: the real mouse, keyboard, focus and
 * Windows' Start menu are not covered. Built by tests/test_vmwin.sh.
 */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include "vmwin_win.h"
#include "ctl/agent_proto.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

/* ---- what seam_win.h takes from vslop.c and the machine, stood in */
enum { DISPLAY_TEXT, DISPLAY_FB };
enum { AGENT_R_OK };
static int g_vser = 1, win_fitting, tab_btn, st_up = 1, st_watch, st_gw = 640, st_gh = 400;
static int st_tabs, st_btn;          /* tablet events the guest got, the buttons of the last */
static int st_list = -1;             /* agent_win_list()'s answer */
static uint32_t st_gen = 1;
static AgpWinList st_l;
static int display_size(int *w, int *h) { *w = st_gw; *h = st_gh; return DISPLAY_FB; }
static void display_view(int cw, int ch, int w, int h, int r[4])   /* dev_display.c's */
{
    int vw = cw, vh = ch;
    if ((int64_t)w * ch > (int64_t)h * cw) vh = (int)((int64_t)h * cw / w);
    else vw = (int)((int64_t)w * ch / h);
    r[0] = (cw - vw) / 2; r[1] = (ch - vh) / 2; r[2] = vw; r[3] = vh;
}
static int agent_connected(void) { return st_up; }
static int agent_win_able(void) { return 1; }
static int agent_win_watch(int on) { st_watch = on; return AGENT_R_OK; }
static const char *agent_result_text(int r) { (void)r; return ""; }
static int agent_win_list(AgpWinList *l, uint32_t *gen)
{
    if (*gen == st_gen) return 0;
    *gen = st_gen; *l = st_l;
    return st_list;
}
static int input_tablet_active(void) { return 1; }
static void tablet_send(HWND h, LPARAM l, int wheel) { (void)h; (void)l; (void)wheel; st_tabs++; st_btn = tab_btn; }
static void mouse_grab(HWND h, int on) { (void)h; (void)on; }
static char st_note[400];
static void win_note(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(st_note, sizeof st_note, fmt, a);
    va_end(a);
}
#include "seam_win.h"

static int guest_keys;
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l)   /* vslop.c's wndproc() in short */
{
    LRESULT r;
    if (seam_msg(h, m, w, l)) return 0;
    if (vmwin_msg(h, m, w, l, &r)) return r;
    switch (m) {
    case WM_KEYDOWN: case WM_KEYUP: guest_keys++; return 0;
    case WM_LBUTTONDOWN: tab_btn |= 1; SetCapture(h); tablet_send(h, l, 0); return 0;
    case WM_LBUTTONUP: tab_btn &= ~1; tablet_send(h, l, 0); if (!tab_btn) ReleaseCapture(); return 0;
    case WM_MOUSEMOVE: case WM_RBUTTONDOWN: case WM_RBUTTONUP: tablet_send(h, l, 0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static HWND W;
static void pump(void)
{
    MSG m;
    for (int i = 0; i < 10; i++) {
        /* the pointer of the test's X server is not part of the test */
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE))
            if (m.message < WM_MOUSEFIRST || m.message > WM_MOUSELAST) DispatchMessageW(&m);
        Sleep(5);
    }
}
static void key(int vk, int sc, int ext, int down)
{
    SendMessageW(W, down ? WM_KEYDOWN : WM_KEYUP, (WPARAM)vk, 1 | (LPARAM)sc << 16 | (LPARAM)ext << 24 | (down ? 0 : (LPARAM)3 << 30));
}
#define HOST(down) key(VK_CONTROL, 0x1D, 1, down)
#define ESC(down) key(VK_ESCAPE, 1, 0, down)
static void mouse(UINT m, int sx, int sy)   /* at a screen point */
{
    POINT p = { sx, sy };
    ScreenToClient(W, &p);
    SendMessageW(W, m, m == WM_LBUTTONUP || m == WM_RBUTTONUP ? 0 : MK_LBUTTON, MAKELPARAM((short)p.x, (short)p.y));
}
static RECT rect(void) { RECT r; GetWindowRect(W, &r); return r; }
static int at(int x, int y) { RECT r = rect(); if (r.left != x || r.top != y) printf("window at %ld,%ld\n", (long)r.left, (long)r.top); return r.left == x && r.top == y; }
static POINT client0(void) { POINT p = { 0, 0 }; ClientToScreen(W, &p); return p; }
static void normal(int x, int y, int cw, int ch)   /* the normal window, its client area of that size */
{
    RECT f = { 0, 0, cw, ch };
    AdjustWindowRect(&f, WS_OVERLAPPEDWINDOW, FALSE);
    SetWindowPos(W, NULL, x, y, f.right - f.left, f.bottom - f.top, SWP_NOZORDER);
    pump();
}
static void list(int n, int x, int y, int w, int h)
{
    memset(&st_l, 0, sizeof st_l);
    st_l.sw = (uint16_t)st_gw; st_l.sh = (uint16_t)st_gh; st_l.n = (uint32_t)n;
    st_l.r[0] = (AgpRect){ x, y, w, h };
    st_list = 1; st_gen++;
}

static void test_place(void)
{
    normal(200, 150, 640, 400);
    RECT n = rect();
    POINT c = client0();
    seam_set(W, 1, NULL);
    CHECK(seam.on && st_watch && at(c.x, c.y), "on: the guest's first pixel stays at %ld,%ld", (long)c.x, (long)c.y);
    CHECK(rect().right - rect().left == 640 && !(GetWindowLongPtrW(W, GWL_STYLE) & WS_CAPTION), "the guest screen's size, no frame");
    CHECK(strstr(st_note, "Right Ctrl+S leaves") && strstr(st_note, "Right Ctrl+drag"), "the note: %s", st_note);
    seam_set(W, 0, NULL);
    RECT m = rect();
    CHECK(EqualRect(&n, &m) && !st_watch, "off: the normal window where it was");
    /* scaled to half: the same centre */
    normal(300, 200, 320, 200);
    c = client0();
    seam_set(W, 1, NULL);
    CHECK(at(c.x - 160, c.y - 100), "a scaled picture: around its centre");
    seam_set(W, 0, NULL);
    /* partly off the screen's bottom right */
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    normal(sw - 300, sh - 200, 640, 400);
    n = rect();
    seam_set(W, 1, NULL);
    CHECK(at(wa.right - 640, wa.bottom - 400), "partly off the screen: shifted onto it");
    seam_set(W, 0, NULL);
    m = rect();
    CHECK(EqualRect(&n, &m), "off: not moved by the user, so back where it was");
    /* maximized */
    normal(100, 100, 640, 400);
    ShowWindow(W, SW_MAXIMIZE);
    pump();
    n = rect();
    RECT rc;
    GetClientRect(W, &rc);
    c = client0();
    int v[4];
    display_view(rc.right, rc.bottom, 640, 400, v);
    seam_set(W, 1, NULL);
    CHECK(at(c.x + v[0] + (v[2] - 640) / 2, c.y + v[1] + (v[3] - 400) / 2) && !IsZoomed(W), "maximized: around the picture's centre");
    seam_set(W, 0, NULL);
    m = rect();   /* at once: Wine's X11 driver without a window manager takes it back later */
    CHECK(IsZoomed(W) && EqualRect(&n, &m), "off: maximized again (%d: %ld,%ld-%ld,%ld, was %ld,%ld-%ld,%ld)", IsZoomed(W),
          (long)m.left, (long)m.top, (long)m.right, (long)m.bottom, (long)n.left, (long)n.top, (long)n.right, (long)n.bottom);
    ShowWindow(W, SW_RESTORE);
    pump();
    /* larger than the monitor: its corner, 1:1 (never scaled into it) */
    st_gw = sw + 400; st_gh = sh + 300;
    normal(150, 100, 640, 400);
    seam_set(W, 1, NULL);
    n = rect();
    CHECK(n.right - n.left == st_gw && n.bottom - n.top == st_gh, "larger than the monitor: 1:1 (%ld x %ld)", (long)(n.right - n.left), (long)(n.bottom - n.top));
    CHECK(n.left <= 0 && n.top <= 0 && n.right >= sw && n.bottom >= sh, "... covering it");
    seam_set(W, 0, NULL);
    st_gw = 640; st_gh = 400;
}

static void test_drag(void)
{
    normal(200, 150, 640, 400);
    RECT n = rect();
    POINT c = client0();
    seam_set(W, 1, NULL);
    /* without the host key: the guest's */
    int tabs = st_tabs;
    mouse(WM_LBUTTONDOWN, 400, 300); mouse(WM_MOUSEMOVE, 420, 300); mouse(WM_LBUTTONUP, 420, 300);
    CHECK(st_tabs == tabs + 3 && at(c.x, c.y), "a plain drag is the guest's");
    /* with it */
    tabs = st_tabs;
    int gk = guest_keys, taps = vmw.taps;
    HOST(1);
    mouse(WM_LBUTTONDOWN, 400, 300);
    CHECK(GetCapture() == W, "the drag has the capture");
    mouse(WM_MOUSEMOVE, 430, 310);
    CHECK(at(c.x + 30, c.y + 10), "moved by 30,10");
    list(1, 50, 50, 300, 200);   /* the guest's windows change meanwhile */
    seam_tick(W);
    CHECK(at(c.x + 30, c.y + 10) && GetCapture() == W, "a new window list: shaped, not moved, still dragging");
    HOST(0);
    mouse(WM_RBUTTONDOWN, 430, 310); mouse(WM_RBUTTONUP, 430, 310);
    mouse(WM_MOUSEMOVE, 460, 330);
    mouse(WM_LBUTTONUP, 470, 340);
    CHECK(at(c.x + 70, c.y + 40) && GetCapture() != W, "the host key let go first: it goes on to the button-up");
    CHECK(st_tabs == tabs && guest_keys == gk && !tab_btn, "the guest saw nothing (%d events, %d keys)", st_tabs - tabs, guest_keys - gk);
    CHECK(vmw.taps == taps && !vmw.tapped, "the host key was not tapped: no menu, the mouse not released");
    HOST(1); mouse(WM_LBUTTONDOWN, 400, 300); mouse(WM_LBUTTONUP, 400, 300); HOST(0);
    CHECK(st_tabs == tabs && vmw.taps == taps && at(c.x + 70, c.y + 40), "a click with the host key: nothing at all");
    HOST(1); HOST(0);
    CHECK(vmw.taps == taps + 1, "a tap afterwards is a tap again");
    vmwin_untap(W);
    /* off: moved along; on: the same place */
    seam_set(W, 0, NULL);
    CHECK(at(n.left + 70, n.top + 40) && rect().right - rect().left == n.right - n.left, "off: the normal window moved along, at its size");
    seam_set(W, 1, NULL);
    CHECK(at(c.x + 70, c.y + 40), "on again: the same place");
    /* Esc */
    HOST(1); mouse(WM_LBUTTONDOWN, 400, 300); mouse(WM_MOUSEMOVE, 300, 200); HOST(0);
    ESC(1);
    CHECK(at(c.x + 70, c.y + 40), "Esc: back where the drag began");
    ESC(1); ESC(0);
    mouse(WM_MOUSEMOVE, 310, 210); mouse(WM_LBUTTONUP, 310, 210);
    CHECK(at(c.x + 70, c.y + 40) && st_tabs == tabs && guest_keys == gk && GetCapture() != W, "the Esc, its repeat and the button-up are not the guest's");
    ESC(1); ESC(0);
    CHECK(guest_keys == gk + 2, "the next Esc is");
    /* the capture lost */
    HOST(1); mouse(WM_LBUTTONDOWN, 400, 300); mouse(WM_MOUSEMOVE, 410, 300);
    ReleaseCapture();
    mouse(WM_MOUSEMOVE, 500, 300);
    CHECK(at(c.x + 80, c.y + 40), "the capture lost: it stays where it was");
    mouse(WM_LBUTTONUP, 500, 300);
    HOST(0);
    CHECK(st_tabs == tabs, "the button-up eaten");
    /* the guest holds another button as the drag begins: let go there */
    tab_btn = 2;
    HOST(1); mouse(WM_LBUTTONDOWN, 400, 300);
    CHECK(st_tabs == tabs + 1 && !st_btn, "the guest's held button let go");
    mouse(WM_LBUTTONUP, 400, 300); HOST(0);
    /* off every screen: a grip of the guest's window stays */
    list(1, 50, 50, 300, 200);
    seam_tick(W);
    HOST(1); mouse(WM_LBUTTONDOWN, 400, 300); mouse(WM_MOUSEMOVE, -20000, 300);
    CHECK(rect().left + 50 + 300 == UI_SEAM_GRIP, "dragged off the left: %ld of the guest's window left", (long)(rect().left + 350));
    /* the agent goes away during the drag */
    st_up = 0;
    tabs = st_tabs;
    seam_tick(W);
    CHECK(!seam.on && GetCapture() != W && (GetWindowLongPtrW(W, GWL_STYLE) & WS_CAPTION), "seamless mode ended by itself during the drag");
    CHECK(rect().left >= 0 && rect().top >= 0, "the normal window all on the screen");
    mouse(WM_LBUTTONUP, 0, 300); HOST(0);
    CHECK(st_tabs == tabs && vmw.taps == taps + 1, "its button-up and the host key: still nothing");
    st_up = 1;
    /* on again: the place kept although it is partly off; then the window in reach closes */
    seam_set(W, 1, NULL);
    list(1, 50, 50, 300, 200);
    seam_tick(W);
    CHECK(rect().left + 350 == UI_SEAM_GRIP, "on again: the same place, partly off the screen (%ld)", (long)rect().left);
    list(1, 0, 0, 100, 100);
    seam_tick(W);
    CHECK(rect().left + 100 == UI_SEAM_GRIP, "only a window off the screen is left: shifted into reach (%ld)", (long)rect().left);
    /* every window closed or minimized (an older agent's empty list): the whole screen, not an invisible window */
    st_l.n = 0; st_gen++;
    seam_tick(W);
    HRGN rg = CreateRectRgn(0, 0, 0, 0);
    RECT box = { 0, 0, 0, 0 };
    int kind = GetWindowRgn(W, rg);
    GetRgnBox(rg, &box);
    DeleteObject(rg);
    CHECK(kind == SIMPLEREGION && box.right == st_gw && box.bottom == st_gh, "no guest window: the whole screen shows (%d: %ldx%ld)", kind, (long)box.right, (long)box.bottom);
    seam_set(W, 0, NULL);
}

int main(void)
{
    WNDCLASSW wc;
    static const VmwOps ops;
    setvbuf(stdout, NULL, _IONBF, 0);
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"seamtest";
    RegisterClassW(&wc);
    W = CreateWindowW(L"seamtest", L"seamtest", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 200, 150, 640, 400, NULL, NULL, wc.hInstance, NULL);
    vmwin_init(W, &ops, UI_MENU_AUTO);
    vmw.no_keystate = 1;   /* the keys are sent, GetKeyState() does not know them */
    vmw.no_menuloop = 1;
    pump();
    test_place();
    test_drag();
    DestroyWindow(W);
    printf("%s: seamless mode's window: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails != 0;
}
