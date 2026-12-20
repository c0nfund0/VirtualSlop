/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_vmwin_win.c - the VM window's menu bar and host key
 * (src/vmwin_win.h) on a stand-in window, the machine stubbed out: the
 * menus (five, and the host-key note), WM_COMMAND -> the command,
 * WM_INITMENUPOPUP's checks and greyed items, Reset and Power off asking
 * first (task dialog: the action and Cancel; vslop's own dialog without
 * it, Cancel the default), the host key's chords as key messages, F11 and
 * Alt going on to the guest, full screen (no menu bar, no frame, back),
 * Help's two dialogs; the hidden menu bar (-menu auto): a tap shows it
 * and opens it for the keyboard (the menu's loop), Esc / a click / a
 * second tap hide it, chords do not show it, the picture (client area)
 * keeps its size, full screen's pop-up; -menu always. Saves pictures of
 * the window (bar hidden, bar tapped open, -menu always with its Machine
 * menu open, full screen) as BMP into the folder given (tests/test_vmwin.sh
 * turns them into PNG). Built with MinGW; run under Wine (or on Windows).
 *
 * Devices > USB devices (src/vmwin_usb_win.h), when the stand-in usbipd.exe
 * (tests/test_usbipd_stub.c) is given as the second argument: this program
 * runs itself as the USB helper ("-usb-helper", usb_helper_win.h; the
 * stand-ins named by VMWT_USBIPD / VMWT_WINGET, which only this test reads)
 * and the menu is filled from it: ticks, greyed items, attach and detach
 * through VmwOps.usb_plug (stubbed: no machine here), share and attach
 * (asked by the helper, not this process - its question answered by
 * VMWT_CONFIRM through USBH_TEST, which only this test defines: No runs
 * nothing, Yes runs the stand-in's "bind"; a failing bind; a bus ID the
 * helper does not see; its rate limit; requests sent while one was
 * pending refused), without usbipd-win the
 * install items (winget's stand-in logged; no winget: the download page
 * and the steps), Check again, no USB controller, no helper, and the
 * helper's replies parsed as untrusted.
 */
#include <windows.h>
#include <stdio.h>
#define USBH_TEST   /* the USB helper's question answered by usbh_test_confirm() below */
#include "close_win.h"
#include "vmwin_win.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static int ran[VMC_COUNT], guest_keys, last_guest_vk, st_paused, st_crashed, st_agent, boxes;
static wchar_t box_text[4096];
static void st_cmd(HWND h, int c) { (void)h; if (c > 0 && c < VMC_COUNT) ran[c]++; }
static int st_usb = 1;
static void st_state(VmwState *s) { s->paused = st_paused; s->crashed = st_crashed; s->agent = st_agent; s->snapshot = 1; s->usb = st_usb; }
/* the machine's side of the USB menu: which bus IDs are attached here, and attach/detach */
static char usb_here_ids[4][32];
static int plugs, plug_attach, plug_fail;
static char plug_busid[32], note_text[800];
static int st_usb_here(const char *b)
{
    for (int i = 0; i < 4; i++) if (!strcmp(usb_here_ids[i], b)) return 1;
    return 0;
}
static int st_usb_plug(int attach, const char *busid, char *msg, size_t n)
{
    plugs++; plug_attach = attach;
    snprintf(plug_busid, sizeof plug_busid, "%s", busid);
    if (plug_fail) { snprintf(msg, n, "no USB/IP server answers \x1b[2J"); return 0; }
    snprintf(msg, n, "%s %s (0781:5581 high speed) \x1b]0;x\x07", attach ? "attached" : "detached", busid);
    return 1;
}
static void st_note(HWND h, const char *m) { (void)h; snprintf(note_text, sizeof note_text, "%s", m); }
static const VmwOps ops = { st_cmd, st_state, L"Version 0.1.0 (test)\nBuilt today", st_usb_here, st_usb_plug, st_note };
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
static const CloseOps cops = { st_power, st_hiding, st_view, NULL, NULL };

static const char *shots;
static int shot_menu_open;
/* inside the menu's modal loop (timer 78): what was seen, then how to leave */
static int loop_phase, loop_seen, loop_bar, loop_in, loop_same_client, loop_forced;
static RECT loop_c0;
static void save_bmp(const char *name, HWND h, int below);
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
    if (m == WM_TIMER && w == 80 && shots) {   /* the USB devices menu is open: its picture */
        KillTimer(h, 80);
        shot_menu_open = 2;
        save_bmp("vmwin_menu_usb", h, 60);
        EndMenu();
        return 0;
    }
    if (m == WM_TIMER && w == 78) {   /* in the menu's loop (the tap's SC_KEYMENU, or full screen's pop-up) */
        KillTimer(h, 78);
        RECT c;
        GetClientRect(h, &c);
        loop_seen++;
        loop_bar = GetMenu(h) == vmw.bar;
        loop_in = vmw.in_loop;
        loop_same_client = c.right == loop_c0.right && c.bottom == loop_c0.bottom;
        if (shots && loop_phase == 1) save_bmp("vmwin_menu_keyboard", h, 0);
        if (loop_phase == 1 || loop_phase == 3) {   /* Esc leaves the menu (twice: a dropped menu first) */
            PostMessageW(h, WM_KEYDOWN, VK_ESCAPE, 1 | (0x01 << 16));
            PostMessageW(h, WM_KEYUP, VK_ESCAPE, 1 | (0x01 << 16) | (3u << 30));
            PostMessageW(h, WM_KEYDOWN, VK_ESCAPE, 1 | (0x01 << 16));
            PostMessageW(h, WM_KEYUP, VK_ESCAPE, 1 | (0x01 << 16) | (3u << 30));
        } else if (loop_phase == 2) {   /* the host key tapped again */
            PostMessageW(h, WM_KEYDOWN, VK_CONTROL, 1 | (0x1D << 16) | (1 << 24));
            PostMessageW(h, WM_KEYUP, VK_CONTROL, 1 | (0x1D << 16) | (1 << 24) | (3u << 30));
        }
        SetTimer(h, 79, 1500, NULL);   /* still in the loop then: it did not work; leave it anyway */
        return 0;
    }
    if (m == WM_TIMER && w == 79) {
        KillTimer(h, 79);
        if (vmw.in_loop) { loop_forced++; EndMenu(); }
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
static void pump_wait(int ms)
{
    for (int i = 0; i < ms / 20; i++) { pump(); Sleep(20); }
    pump();
}
/* pump until cond holds, at most ms (a loaded machine is slower than 300 ms) */
#define PUMP_UNTIL(cond, ms) do { for (int pu_ = 0; pu_ < (ms) / 20 && !(cond); pu_++) { pump(); Sleep(20); } pump(); } while (0)
static void cmd(HWND h, int c) { SendMessageW(h, WM_COMMAND, VMW_ID(c), 0); pump(); }
static LPARAM kl(int sc, int ext, int up) { return 1 | (LPARAM)sc << 16 | (LPARAM)ext << 24 | (up ? (LPARAM)3 << 30 : 0); }
static void key(HWND h, int vk, int sc, int ext, int down)
{
    PostMessageW(h, down ? WM_KEYDOWN : WM_KEYUP, (WPARAM)vk, kl(sc, ext, !down));
    pump();
}
static void tap(HWND h) { key(h, VK_CONTROL, 0x1D, 1, 1); key(h, VK_CONTROL, 0x1D, 1, 0); }
static int csame(HWND h, const RECT *c0)
{
    RECT c;
    GetClientRect(h, &c);
    return c.right == c0->right && c.bottom == c0->bottom;
}
static int wheight(HWND h)
{
    RECT r;
    GetWindowRect(h, &r);
    return r.bottom - r.top;
}
static HWND make_window(int always)
{
    RECT wr = { 0, 0, 720, 400 };
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, always);
    HWND h = CreateWindowW(L"vmwintest", L"bootdemo - vslop", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 20, 20,
                           wr.right - wr.left, wr.bottom - wr.top, NULL, NULL, GetModuleHandleW(NULL), NULL);
    closewin_init(h, CLOSE_ASK, &cops);
    vmwin_init(h, &ops, always ? UI_MENU_ALWAYS : UI_MENU_AUTO);
    char t[200];
    UiTitle ut;
    memset(&ut, 0, sizeof ut);
    ut.name = "bootdemo";
    ut.menu_hint = vmwin_hint();
    ui_title(&ut, t, sizeof t);
    SetWindowTextA(h, t);
    pump();
    return h;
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

/* ---- Devices > USB devices */
/* In the helper (this program as "-usb-helper"): its question to the user,
 * answered by VMWT_CONFIRM ("yes"; anything else is No) and logged to
 * VMWT_ASKLOG as one line. */
static int usbh_test_confirm(const wchar_t *title, const wchar_t *text)
{
    wchar_t a[8] = L"", lp[MAX_PATH];
    GetEnvironmentVariableW(L"VMWT_CONFIRM", a, 8);
    if (GetEnvironmentVariableW(L"VMWT_ASKLOG", lp, MAX_PATH)) {
        static wchar_t w[1600];
        char u[3200];
        _snwprintf(w, 1599, L"ask %ls | %ls\n", title, text);
        w[1599] = 0;
        for (wchar_t *q = w; *q && q[1]; q++) if (*q == L'\n') *q = L'|';
        int k = WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof u, NULL, NULL);
        HANDLE f = CreateFileW(lp, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
        DWORD wr;
        if (f != INVALID_HANDLE_VALUE) { if (k > 1) WriteFile(f, u, (DWORD)(k - 1), &wr, NULL); CloseHandle(f); }
    }
    return !wcscmp(a, L"yes");
}
static wchar_t ask_log[MAX_PATH];
static char *read_ask_log(void)
{
    static char b[16384];
    b[0] = 0;
    HANDLE f = CreateFileW(ask_log, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return b;
    DWORD k = 0;
    if (ReadFile(f, b, sizeof b - 1, &k, NULL)) b[k] = 0;
    CloseHandle(f);
    return b;
}
static int count_of(const char *h, const char *n)
{
    int c = 0;
    for (const char *p = h; (p = strstr(p, n)); p += strlen(n)) c++;
    return c;
}
static wchar_t stub_log[MAX_PATH];
static char *read_stub_log(void)
{
    static char b[4096];
    b[0] = 0;
    HANDLE f = CreateFileW(stub_log, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return b;
    DWORD k = 0;
    if (ReadFile(f, b, sizeof b - 1, &k, NULL)) b[k] = 0;
    CloseHandle(f);
    return b;
}
/* the helper again, its stand-ins named in the environment it inherits */
static void helper_restart(const wchar_t *usbipd, const wchar_t *winget, const wchar_t *mode)
{
    usbh_stop();
    SetEnvironmentVariableW(L"VMWT_USBIPD", usbipd);
    SetEnvironmentVariableW(L"VMWT_WINGET", winget);
    SetEnvironmentVariableW(L"USBIPD_STUB", mode);
    CHECK(usbh_start(), "the USB helper starts");
}
/* the submenu as it opens: its items' texts (UTF-8, one per line) and states */
static int usb_open(HWND h, char *txt, size_t n, UINT *st, int max)
{
    HMENU u = vmw_usb_menus[0];
    SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)u, 0);
    int c = GetMenuItemCount(u), k = 0;
    size_t o = 0;
    txt[0] = 0;
    for (int i = 0; i < c && k < max; i++) {
        UINT id = GetMenuItemID(u, i);
        if (id == (UINT)-1 || !id) continue;   /* a separator */
        wchar_t w[300];
        char a[600];
        GetMenuStringW(u, (UINT)i, w, 300, MF_BYPOSITION);
        WideCharToMultiByte(CP_UTF8, 0, w, -1, a, sizeof a, NULL, NULL);
        st[k++] = GetMenuState(u, (UINT)i, MF_BYPOSITION);
        int wr = snprintf(txt + o, n - o, "%s\n", a);
        if (wr > 0 && (size_t)wr < n - o) o += (size_t)wr;
    }
    return k;
}
/* click item i of the submenu, wait for its work */
static void usb_click(HWND h, int i)
{
    int before = vmu.done;
    SendMessageW(h, WM_COMMAND, (WPARAM)(VMW_USB_ID0 + i), 0);
    PUMP_UNTIL(vmu.done != before || !vmu.busy, 20000);
    PUMP_UNTIL(vmu.done != before, 20000);
}
static MgrUsbHost d_scratch[MGR_USBIPD_DEVS];
static void usb_tests(const char *stub)
{
    wchar_t usbipd[MAX_PATH], winget[MAX_PATH], *sl;
    MultiByteToWideChar(CP_UTF8, 0, stub, -1, usbipd, MAX_PATH);
    wcscpy(winget, usbipd);
    if ((sl = wcsrchr(winget, L'\\'))) wcscpy(sl + 1, L"winget.exe");
    wcscpy(stub_log, usbipd);
    if ((sl = wcsrchr(stub_log, L'\\'))) wcscpy(sl + 1, L"usbipd-stub.log");
    DeleteFileW(stub_log);
    wcscpy(ask_log, usbipd);
    if ((sl = wcsrchr(ask_log, L'\\'))) wcscpy(sl + 1, L"helper-ask.log");
    DeleteFileW(ask_log);
    SetEnvironmentVariableW(L"VMWT_ASKLOG", ask_log);
    SetEnvironmentVariableW(L"VMWT_CONFIRM", L"yes");
    helper_restart(usbipd, winget, L"normal");
    HWND h = make_window(0);
    char txt[4000];
    UINT st[UIU_MAX];
    /* the stand-in's four devices: the stick (shared), the adapter (not shared), the keyboard (another client), one unplugged */
    int n = usb_open(h, txt, sizeof txt, st, UIU_MAX);
    CHECK(n == 3 && strstr(txt, "USB Mass Storage Device  [0781:5581, 1-4]\n") && strstr(txt, "[10c4:ea60, 1-7]  (share and attach)") &&
          strstr(txt, "USB Input Device  [046d:c52b, 2-1]  (in use by another VM or computer)") && !strstr(txt, "Old stick") &&
          !strchr(txt, 0x1b) && !(st[0] & (MF_GRAYED | MF_CHECKED)) && !(st[1] & MF_GRAYED) && (st[2] & MF_GRAYED),
          "USB menu: 3 plugged-in devices, the busy one greyed, names cleaned:\n%s", txt);
    if (shots) {   /* a picture: the menu as it drops from the window's top-left corner */
        RECT wr;
        GetWindowRect(h, &wr);
        InvalidateRect(h, NULL, TRUE);
        UpdateWindow(h);
        SetTimer(h, 80, 700, NULL);
        TrackPopupMenu(vmw_usb_menus[0], TPM_LEFTALIGN | TPM_TOPALIGN, wr.left + 20, wr.top + 40, 0, h, NULL);
        pump();
        CHECK(shot_menu_open == 2, "the USB devices menu opened (picture taken)");
    }
    usb_click(h, 0);
    CHECK(plugs == 1 && plug_attach && !strcmp(plug_busid, "1-4") && strstr(note_text, "attached 1-4") && !strchr(note_text, 0x1b) &&
          !strchr(note_text, 0x07), "USB menu: a click attaches 1-4, the note cleaned: %s", note_text);
    snprintf(usb_here_ids[0], sizeof usb_here_ids[0], "1-4");
    n = usb_open(h, txt, sizeof txt, st, UIU_MAX);
    CHECK(n == 3 && (st[0] & MF_CHECKED) && !(st[0] & MF_GRAYED), "USB menu: 1-4 ticked once attached here");
    usb_click(h, 0);
    CHECK(plugs == 2 && !plug_attach && !strcmp(plug_busid, "1-4") && strstr(note_text, "detached 1-4"), "USB menu: the ticked one detaches: %s", note_text);
    usb_here_ids[0][0] = 0;
    SendMessageW(h, WM_COMMAND, (WPARAM)(VMW_USB_ID0 + 2), 0);
    pump_wait(200);
    CHECK(plugs == 2 && !vmu.busy, "USB menu: the greyed device takes no click");
    /* share and attach: the helper asks (not this process), naming the device by its own usbipd state reading */
    usb_open(h, txt, sizeof txt, st, UIU_MAX);
    int asked = vmw.asked, b0 = boxes;
    SetEnvironmentVariableW(L"VMWT_CONFIRM", L"no");
    helper_restart(usbipd, winget, L"normal");
    usb_click(h, 1);
    CHECK(vmw.asked == asked && count_of(read_ask_log(), "ask vslop: share a USB device") == 1 &&
          strstr(read_ask_log(), "Silicon Labs CP210x USB to UART Bridge (COM3)?[2J|    10c4:ea60, bus ID 1-7") && !strchr(read_ask_log(), 0x1b) &&
          !strstr(read_stub_log(), "bind") && plugs == 2 && boxes == b0 && strstr(note_text, "1-7 was not shared (cancelled)"),
          "USB menu: share and attach is asked by the helper; No: nothing runs, no box: %s / %s", read_ask_log(), note_text);
    SetEnvironmentVariableW(L"VMWT_CONFIRM", L"yes");
    helper_restart(usbipd, winget, L"normal");
    usb_open(h, txt, sizeof txt, st, UIU_MAX);
    usb_click(h, 1);
    PUMP_UNTIL(strstr(read_stub_log(), "bind 1-7"), 5000);
    CHECK(count_of(read_ask_log(), "ask vslop: share") == 2 && strstr(read_stub_log(), "bind 1-7\r\n") && plugs == 3 && plug_attach &&
          !strcmp(plug_busid, "1-7") && strstr(note_text, "shared 1-7; attached 1-7"),
          "USB menu: Yes: usbipd bind --busid 1-7, then the attach: %s / %s", read_stub_log(), note_text);
    /* the helper refuses what it was not asked about: a bus ID not plugged in; one already shared needs no question */
    {
        char e[400];
        int a0 = count_of(read_ask_log(), "ask vslop:");
        CHECK(usbh_bind("9-9", e, sizeof e) == 0 && strstr(e, "no USB device with bus ID 9-9") && count_of(read_ask_log(), "ask vslop:") == a0,
              "helper: bind of a device it does not see refused, unasked: %s", e);
        CHECK(usbh_bind("1-4", e, sizeof e) == 1 && count_of(read_ask_log(), "ask vslop:") == a0 && count_of(read_stub_log(), "bind 1-4") == 0,
              "helper: an already shared device: ok, nothing asked or run");
        /* rate: 5 of bind/install/url a minute (the click's bind, 9-9 and 1-4 were three) */
        CHECK(usbh_simple("url", 5000, e, sizeof e) == 1 && usbh_bind("1-4", e, sizeof e) == 1, "helper: 4th and 5th request");
        CHECK(usbh_bind("1-4", e, sizeof e) == 0 && strstr(e, "too many requests") && usbh_simple("install", 5000, e, sizeof e) == 0 &&
              strstr(e, "too many") && count_of(read_ask_log(), "ask vslop:") == a0, "helper: the 6th and 7th refused unasked: %s", e);
        int ms = 0, nd = usbh_state(d_scratch, MGR_USBIPD_DEVS, &ms, e, sizeof e);
        CHECK(nd == 4, "helper: state is not limited (%d)", nd);
    }
    /* one pending at a time: requests sent while a bind was pending are refused unread, state still answered */
    helper_restart(usbipd, winget, L"normal");
    {
        static char r1[USBH_REPLY + 1];
        char r2[200], r3[200];
        int a0 = count_of(read_ask_log(), "ask vslop:");
        const char req[] = "bind 1-7\nbind 1-7\ninstall\nstate\n";
        DWORD k, t0 = GetTickCount();
        unsigned char len[4];
        uint32_t l;
        int ok = WriteFile(usbh.to, req, sizeof req - 1, &k, NULL) && k == sizeof req - 1;
        ok = ok && usbh_read(len, 4, t0, 10000) && (l = len[0] | len[1] << 8) < sizeof r2 && usbh_read(r2, l, t0, 10000);
        if (ok) r2[l] = 0;
        ok = ok && usbh_read(len, 4, t0, 10000) && (l = len[0] | len[1] << 8) < sizeof r3 && usbh_read(r3, l, t0, 10000);
        if (ok) r3[l] = 0;
        ok = ok && usbh_read(len, 4, t0, 10000) && (l = len[0] | len[1] << 8) < sizeof r3 && usbh_read(r3, l, t0, 10000);
        if (ok) r3[l] = 0;
        int ok3 = ok && !strncmp(r3, "err busy", 8);
        ok = ok && usbh_read(len, 4, t0, 10000) && (l = (uint32_t)(len[0] | len[1] << 8)) < sizeof r1 && usbh_read(r1, l, t0, 10000);
        if (ok) r1[l] = 0;
        CHECK(ok && !strcmp(r2, "ok") && ok3 && !strncmp(r1, "dev ", 4) && count_of(read_ask_log(), "ask vslop:") == a0 + 1,
              "helper: one bind asked; the bind and install waiting meanwhile refused, state answered: %s / %s / %.20s", r2, r3, r1);
    }
    /* while a click's work runs, the menu shows it and takes nothing else */
    vmu.busy = 1; snprintf(vmu.what, sizeof vmu.what, "attaching 9-9");
    n = usb_open(h, txt, sizeof txt, st, UIU_MAX);
    CHECK(n == 1 && strstr(txt, "Working: attaching 9-9") && (st[0] & MF_GRAYED), "USB menu while working: %s", txt);
    vmu.busy = 0;
    /* a failing bind: no attach, the reason in a message box */
    helper_restart(usbipd, winget, L"bindfail");
    usb_open(h, txt, sizeof txt, st, UIU_MAX);
    b0 = boxes;
    usb_click(h, 1);
    CHECK(plugs == 3 && boxes == b0 + 1 && strstr(note_text, "could not be shared") && strstr(note_text, "exit code 1"),
          "USB menu: a failed bind stops there, said: %s", note_text);
    /* a failing attach: the reason, cleaned, in a message box */
    helper_restart(usbipd, winget, L"normal");
    usb_open(h, txt, sizeof txt, st, UIU_MAX);
    plug_fail = 1;
    b0 = boxes;
    usb_click(h, 0);
    CHECK(boxes == b0 + 1 && strstr(note_text, "no USB/IP server answers") && !strchr(note_text, 0x1b) && !wcschr(box_text, 0x1b),
          "USB menu: a failed attach is shown cleaned: %s", note_text);
    plug_fail = 0;
    /* without usbipd-win: say so, install (winget's stand-in), manual install, check again */
    helper_restart(L"C:\\nonexistent\\usbipd.exe", winget, L"normal");
    n = usb_open(h, txt, sizeof txt, st, UIU_MAX);
    CHECK(n == 4 && strstr(txt, "usbipd-win is not installed") && (st[0] & MF_GRAYED) && strstr(txt, "Install usbipd-win...") &&
          strstr(txt, "Manual install (download page)...") && strstr(txt, "Check again"), "USB menu without usbipd-win:\n%s", txt);
    DeleteFileW(stub_log);
    SetEnvironmentVariableW(L"VMWT_CONFIRM", L"no");
    helper_restart(L"C:\\nonexistent\\usbipd.exe", winget, L"normal");
    usb_open(h, txt, sizeof txt, st, UIU_MAX);
    b0 = boxes;
    usb_click(h, 1);
    CHECK(!strstr(read_stub_log(), "winget") && boxes == b0 && strstr(note_text, "not installed (cancelled)") &&
          strstr(read_ask_log(), "ask vslop: install usbipd-win | Install usbipd-win?") &&
          strstr(read_ask_log(), "winget install --exact --id dorssel.usbipd-win"),
          "USB menu: Install is asked by the helper; No: winget not run: %s", note_text);
    SetEnvironmentVariableW(L"VMWT_CONFIRM", L"yes");
    helper_restart(L"C:\\nonexistent\\usbipd.exe", winget, L"normal");
    usb_open(h, txt, sizeof txt, st, UIU_MAX);
    usb_click(h, 1);
    PUMP_UNTIL(strstr(read_stub_log(), "winget"), 5000);
    CHECK(strstr(read_stub_log(), "winget install --exact --id dorssel.usbipd-win\r\n") && strstr(note_text, "being installed"),
          "USB menu: Install runs winget install --exact --id dorssel.usbipd-win: %s / %s", read_stub_log(), note_text);
    b0 = boxes;
    usb_click(h, 2);
    CHECK(boxes == b0 + 1 && wcsstr(box_text, L"" MGR_USBIPD_URL) && wcsstr(box_text, L".msi") && strstr(note_text, "download page is open"),
          "USB menu: Manual install opens the page and shows the steps: %ls", box_text);
    SendMessageW(h, WM_COMMAND, (WPARAM)(VMW_USB_ID0 + 3), 0);
    CHECK(strstr(note_text, "still not installed"), "USB menu: Check again without usbipd-win: %s", note_text);
    helper_restart(L"C:\\nonexistent\\usbipd.exe", L"C:\\nonexistent\\winget.exe", L"normal");
    usb_open(h, txt, sizeof txt, st, UIU_MAX);
    b0 = boxes;
    usb_click(h, 1);
    CHECK(boxes == b0 + 1 && strstr(note_text, "winget is not on this computer") && wcsstr(box_text, L"Manual install of usbipd-win"),
          "USB menu: Install without winget opens the download page: %s", note_text);
    helper_restart(usbipd, winget, L"normal");   /* "installed" now: Check again (still the last list's item 3) finds it, no restart of the window */
    SendMessageW(h, WM_COMMAND, (WPARAM)(VMW_USB_ID0 + 3), 0);
    CHECK(strstr(note_text, "usbipd-win is installed: 3 USB devices"), "USB menu: Check again after the install: %s", note_text);
    /* usbipd failing, the helper gone, no USB controller */
    helper_restart(usbipd, winget, L"garbage");
    n = usb_open(h, txt, sizeof txt, st, UIU_MAX);
    CHECK(n == 2 && strstr(txt, "Cannot list the USB devices: usbipd's answer is not the JSON") && strstr(txt, "Check again"), "USB menu, usbipd failing:\n%s", txt);
    usbh_stop();
    n = usb_open(h, txt, sizeof txt, st, UIU_MAX);
    CHECK(n == 2 && strstr(txt, "USB helper is not running"), "USB menu without the helper:\n%s", txt);
    st_usb = 0;
    n = usb_open(h, txt, sizeof txt, st, UIU_MAX);
    CHECK(n == 1 && strstr(txt, "no USB controller") && (st[0] & MF_GRAYED), "USB menu, no USB controller:\n%s", txt);
    st_usb = 1;
    /* the helper's replies are untrusted: malformed lines left out, names cleaned, IDs checked */
    {
        static MgrUsbHost d[8];
        int missing;
        char err[300];
        char r[] = "dev 1-4 0781 5581 1 0 Stick & Co \x1b[31mred\n"
                   "dev 1;x 0781 5581 1 0 bad bus ID\n"
                   "dev 1-5 zzzz 5581 1 0 bad VID\n"
                   "dev 1-6 0781\n"
                   "dev - 090c 1000 1 0 unplugged\n"
                   "dev 1-8 0781 5581 0 1 \n"
                   "garbage line\n";
        n = usbh_parse_state(r, d, 8, &missing, err, sizeof err);
        CHECK(n == 3 && !strcmp(d[0].busid, "1-4") && !strcmp(d[0].desc, "Stick & Co ?[31mred") && !d[1].busid[0] &&
              !strcmp(d[2].busid, "1-8") && d[2].attached && !d[2].shared && !d[2].desc[0], "the helper's reply parsed as untrusted: %d", n);
        char r2[] = "err \x1b]0;evil\x07 failed";
        CHECK(usbh_parse_state(r2, d, 8, &missing, err, sizeof err) < 0 && !missing && !strchr(err, 0x1b) && !strchr(err, 0x07), "err cleaned: %s", err);
        char r3[] = "missing";
        CHECK(usbh_parse_state(r3, d, 8, &missing, err, sizeof err) < 0 && missing, "missing");
    }
    DestroyWindow(h);
    pump();
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "-usb-helper")) {   /* as the USB helper, with this test's stand-ins */
        static wchar_t u[MAX_PATH], w[MAX_PATH];
        if (GetEnvironmentVariableW(L"VMWT_USBIPD", u, MAX_PATH)) usbipd_exe_override = u;
        if (GetEnvironmentVariableW(L"VMWT_WINGET", w, MAX_PATH)) usbipd_winget_override = w;
        usbipd_url_test = 1;
        usbipd_timeout_ms = 3000;
        return usbh_main();
    }
    shots = argc > 1 ? argv[1] : NULL;
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wp;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = L"vmwintest";
    RegisterClassW(&wc);
    hook = SetWindowsHookExW(WH_CBT, cbt, NULL, GetCurrentThreadId());
    vmw.msgbox = st_box;
    vmw.no_keystate = 1;
    HWND h = make_window(0);   /* -menu auto, the default */

    /* the menu bar, hidden: Machine, Input, Devices, View, Help and the host-key note */
    HMENU bar = vmw.bar;
    CHECK(!GetMenu(h) && vmwin_hint(), "-menu auto: no menu bar at start, the title's hint on");
    {
        char t[200];
        GetWindowTextA(h, t, sizeof t);
        CHECK(!strcmp(t, "bootdemo - vslop - Right Ctrl: menu"), "title: %s", t);
    }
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
    CHECK(!GetMenu(h), "the chords did not show the menu bar");
    int rel = ran[VMC_RELEASE_MOUSE];
    vmw.no_menuloop = 1;
    tap(h);
    CHECK(ran[VMC_RELEASE_MOUSE] == rel + 1 && GetMenu(h) == bar, "Right Ctrl alone releases the mouse and shows the bar");
    tap(h);
    CHECK(ran[VMC_RELEASE_MOUSE] == rel + 2 && !GetMenu(h), "tapped again: the bar hides");
    vmw.no_menuloop = 0;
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

    /* the picture of the window as it starts: no menu bar, the hint in the title */
    SetForegroundWindow(h);
    if (shots) {
        InvalidateRect(h, NULL, TRUE);
        UpdateWindow(h);
        pump_wait(300);
        save_bmp("vmwin_window", h, 0);
    }

    /* ---- the hidden bar (-menu auto): showing and hiding keep the picture's size */
    RECT c0, w0;
    GetClientRect(h, &c0);
    GetWindowRect(h, &w0);
    int h0 = wheight(h);
    vmw.no_menuloop = 1;   /* first without the menu's loop: what the tap does to the window */
    guest_keys = 0;
    tap(h);
    CHECK(GetMenu(h) == bar && vmw.tapped && !vmwin_hint(), "tap: the bar shows");
    CHECK(csame(h, &c0) && wheight(h) > h0, "tap: the client area kept its size (%ld x %ld), the window grew (%d -> %d)",
          (long)c0.right, (long)c0.bottom, h0, wheight(h));
    if (shots) { InvalidateRect(h, NULL, TRUE); UpdateWindow(h); pump_wait(300); save_bmp("vmwin_menu_tapped", h, 0); }
    tap(h);
    {
        RECT w1;
        GetWindowRect(h, &w1);
        CHECK(!GetMenu(h) && csame(h, &c0) && w1.top == w0.top && w1.bottom == w0.bottom && w1.left == w0.left,
              "tapped again: hidden, the window as it was");
    }
    tap(h);
    key(h, VK_ESCAPE, 0x01, 0, 1);
    CHECK(!GetMenu(h) && !vmw.tapped && csame(h, &c0), "Esc hides the bar");
    key(h, VK_ESCAPE, 0x01, 0, 0);
    CHECK(guest_keys == 0, "Esc did not reach the guest (%d)", guest_keys);
    key(h, VK_ESCAPE, 0x01, 0, 1);
    CHECK(guest_keys == 1 && last_guest_vk == VK_ESCAPE, "Esc with the bar hidden: the guest's");
    key(h, VK_ESCAPE, 0x01, 0, 0);
    tap(h);
    SendMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(100, 100));
    SendMessageW(h, WM_LBUTTONUP, 0, MAKELPARAM(100, 100));
    CHECK(!GetMenu(h) && csame(h, &c0), "a click into the picture hides the bar");
    /* a chord with the bar hidden: the command, no bar */
    int pz = ran[VMC_PAUSE];
    key(h, VK_CONTROL, 0x1D, 1, 1);
    key(h, 'P', 0x19, 0, 1);
    key(h, 'P', 0x19, 0, 0);
    key(h, VK_CONTROL, 0x1D, 1, 0);
    CHECK(ran[VMC_PAUSE] == pz + 1 && !GetMenu(h), "Right Ctrl+P: paused, no bar");
    /* a command from the tapped-open bar: the bar goes first */
    tap(h);
    cmd(h, VMC_SCREENSHOT);
    CHECK(!GetMenu(h) && csame(h, &c0) && ran[VMC_SCREENSHOT] == 2, "a command from the bar hides it");
    /* near the screen's bottom: the window moves up to show the bar, and back down */
    {
        MONITORINFO mi;
        memset(&mi, 0, sizeof mi);
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
        int low = mi.rcWork.bottom - h0;
        SetWindowPos(h, NULL, 20, low, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        pump();
        tap(h);
        RECT w1;
        GetWindowRect(h, &w1);
        CHECK(GetMenu(h) == bar && w1.bottom <= mi.rcWork.bottom && w1.top < low && csame(h, &c0),
              "at the bottom: moved up (%ld..%ld, work area to %ld)", (long)w1.top, (long)w1.bottom, (long)mi.rcWork.bottom);
        tap(h);
        GetWindowRect(h, &w1);
        CHECK(!GetMenu(h) && w1.top == low && csame(h, &c0), "and back down when hidden (%ld, %d)", (long)w1.top, low);
        SetWindowPos(h, NULL, w0.left, w0.top, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        pump();
    }
    vmw.no_menuloop = 0;

    /* with the menu's loop (SC_KEYMENU, as Alt in Explorer): the bar open for the keyboard; Esc leaves */
    SetForegroundWindow(h);
    loop_c0 = c0;
    loop_phase = 1;
    loop_seen = loop_forced = 0;
    SetTimer(h, 78, 500, NULL);
    int taps = vmw.taps;
    tap(h);
    PUMP_UNTIL(loop_seen && !vmw.in_loop && !GetMenu(h), 3000);
    CHECK(vmw.taps == taps + 1 && loop_seen == 1 && loop_bar && loop_in && loop_same_client,
          "tap: in the menu's loop with the bar, the client the same (seen %d, bar %d, loop %d, same %d)",
          loop_seen, loop_bar, loop_in, loop_same_client);
    CHECK(!loop_forced && !vmw.in_loop && !GetMenu(h) && csame(h, &c0), "Esc left the menu and the bar hid (forced %d)", loop_forced);
    /* the host key tapped again inside the menu leaves it */
    loop_phase = 2;
    loop_seen = loop_forced = 0;
    SetTimer(h, 78, 500, NULL);
    tap(h);
    PUMP_UNTIL(loop_seen && !vmw.in_loop && !GetMenu(h), 3000);
    CHECK(loop_seen == 1 && loop_bar && !loop_forced && !vmw.in_loop && !GetMenu(h) && csame(h, &c0),
          "a second tap in the menu left it (seen %d, forced %d)", loop_seen, loop_forced);
    CHECK(guest_keys == 1, "the guest saw none of the menu's keys (%d)", guest_keys);

    /* full screen: no menu bar, no frame; the tap opens the pop-up; and back */
    cmd(h, VMC_FULLSCREEN);
    CHECK(vmw.fullscreen && !GetMenu(h) && !(GetWindowLongPtrW(h, GWL_STYLE) & WS_CAPTION), "full screen");
    if (shots) { pump_wait(200); save_bmp("vmwin_fullscreen", h, 0); }
    loop_phase = 3;
    loop_seen = loop_forced = 0;
    GetClientRect(h, &loop_c0);
    SetTimer(h, 78, 500, NULL);
    taps = vmw.taps;
    tap(h);
    PUMP_UNTIL(loop_seen && !vmw.in_loop, 3000);
    CHECK(vmw.taps == taps + 1 && loop_seen == 1 && loop_in && !loop_bar && !GetMenu(h) && !vmw.in_loop,
          "full screen: the tap opens the pop-up, no bar (seen %d, loop %d)", loop_seen, loop_in);
    key(h, VK_CONTROL, 0x1D, 1, 1);
    key(h, 'F', 0x21, 0, 1);
    key(h, 'F', 0x21, 0, 0);
    key(h, VK_CONTROL, 0x1D, 1, 0);
    PUMP_UNTIL(!vmw.fullscreen && csame(h, &c0), 3000);
    CHECK(!vmw.fullscreen && !GetMenu(h) && (GetWindowLongPtrW(h, GWL_STYLE) & WS_CAPTION) && csame(h, &c0),
          "Right Ctrl+F: back, the bar hidden");
    DestroyWindow(h);
    pump();

    /* ---- -menu always: the bar from the start, a tap does not hide it */
    h = make_window(1);
    bar = vmw.bar;
    SetForegroundWindow(h);
    CHECK(GetMenu(h) == bar && !vmwin_hint(), "-menu always: the bar from the start, no hint");
    GetClientRect(h, &c0);
    CHECK(c0.right == 720 && c0.bottom == 400, "-menu always: the client 720x400 (%ld x %ld)", (long)c0.right, (long)c0.bottom);
    vmw.no_menuloop = 1;
    tap(h);
    CHECK(GetMenu(h) == bar && !vmw.tapped && csame(h, &c0), "-menu always: the tap keeps the bar");
    vmw.no_menuloop = 0;
    cmd(h, VMC_FULLSCREEN);
    CHECK(!GetMenu(h), "-menu always: no bar in full screen");
    cmd(h, VMC_FULLSCREEN);
    CHECK(GetMenu(h) == bar && csame(h, &c0), "-menu always: the bar back after full screen");
    /* pictures: the window with the bar, then with its Machine menu open */
    if (shots) {
        InvalidateRect(h, NULL, TRUE);
        UpdateWindow(h);
        pump_wait(300);
        save_bmp("vmwin_always", h, 0);
        SetTimer(h, 77, 700, NULL);
        RECT mr;   /* the Machine menu, dropped from its place on the bar */
        GetMenuItemRect(h, bar, 0, &mr);
        SendMessageW(h, WM_INITMENUPOPUP, (WPARAM)GetSubMenu(bar, 0), 0);
        TrackPopupMenu(GetSubMenu(bar, 0), TPM_LEFTALIGN | TPM_TOPALIGN, mr.left, mr.bottom, 0, h, NULL);
        pump();
        CHECK(shot_menu_open, "the Machine menu opened (picture taken)");
    }
    DestroyWindow(h);
    if (argc > 2) usb_tests(argv[2]);
    usbh_stop();
    printf("%s: VM window menus and host key%s under Wine: %d checks\n", fails ? "FAIL" : "PASS", argc > 2 ? ", USB devices menu" : "", checks);
    return fails != 0;
}
