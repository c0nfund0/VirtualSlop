/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * test_vmwin_win.c - the VM window's menu bar and host key
 * (src/vmwin_win.h) on a stand-in window, the machine stubbed out: the
 * menus (five, and the host-key note), WM_COMMAND -> the command,
 * WM_INITMENUPOPUP's checks and greyed items, Reset and Power off asking
 * first (task dialog: the action and Cancel; vslop's own dialog without
 * it, Cancel the default), the host key's chords as key messages, F11 and
 * Alt going on to the guest, full screen (no menu bar, no frame, back),
 * Help's two dialogs. Saves pictures of the window, and of it with its
 * Machine menu open, as BMP into the folder given (tests/test_vmwin.sh
 * turns them into PNG). Built with MinGW; run under Wine (or on Windows).
 */
#include <windows.h>
#include <stdio.h>
#include "close_win.h"
#include "vmwin_win.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static int ran[VMC_COUNT], guest_keys, last_guest_vk, st_paused, st_crashed, st_agent, boxes;
static wchar_t box_text[4096];
static void st_cmd(HWND h, int c) { (void)h; if (c > 0 && c < VMC_COUNT) ran[c]++; }
static void st_state(VmwState *s) { s->paused = st_paused; s->crashed = st_crashed; s->agent = st_agent; s->snapshot = 1; }
static const VmwOps ops = { st_cmd, st_state, L"Version 0.1.0 (test)\nBuilt today" };
static int st_box(HWND h, const wchar_t *t, const wchar_t *c, UINT f)
{
    (void)h; (void)c; (void)f;
    boxes++;
    wcsncpy(box_text, t, 4095);
    return IDOK;
}
static void st_power(void) {}
static void st_hiding(HWND h) { (void)h; }
static int st_view(void) { return 1; }
static const CloseOps cops = { st_power, st_hiding, st_view };

static const char *shots;
static int shot_menu_open;
/* A picture of the screen where window H is (tests/test_vmwin.sh runs
 * this in a Wine virtual desktop of its own: nothing else is on that
 * screen), with BELOW more pixels under it (an open menu may reach out). */
static void save_bmp(const char *name, HWND h, int below)
{
    char path[600];
    snprintf(path, sizeof path, "%s/%s.bmp", shots, name);
    RECT r;
    GetWindowRect(h, &r);
    int w = r.right - r.left, ht = r.bottom - r.top + below;
    HDC s = GetDC(NULL), m = CreateCompatibleDC(s);
    HBITMAP b = CreateCompatibleBitmap(s, w, ht);
    SelectObject(m, b);
    BitBlt(m, 0, 0, w, ht, s, r.left, r.top, SRCCOPY);
    BITMAPINFOHEADER bi;
    memset(&bi, 0, sizeof bi);
    bi.biSize = sizeof bi; bi.biWidth = w; bi.biHeight = ht; bi.biPlanes = 1; bi.biBitCount = 24;
    DWORD row = ((DWORD)w * 3 + 3) & ~3u, size = row * (DWORD)ht;
    BYTE *px = (BYTE *)malloc(size);
    if (px && GetDIBits(m, b, 0, (UINT)ht, px, (BITMAPINFO *)&bi, DIB_RGB_COLORS)) {
        BITMAPFILEHEADER fh;
        memset(&fh, 0, sizeof fh);
        fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof bi; fh.bfSize = fh.bfOffBits + size;
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(&fh, sizeof fh, 1, f); fwrite(&bi, sizeof bi, 1, f); fwrite(px, size, 1, f); fclose(f); }
    }
    free(px);
    DeleteObject(b); DeleteDC(m); ReleaseDC(NULL, s);
}

