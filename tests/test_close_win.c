/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_close_win.c - the window's close button (src/close_win.h) on a
 * stand-in window, with the machine stubbed out: the dialog's three
 * buttons and Cancel (clicked by the dialog's own callback), vslop's own
 * dialog when there is no task dialog (its buttons found by their names
 * and clicked, Enter and Esc), the icon's "Turn off" confirmation, the
 * manifest resource (ID 1, or Windows ignores it), hide and show, the notification-area icon's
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
static const CloseOps ops = { st_power, st_hiding, st_can_view, NULL, NULL };
static int saves, save_ok;   /* Save state (0.4): offered when can_save says so */
static int st_can_save(void) { return save_ok; }
static void st_savestate(HWND h) { (void)h; saves++; }
static const CloseOps ops_save = { st_power, st_hiding, st_can_view, st_can_save, st_savestate };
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
/* vslop's own dialog: when it opens, press the button named WANT (its
 * text without '&'), or a key (WANT_KEY); note its default button and the
 * names of all its buttons. */
static const wchar_t *want;
static int want_key, own_shown, own_defid, clicked_ok;
static wchar_t own_buttons[512];
static BOOL CALLBACK find_btn(HWND c, LPARAM l)
{
    wchar_t cls[32], t[128], u[128];
    GetClassNameW(c, cls, 32);
    if (_wcsicmp(cls, L"Button")) return TRUE;
    GetWindowTextW(c, t, 128);
    int j = 0;
    for (int i = 0; t[i] && j < 127; i++) if (t[i] != '&') u[j++] = t[i];
    u[j] = 0;
    if (wcslen(own_buttons) + wcslen(u) + 2 < 512) { wcscat(own_buttons, u); wcscat(own_buttons, L"|"); }
    if (want && !wcscmp(u, want)) { PostMessageW(c, BM_CLICK, 0, 0); clicked_ok++; }
    (void)l;
    return TRUE;
}
static LRESULT CALLBACK cbt(int code, WPARAM w, LPARAM l)
{
    if (code == HCBT_ACTIVATE && (want || want_key)) {
        HWND d = (HWND)w;
        wchar_t cls[32], t[32];
        GetClassNameW(d, cls, 32);
        GetWindowTextW(d, t, 32);
        if (!wcscmp(cls, L"#32770") && !wcscmp(t, L"vslop") && GetDlgItem(d, IDCANCEL)) {
            own_shown++;
            own_defid = LOWORD(SendMessageW(d, DM_GETDEFID, 0, 0));
            own_buttons[0] = 0;
            EnumChildWindows(d, find_btn, 0);
            if (want_key) { PostMessageW(d, WM_KEYDOWN, (WPARAM)want_key, 0); PostMessageW(d, WM_KEYUP, (WPARAM)want_key, 0); }
            want = NULL; want_key = 0;
        }
    }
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
    want = L"Cancel";
    closewin_tray_cmd(h, CW_CMD_POWEROFF);
    pump();
    CHECK(IsWindow(h) && !destroyed, "icon: turn off, Cancel");
    /* ask -> Turn off now */
    cw.test_click = CW_POWEROFF;
    x(h);
    CHECK(!IsWindow(h) && destroyed == 1, "turn off: the window is destroyed");

    /* no task dialog: vslop's own dialog, its buttons named after the actions */
    destroyed = 0; powers = 0; boxes = 0;
    h = mkwin(CLOSE_ASK);
    cw.no_taskdialog = 1;
    cw.test_click = 0;
    want = L"Keep running in background"; own_shown = 0; clicked_ok = 0;
    x(h);
    CHECK(own_shown == 1 && clicked_ok == 1 && !boxes && !IsWindowVisible(h) && cw.hidden, "own dialog: Keep running in background");
    CHECK(wcsstr(own_buttons, L"Keep running in background|") && wcsstr(own_buttons, L"Shut down guest|") &&
          wcsstr(own_buttons, L"Turn off now|") && wcsstr(own_buttons, L"Cancel|"), "own dialog's buttons: %ls", own_buttons);
    CHECK(own_defid == CW_BACKGROUND, "own dialog: Enter = Keep running in background (default id %d)", own_defid);
    closewin_show(h);
    want = L"Shut down guest"; x(h);
    CHECK(powers == 1 && IsWindow(h) && IsWindowVisible(h), "own dialog: Shut down guest");
    want = L"Cancel"; x(h);
    CHECK(IsWindow(h) && powers == 1 && !cw.hidden, "own dialog: Cancel");
    want_key = VK_ESCAPE; x(h);
    CHECK(IsWindow(h) && powers == 1 && !cw.hidden && own_shown == 4, "own dialog: Esc = Cancel");
    want_key = VK_RETURN; x(h);
    CHECK(IsWindow(h) && cw.hidden && !IsWindowVisible(h), "own dialog: Enter = Keep running in background");
    closewin_show(h);
    /* the icon's Turn off: its own confirmation, "Turn off" / "Cancel", Cancel the default */
    want = L"Cancel"; own_shown = 0;
    closewin_tray_cmd(h, CW_CMD_POWEROFF);
    CHECK(own_shown == 1 && IsWindow(h) && wcsstr(own_buttons, L"Turn off|") && own_defid == IDCANCEL && !boxes,
          "icon: turn off, Cancel (buttons %ls, default %d)", own_buttons, own_defid);
    want_key = VK_RETURN;
    closewin_tray_cmd(h, CW_CMD_POWEROFF);
    CHECK(IsWindow(h) && !destroyed, "icon: turn off, Enter = Cancel");
    want = L"Turn off now"; x(h);
    CHECK(!IsWindow(h) && destroyed == 1 && !boxes, "own dialog: Turn off now");
    destroyed = 0;
    h = mkwin(CLOSE_ASK);
    want = L"Turn off";
    closewin_tray_cmd(h, CW_CMD_POWEROFF);
    pump();
    CHECK(!IsWindow(h) && destroyed == 1 && !boxes, "icon: Turn off confirmed");

    /* Save state (0.4): a fourth choice when the VM can save it, else not there */
    destroyed = 0; powers = 0; boxes = 0;
    h = mkwin(CLOSE_ASK);
    cw.ops = &ops_save;
    save_ok = 1;
    cw.no_taskdialog = 0;
    cw.test_click = CW_SAVESTATE;
    x(h);
    CHECK(saves == 1 && IsWindow(h) && !destroyed && !powers, "task dialog: Save state");
    save_ok = 0;
    x(h);
    CHECK(saves == 1 && IsWindow(h) && !destroyed, "task dialog: no Save state when it cannot run");
    cw.no_taskdialog = 1;
    cw.test_click = 0;
    save_ok = 1;
    want = L"Save state, turn off"; own_shown = 0;
    x(h);
    CHECK(own_shown == 1 && saves == 2 && wcsstr(own_buttons, L"Save state, turn off|") && IsWindow(h), "own dialog: Save state (%ls)", own_buttons);
    save_ok = 0;
    want = L"Cancel"; own_shown = 0;
    x(h);
    CHECK(own_shown == 1 && !wcsstr(own_buttons, L"Save state") && saves == 2, "own dialog: no Save state when it cannot run (%ls)", own_buttons);
    DestroyWindow(h);
    pump();
    destroyed = 0;

    /* the manifest is resource ID 1 (linked in from src/vslop.rc): else
     * Windows ignores it - no common controls 6, so no task dialog */
    CHECK(FindResourceW(NULL, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(24)) != NULL, "manifest is resource ID 1");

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
