/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test_close_win.c - the window's close button (src/close_win.h) on a
 * stand-in window, with the machine stubbed out: the dialog's three
 * buttons and Cancel (clicked by the dialog's own callback), the
 * MessageBox fallback, hide and show, the notification-area icon's
 * commands, -close policies that skip the dialog, and a plain WM_CLOSE
 * (vslop-manager's Stop) that must turn off without any dialog. Built with
 * MinGW; run under Wine by tests/test_close.sh (or on Windows).
 */
#include <windows.h>
#include <stdio.h>
#include "close_win.h"

static int fails, checks, powers, hidings, view_ok, destroyed, td_shown, boxes, box_answer;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static void st_power(void) { powers++; }
static void st_hiding(HWND h) { (void)h; hidings++; }
static int st_can_view(void) { return view_ok; }
static const CloseOps ops = { st_power, st_hiding, st_can_view };
static int st_box(HWND h, const wchar_t *t, UINT f) { (void)h; (void)t; (void)f; boxes++; return box_answer; }

static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l)
{
    LRESULT r;
    if (closewin_msg(h, m, w, l, &r)) return r;
    if (m == WM_DESTROY) { destroyed++; return 0; }
    return DefWindowProcW(h, m, w, l);
}

static HWND mkwin(int policy)
{
    HWND h = CreateWindowW(L"closetest", L"vslop test", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 300, 200, NULL, NULL,
                           GetModuleHandleW(NULL), NULL);
    memset(&cw, 0, sizeof cw);
    cw.msgbox = st_box;
    closewin_init(h, policy, &ops);
    return h;
}
static void pump(void)
{
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
}
static void x(HWND h) { SendMessageW(h, WM_SYSCOMMAND, SC_CLOSE, 0); pump(); }

/* Count the dialogs titled "vslop" as they are created (a CBT hook): the
 * task dialog is clicked by close_win.h's own callback, so this is how the
 * test knows it really opened. */
static HHOOK hook;
static LRESULT CALLBACK cbt(int code, WPARAM w, LPARAM l)
{
    if (code == HCBT_CREATEWND) {
        CBT_CREATEWNDW *c = (CBT_CREATEWNDW *)l;
        if (c->lpcs->lpszClass && !IS_INTRESOURCE(c->lpcs->lpszClass) && !wcscmp(c->lpcs->lpszClass, L"#32770") &&
            c->lpcs->lpszName && !wcscmp(c->lpcs->lpszName, L"vslop"))
            td_shown++;
        else if (IS_INTRESOURCE(c->lpcs->lpszClass) && (ULONG_PTR)c->lpcs->lpszClass == 32770 &&
                 c->lpcs->lpszName && !wcscmp(c->lpcs->lpszName, L"vslop"))
            td_shown++;
    }
    return CallNextHookEx(hook, code, w, l);
}

int main(void)
{
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wp;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"closetest";
    RegisterClassW(&wc);
    hook = SetWindowsHookExW(WH_CBT, cbt, NULL, GetCurrentThreadId());
    view_ok = 1;   /* Wine may have no notification area: the viewer is the way back */

    /* parsing */
    CHECK(close_parse("ask") == CLOSE_ASK && close_parse("background") == CLOSE_BACKGROUND &&
          close_parse("shutdown") == CLOSE_SHUTDOWN && close_parse("poweroff") == CLOSE_POWEROFF &&
          close_parse("off") < 0 && close_parse("") < 0 && close_parse(NULL) < 0, "close_parse");

    /* ask -> Keep running in the background: hidden, still there; the icon shows it again */
    HWND h = mkwin(CLOSE_ASK);
    cw.test_click = CW_BACKGROUND;
    x(h);
    int via_td = td_shown > 0;
    CHECK(via_td || boxes == 0, "a dialog was shown (task dialog %d, boxes %d)", td_shown, boxes);
    CHECK(IsWindow(h) && !IsWindowVisible(h) && cw.hidden && hidings == 1 && !destroyed, "background: hidden, running");
    printf("note: task dialog %s; notification-area icon %s\n", via_td ? "shown" : "NOT shown", cw.tray ? "added" : "not available (Wine without a tray?)");
    closewin_tray_cmd(h, CW_CMD_SHOW);
    pump();
    CHECK(IsWindowVisible(h) && !cw.hidden && !cw.tray, "shown again from the icon");
    if (cw.tray == 0) {   /* the icon's own message (a click on it) shows it too */
        x(h);
        CHECK(!IsWindowVisible(h), "hidden again");
        SendMessageW(h, CW_TRAY_MSG, 1, WM_LBUTTONUP);
        CHECK(IsWindowVisible(h), "a click on the icon shows it");
    }

    /* ask -> Shut down: the power button, window stays, title note */
    int td0 = td_shown;
    cw.test_click = CW_SHUTDOWN;
    x(h);
    CHECK(powers == 1 && IsWindowVisible(h) && !destroyed && *closewin_title_note(), "shutdown: power button, window stays");
    CHECK(!via_td || td_shown == td0 + 1, "shutdown asked through the task dialog");
    /* ask -> Cancel: nothing */
    cw.test_click = IDCANCEL;
    x(h);
    CHECK(powers == 1 && IsWindowVisible(h) && !destroyed, "cancel: nothing happens");
    /* the icon's Shut down, and Turn off answered No */
    closewin_tray_cmd(h, CW_CMD_SHUTDOWN);
    CHECK(powers == 2, "icon: shut down");
    box_answer = IDNO;
    closewin_tray_cmd(h, CW_CMD_POWEROFF);
    pump();
    CHECK(IsWindow(h) && !destroyed && boxes >= 1, "icon: turn off, answered no");
    /* ask -> Turn off now */
    cw.test_click = CW_POWEROFF;
    x(h);
    CHECK(!IsWindow(h) && destroyed == 1, "turn off: the window is destroyed");

    /* no task dialog: the MessageBox (Yes background, No shut down / turn off) */
    destroyed = 0; powers = 0; boxes = 0;
    h = mkwin(CLOSE_ASK);
    cw.no_taskdialog = 1;
    box_answer = IDYES; x(h);
    CHECK(boxes == 1 && !IsWindowVisible(h), "fallback: yes = background");
    closewin_show(h);
    box_answer = IDNO; x(h);
    CHECK(powers == 1 && IsWindow(h), "fallback: no = shut down");
    box_answer = IDCANCEL; x(h);
    CHECK(IsWindow(h) && powers == 1, "fallback: cancel");
    box_answer = IDNO; x(h);
    CHECK(!IsWindow(h) && destroyed == 1, "fallback: no after the button = turn off");

    /* policies that do not ask */
    destroyed = 0; powers = 0; boxes = 0; td0 = td_shown;
    h = mkwin(CLOSE_POWEROFF);
    x(h);
    CHECK(!IsWindow(h) && destroyed == 1 && td_shown == td0 && !boxes, "-close poweroff: off without asking");
    h = mkwin(CLOSE_SHUTDOWN);
    x(h);
    CHECK(IsWindow(h) && powers == 1 && td_shown == td0, "-close shutdown: button without asking");
    DestroyWindow(h); pump();
    h = mkwin(CLOSE_BACKGROUND);
    x(h);
    CHECK(IsWindow(h) && !IsWindowVisible(h) && td_shown == td0, "-close background: hidden without asking");

    /* nowhere to come back to: no icon and no viewer -> the window stays */
    closewin_show(h);
    cw.no_tray = 1;
    view_ok = 0; boxes = 0;
    x(h);
    CHECK(IsWindowVisible(h) && boxes == 1 && !cw.hidden, "no icon, no viewer: the window stays, with a note");
    view_ok = 1;
    x(h);
    CHECK(!IsWindowVisible(h) && cw.hidden && !cw.tray, "no icon but a viewer (-attach): hidden");
    closewin_show(h);
    cw.no_tray = 0;
    DestroyWindow(h); pump();

    /* a plain WM_CLOSE (vslop-manager's Stop, taskkill): off, no dialog - even while hidden */
    destroyed = 0; boxes = 0; td0 = td_shown;
    h = mkwin(CLOSE_ASK);
    cw.test_click = IDCANCEL;   /* a dialog, if one came, would not hang the test */
    SendMessageW(h, WM_SYSCOMMAND, SC_CLOSE, 0);   /* cancelled: still here */
    td0 = td_shown; boxes = 0;
    cw.test_click = CW_BACKGROUND;
    x(h);
    td0 = td_shown; boxes = 0;
    cw.test_click = IDCANCEL;
    PostMessageW(h, WM_CLOSE, 0, 0);
    pump();
    CHECK(!IsWindow(h) && destroyed == 1 && td_shown == td0 && !boxes && !cw.tray, "WM_CLOSE: off without asking, icon gone");

    UnhookWindowsHookEx(hook);
    printf("%s: close button: %d checks, %d failed%s\n", fails ? "FAIL" : "PASS", checks, fails,
           via_td ? "" : " (the task dialog did not show: MessageBox path only)");
    return fails != 0;
}