static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l)
{
    LRESULT r;
    if (closewin_msg(h, m, w, l, &r)) return r;
    if (vmwin_msg(h, m, w, l, &r)) return r;
    if (m == WM_TIMER && w == 77 && shots) {   /* the Machine menu has been open for a moment: its picture */
        KillTimer(h, 77);
        shot_menu_open = 1;
        save_bmp("vmwin_menu_machine", h, 0);
        EndMenu();
        return 0;
    }
    if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) { guest_keys++; last_guest_vk = (int)w; return 0; }   /* "the guest" */
    if (m == WM_KEYUP || m == WM_SYSKEYUP) return 0;
    if (m == WM_PAINT || m == WM_PRINTCLIENT) {
        PAINTSTRUCT ps;
        HDC dc = m == WM_PAINT ? BeginPaint(h, &ps) : (HDC)w;
        RECT rc;
        GetClientRect(h, &rc);
        FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetTextColor(dc, RGB(170, 170, 170)); SetBkMode(dc, TRANSPARENT);
        TextOutW(dc, 8, 8, L"C:\\>_", 5);
        vmwin_paint(dc);
        if (m == WM_PAINT) EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void pump(void)
{
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
}
static void cmd(HWND h, int c) { SendMessageW(h, WM_COMMAND, VMW_ID(c), 0); pump(); }
static LPARAM kl(int sc, int ext, int up) { return 1 | (LPARAM)sc << 16 | (LPARAM)ext << 24 | (up ? (LPARAM)3 << 30 : 0); }
static void key(HWND h, int vk, int sc, int ext, int down)
{
    PostMessageW(h, down ? WM_KEYDOWN : WM_KEYUP, (WPARAM)vk, kl(sc, ext, !down));
    pump();
}

/* vslop's own dialog (no task dialog): note its default button, press WANT */
static HHOOK hook;
static int own_shown, own_defid, own_want;
static LRESULT CALLBACK cbt(int code, WPARAM w, LPARAM l)
{
    if (code == HCBT_ACTIVATE && own_want) {
        HWND d = (HWND)w;
        wchar_t cls[32], t[32];
        GetClassNameW(d, cls, 32);
        GetWindowTextW(d, t, 32);
        if (!wcscmp(cls, L"#32770") && !wcscmp(t, L"vslop") && GetDlgItem(d, IDCANCEL)) {
            own_shown++;
            own_defid = LOWORD(SendMessageW(d, DM_GETDEFID, 0, 0));
            PostMessageW(d, WM_COMMAND, MAKEWPARAM(own_want, BN_CLICKED), (LPARAM)GetDlgItem(d, own_want));
            own_want = 0;
        }
    }
    return CallNextHookEx(hook, code, w, l);
}

int main(int argc, char **argv)
{
    shots = argc > 1 ? argv[1] : NULL;
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wp;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = L"vmwintest";
    RegisterClassW(&wc);
    hook = SetWindowsHookExW(WH_CBT, cbt, NULL, GetCurrentThreadId());
    RECT wr = { 0, 0, 720, 400 };
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, TRUE);
    HWND h = CreateWindowW(L"vmwintest", L"bootdemo - vslop", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 20, 20,
                           wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, wc.hInstance, NULL);
    closewin_init(h, CLOSE_ASK, &cops);
    vmw.msgbox = st_box;
    vmw.no_keystate = 1;
    vmwin_init(h, &ops);
    pump();

    /* the menu bar: Machine, Input, Devices, View, Help and the host-key note */
    HMENU bar = GetMenu(h);
    CHECK(bar && GetMenuItemCount(bar) == 6, "menu bar with 6 items (%d)", bar ? GetMenuItemCount(bar) : -1);
    wchar_t t[128];
    GetMenuStringW(bar, 0, t, 128, MF_BYPOSITION);
    CHECK(!wcscmp(t, L"&Machine"), "first menu: %ls", t);
    GetMenuStringW(bar, 4, t, 128, MF_BYPOSITION);
    CHECK(!wcscmp(t, L"&Help"), "fifth menu: %ls", t);
    GetMenuStringW(bar, VMW_ID(VMC_RESET), t, 128, MF_BYCOMMAND);
    CHECK(!wcscmp(t, L"&Reset...\tRight Ctrl+R"), "reset item: %ls", t);
    GetMenuStringW(bar, VMW_ID(VMC_POWEROFF), t, 128, MF_BYCOMMAND);
    CHECK(!wcscmp(t, L"Power &off..."), "power off item, no shortcut: %ls", t);
    CHECK(GetMenuState(bar, VMW_ID_HOSTKEY, MF_BYCOMMAND) & MF_GRAYED, "host-key note not clickable");

    /* checks and greyed items follow the state */
    st_paused = 1; st_agent = 0;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 0), 0);
    CHECK(GetMenuState(bar, VMW_ID(VMC_PAUSE), MF_BYCOMMAND) & MF_CHECKED, "Pause checked while paused");
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 2), 2);
    CHECK(GetMenuState(bar, VMW_ID(VMC_SEND_FILES), MF_BYCOMMAND) & MF_GRAYED, "no agent: Send files greyed");
    st_paused = 0; st_agent = 1;
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 0), 0);
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 2), 2);
    CHECK(!(GetMenuState(bar, VMW_ID(VMC_PAUSE), MF_BYCOMMAND) & MF_CHECKED), "Pause unchecked when running");
    CHECK(!(GetMenuState(bar, VMW_ID(VMC_SEND_FILES), MF_BYCOMMAND) & MF_GRAYED), "agent: Send files there");

    /* WM_COMMAND -> the command, for every command vslop.c carries out */
    static const int plain[] = { VMC_PAUSE, VMC_POWER_BUTTON, VMC_SNAP_SAVE, VMC_SNAP_LOAD, VMC_CAD, VMC_PASTE,
                                 VMC_KBD_US, VMC_KBD_FI, VMC_KBD_TOGGLE, VMC_RELEASE_MOUSE, VMC_RECEIVED,
                                 VMC_SEND_FILES, VMC_FIT, VMC_SCREENSHOT, VMC_WEBSITE };
    for (unsigned i = 0; i < sizeof plain / sizeof plain[0]; i++) {
        int before = ran[plain[i]];
        cmd(h, plain[i]);
        CHECK(ran[plain[i]] == before + 1, "command %d routed", plain[i]);
    }
    CHECK(vmw.asked == 0, "none of those asked");
    SendMessageW(h, WM_COMMAND, VMW_ID(VMC_COUNT), 0);
    SendMessageW(h, WM_COMMAND, 0x1234, 0);
    int total = 0;
    for (int i = 0; i < VMC_COUNT; i++) total += ran[i];
    CHECK(total == (int)(sizeof plain / sizeof plain[0]), "unknown ids: nothing");

    /* Reset and Power off ask: the task dialog's Cancel keeps running, its button runs */
    vmw.test_click = IDCANCEL;
    cmd(h, VMC_RESET);
    CHECK(vmw.asked == 1 && ran[VMC_RESET] == 0, "reset, Cancel: not reset");
    vmw.test_click = VMW_OK;
    cmd(h, VMC_RESET);
    CHECK(vmw.asked == 2 && ran[VMC_RESET] == 1, "reset, Reset: reset");
    st_crashed = 1;
    cmd(h, VMC_RESET);
    CHECK(vmw.asked == 3 && ran[VMC_RESET] == 2, "crashed: asks too");
    st_crashed = 0;
    vmw.test_click = IDCANCEL;
    cmd(h, VMC_POWEROFF);
    CHECK(ran[VMC_POWEROFF] == 0, "power off, Cancel");
    vmw.test_click = VMW_OK;
    cmd(h, VMC_POWEROFF);
    CHECK(ran[VMC_POWEROFF] == 1, "power off, Turn off");
    /* without the task dialog: vslop's own, Cancel the default */
    vmw.test_click = 0;
    vmw.no_taskdialog = 1;
    own_want = IDCANCEL;
    cmd(h, VMC_RESET);
    CHECK(own_shown == 1 && own_defid == IDCANCEL && ran[VMC_RESET] == 2, "own dialog: Cancel default (%d), not reset", own_defid);
    own_want = VMW_OK;
    cmd(h, VMC_RESET);
    CHECK(own_shown == 2 && ran[VMC_RESET] == 3, "own dialog: Reset");
    vmw.no_taskdialog = 0;

    /* the host key: Right Ctrl (E0 1D) + R asks to reset; neither reaches the guest */
    guest_keys = 0;
    vmw.test_click = IDCANCEL;
    int asked = vmw.asked;
    key(h, VK_CONTROL, 0x1D, 1, 1);
    key(h, 'R', 0x13, 0, 1);
    key(h, 'R', 0x13, 0, 0);
    key(h, VK_CONTROL, 0x1D, 1, 0);
    CHECK(vmw.asked == asked + 1 && ran[VMC_RESET] == 3 && guest_keys == 0, "Right Ctrl+R: asks, guest saw nothing (%d)", guest_keys);
    key(h, VK_CONTROL, 0x1D, 1, 1);
    key(h, 'P', 0x19, 0, 1);
    key(h, VK_CONTROL, 0x1D, 1, 0);
    key(h, 'P', 0x19, 0, 0);
    CHECK(ran[VMC_PAUSE] == 2 && guest_keys == 0, "Right Ctrl+P pauses");
    key(h, VK_CONTROL, 0x1D, 1, 1);
    key(h, VK_DELETE, 0x53, 1, 1);
    key(h, VK_DELETE, 0x53, 1, 0);
    key(h, VK_CONTROL, 0x1D, 1, 0);
    CHECK(ran[VMC_CAD] == 2 && guest_keys == 0, "Right Ctrl+Del: Ctrl+Alt+Del");
    int rel = ran[VMC_RELEASE_MOUSE];
    key(h, VK_CONTROL, 0x1D, 1, 1);
    key(h, VK_CONTROL, 0x1D, 1, 0);
    CHECK(ran[VMC_RELEASE_MOUSE] == rel + 1, "Right Ctrl alone releases the mouse");
    /* the guest's keys: F11, F12, R, left Ctrl, Alt (WM_SYSKEYDOWN) */
    key(h, VK_F11, 0x57, 0, 1);
    CHECK(guest_keys == 1 && last_guest_vk == VK_F11 && ran[VMC_RESET] == 3, "F11 goes to the guest");
    key(h, VK_F11, 0x57, 0, 0);
    key(h, VK_F12, 0x58, 0, 1);
    CHECK(guest_keys == 2 && last_guest_vk == VK_F12, "F12 goes to the guest");
    key(h, VK_CONTROL, 0x1D, 0, 1);
    key(h, 'R', 0x13, 0, 1);
    CHECK(guest_keys == 4 && last_guest_vk == 'R' && ran[VMC_RESET] == 3, "left Ctrl+R goes to the guest");
    key(h, 'R', 0x13, 0, 0);
    key(h, VK_CONTROL, 0x1D, 0, 0);
    PostMessageW(h, WM_SYSKEYDOWN, VK_MENU, kl(0x38, 0, 0) | (1 << 29));
    pump();
    CHECK(guest_keys == 5 && last_guest_vk == VK_MENU, "Alt goes to the guest");
    PostMessageW(h, WM_SYSKEYUP, VK_MENU, kl(0x38, 0, 1) | (1 << 29));
    pump();
    /* losing the focus forgets a held host key */
    key(h, VK_CONTROL, 0x1D, 1, 1);
    SendMessageW(h, WM_KILLFOCUS, 0, 0);
    key(h, 'R', 0x13, 0, 1);
    CHECK(last_guest_vk == 'R' && guest_keys == 6, "after a focus loss R is the guest's");
    key(h, 'R', 0x13, 0, 0);

    /* Help */
    cmd(h, VMC_SHORTCUTS);
    CHECK(boxes == 1 && wcsstr(box_text, L"Right Ctrl+R") && wcsstr(box_text, L"F11"), "shortcuts: %ls", box_text);
    vmw.test_click = IDOK;
    cmd(h, VMC_ABOUT);
    vmw.no_taskdialog = 1;
    cmd(h, VMC_ABOUT);
    CHECK(boxes == 2 && wcsstr(box_text, L"Version 0.1.0 (test)") && wcsstr(box_text, L"c0nfund0.github.io"),
          "about (message box): %ls", box_text);
    vmw.no_taskdialog = 0;
    vmw.test_click = 0;

    /* pictures: the window, then with its Machine menu open */
    if (shots) {
        InvalidateRect(h, NULL, TRUE);
        UpdateWindow(h);
        SetForegroundWindow(h);
        pump();
        Sleep(300);
        pump();
        save_bmp("vmwin_window", h, 0);
        SetTimer(h, 77, 700, NULL);
        RECT mr;   /* the Machine menu, dropped from its place on the bar */
        GetMenuItemRect(h, bar, 0, &mr);
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 0), 0);
        TrackPopupMenu(GetSubMenu(bar, 0), TPM_LEFTALIGN | TPM_TOPALIGN, mr.left, mr.bottom, 0, h, NULL);
        pump();
        CHECK(shot_menu_open, "the Machine menu opened (picture taken)");
    }

    /* full screen: no menu bar, no frame; and back */
    cmd(h, VMC_FULLSCREEN);
    CHECK(vmw.fullscreen && !GetMenu(h) && !(GetWindowLongPtrW(h, GWL_STYLE) & WS_CAPTION), "full screen");
    if (shots) { pump(); Sleep(200); pump(); save_bmp("vmwin_fullscreen", h, 0); }
    key(h, VK_CONTROL, 0x1D, 1, 1);
    key(h, 'F', 0x21, 0, 1);
    key(h, 'F', 0x21, 0, 0);
    key(h, VK_CONTROL, 0x1D, 1, 0);
    CHECK(!vmw.fullscreen && GetMenu(h) == bar && (GetWindowLongPtrW(h, GWL_STYLE) & WS_CAPTION), "Right Ctrl+F: back");

    DestroyWindow(h);
    printf("%s: VM window menus and host key under Wine: %d checks\n", fails ? "FAIL" : "PASS", checks);
    return fails != 0;
}
