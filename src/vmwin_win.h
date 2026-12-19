/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * vmwin_win.h - the Windows VM window's menu bar, host key and dialogs
 * (owner, 2026-12-19): Machine, Input, Devices, View and Help menus in
 * place of the hotkeys the title bar used to list; Reset and Power off
 * ask first; About says which build this is. The commands, the host key
 * (Right Ctrl) and the title are src/ui_vmwin.h, shared with the SDL
 * window. Included by vslop.c after close_win.h (its dialog helpers are
 * reused); vslop.c carries the commands out through VmwOps.
 *
 * Keys: vmwin_msg() takes every key message first. The host key and the
 * keys pressed with it are eaten and become WM_COMMAND (posted, so a
 * dialog does not open inside the key's message); every other key goes on
 * to the guest. Alt and F10 never open the menu (vslop.c does not pass
 * WM_SYSKEYDOWN/WM_SYSCHAR to DefWindowProc): Right Ctrl+Home does, and
 * the mouse does.
 *
 * Full screen (View, Right Ctrl+F): no frame, no menu bar, the monitor's
 * whole area; a note in the picture's top-left corner says how to leave
 * for the first 4 s.
 *
 * Window thread only. Tested under Wine: tests/test_vmwin_win.c (menu
 * routing, the host key, the confirm dialog's buttons, full screen).
 */
#ifndef VSLOP_VMWIN_WIN_H
#define VSLOP_VMWIN_WIN_H
#include "ui_vmwin.h"
#include "close_win.h"

#define VMW_ID0 0x2000
#define VMW_ID(cmd) (VMW_ID0 + (cmd))
#define VMW_ID_HOSTKEY (VMW_ID0 + 0xFF)   /* the right-aligned "Host key: Right Ctrl" note */
#define VMW_TIMER_HINT 3                    /* SetTimer id: the full-screen note goes away */
#define VMW_OK 201                          /* the confirm dialog's action button */

typedef struct {
    int paused, crashed, agent, kbd_fi, mouse_cap;
    int snapshot;            /* snapshots can be made (control port module, not crashed for load) */
    int recording;           /* a screen recording runs (host_record.h) */
} VmwState;

typedef struct {
    void (*cmd)(HWND, int cmd);    /* carry out a command (after any question) */
    void (*state)(VmwState *);     /* for the menus' checks and greyed items */
    const wchar_t *about;          /* About's text: version, build, features */
} VmwOps;

static struct {
    const VmwOps *ops;
    HMENU bar;
    int fullscreen;
    LONG_PTR style;
    WINDOWPLACEMENT wp;
    DWORD fs_since;
    UiHostKeyState hk;
    /* tests (tests/test_vmwin_win.c) */
    int test_click;              /* the confirm dialog's button to click as it opens; 0: the user picks */
    int no_taskdialog;
    int no_keystate;             /* posted key messages: GetKeyState does not know the host key */
    int (*msgbox)(HWND, const wchar_t *, const wchar_t *, UINT);
    int asked;                   /* questions asked */
} vmw;

static int vmw_msgbox_real(HWND h, const wchar_t *t, const wchar_t *c, UINT f) { return MessageBoxW(h, t, c, f); }

/* ---- the menus */
static void vmw_item(HMENU m, int cmd, const wchar_t *text)
{
    wchar_t t[160];
    const char *k = ui_hostkey_of(cmd);
    if (*k) _snwprintf(t, 159, L"%ls\t%hs", text, k);
    else _snwprintf(t, 159, L"%ls", text);
    t[159] = 0;
    AppendMenuW(m, MF_STRING, VMW_ID(cmd), t);
}

/* The five menus into PARENT: the menu bar, or a pop-up (Right Ctrl+Home) */
static void vmwin_build(HMENU parent, int bar)
{
    HMENU m = CreatePopupMenu();
    vmw_item(m, VMC_PAUSE, L"&Pause");
    vmw_item(m, VMC_RESET, L"&Reset...");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_POWER_BUTTON, L"Press the power &button (shut down)");
    vmw_item(m, VMC_POWEROFF, L"Power &off...");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_SNAP_SAVE, L"&Save snapshot");
    vmw_item(m, VMC_SNAP_LOAD, L"&Load snapshot...");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_CLOSE, L"&Close...");
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&Machine");

    m = CreatePopupMenu();
    vmw_item(m, VMC_CAD, L"Send Ctrl+Alt+&Del");
    vmw_item(m, VMC_PASTE, L"&Type the clipboard's text");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_KBD_US, L"Typing layout: &US");
    vmw_item(m, VMC_KBD_FI, L"Typing layout: &Finnish/Swedish");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_RELEASE_MOUSE, L"&Release the mouse");
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&Input");

    m = CreatePopupMenu();
    vmw_item(m, VMC_SEND_FILES, L"&Send files to the guest...");
    vmw_item(m, VMC_RECEIVED, L"Open &received files");
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&Devices");

    m = CreatePopupMenu();
    vmw_item(m, VMC_FULLSCREEN, L"&Full screen");
    vmw_item(m, VMC_FIT, L"Fit the &window to the guest screen");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_SCREENSHOT, L"Save a &screenshot");
    vmw_item(m, VMC_RECORD, L"Start &recording (screen and sound)");
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&View");

    m = CreatePopupMenu();
    vmw_item(m, VMC_SHORTCUTS, L"&Keyboard shortcuts...");
    vmw_item(m, VMC_WEBSITE, L"Project &website");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_ABOUT, L"&About vslop...");
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&Help");

    if (bar) AppendMenuW(parent, MF_STRING | MF_GRAYED | MF_RIGHTJUSTIFY, VMW_ID_HOSTKEY, L"Host key: " UI_HOSTKEY_NAME);
}

/* Checks and greyed items, from the machine's state (WM_INITMENUPOPUP) */
static void vmwin_update(HMENU m)
{
    VmwState s;
    memset(&s, 0, sizeof s);
    if (vmw.ops && vmw.ops->state) vmw.ops->state(&s);
#define VMW_EN(c, on) EnableMenuItem(m, VMW_ID(c), MF_BYCOMMAND | ((on) ? MF_ENABLED : MF_GRAYED))
#define VMW_CK(c, on) CheckMenuItem(m, VMW_ID(c), MF_BYCOMMAND | ((on) ? MF_CHECKED : MF_UNCHECKED))
    VMW_CK(VMC_PAUSE, s.paused && !s.crashed);
    VMW_EN(VMC_PAUSE, !s.crashed);
    VMW_EN(VMC_POWER_BUTTON, !s.crashed && !s.paused);
    VMW_EN(VMC_SNAP_SAVE, s.snapshot);
    VMW_EN(VMC_SNAP_LOAD, s.snapshot && !s.crashed);
    VMW_EN(VMC_SEND_FILES, s.agent);
    VMW_EN(VMC_RECEIVED, s.agent);
    VMW_EN(VMC_RELEASE_MOUSE, s.mouse_cap);
    {
        wchar_t t[160];
        const char *k = ui_hostkey_of(VMC_RECORD);
        _snwprintf(t, 159, L"%ls%ls%hs", s.recording ? L"Stop &recording" : L"Start &recording (screen and sound)", *k ? L"\t" : L"", k);
        t[159] = 0;
        ModifyMenuW(m, VMW_ID(VMC_RECORD), MF_BYCOMMAND | MF_STRING, VMW_ID(VMC_RECORD), t);
    }
    CheckMenuRadioItem(m, VMW_ID(VMC_KBD_US), VMW_ID(VMC_KBD_FI), VMW_ID(s.kbd_fi ? VMC_KBD_FI : VMC_KBD_US),
                       MF_BYCOMMAND);
    VMW_CK(VMC_FULLSCREEN, vmw.fullscreen);
#undef VMW_EN
#undef VMW_CK
}

static void vmwin_init(HWND h, const VmwOps *ops)
{
    vmw.ops = ops;
    if (!vmw.msgbox) vmw.msgbox = vmw_msgbox_real;
    ui_hostkey_reset(&vmw.hk);
    vmw.bar = CreateMenu();
    if (!vmw.bar) return;
    vmwin_build(vmw.bar, 1);
    SetMenu(h, vmw.bar);
}

/* ---- asking first
 * A task dialog (comctl32 6) with the action's button and Cancel, Cancel
 * the default (Enter and Esc both keep the machine running); else
 * close_win.h's own dialog; else a message box (No the default). */
static HRESULT CALLBACK vmw_td_cb(HWND d, UINT n, WPARAM w, LPARAM l, LONG_PTR ref)
{
    (void)w; (void)ref;
    if (n == TDN_CREATED && vmw.test_click) PostMessageW(d, TDM_CLICK_BUTTON, (WPARAM)vmw.test_click, 0);
    if (n == TDN_HYPERLINK_CLICKED && l) {   /* About's link */
        HWND owner = GetParent(d);
        if (vmw.ops && vmw.ops->cmd) vmw.ops->cmd(owner ? owner : d, VMC_WEBSITE);
    }
    return S_OK;
}

/* 1: the user chose BUTTON (L"&Reset"); 0: Cancel */
static int vmwin_ask(HWND h, const wchar_t *head, const wchar_t *text, const wchar_t *button)
{
    vmw.asked++;
    HMODULE cc = vmw.no_taskdialog ? NULL : LoadLibraryW(L"comctl32.dll");
    closewin_tdi_fn tdi = cc ? (closewin_tdi_fn)(void (*)(void))GetProcAddress(cc, "TaskDialogIndirect") : NULL;
    HRESULT r = E_FAIL;
    int pressed = 0;
    if (tdi) {
        TASKDIALOG_BUTTON b[1] = { { VMW_OK, button } };
        TASKDIALOGCONFIG c;
        memset(&c, 0, sizeof c);
        c.cbSize = sizeof c;
        c.hwndParent = h;
        c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
        c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
        c.pszWindowTitle = L"vslop";
        c.pszMainIcon = TD_WARNING_ICON;
        c.pszMainInstruction = head;
        c.pszContent = text;
        c.cButtons = 1;
        c.pButtons = b;
        c.nDefaultButton = IDCANCEL;
        c.pfCallback = vmw_td_cb;
        r = tdi(&c, &pressed, NULL, NULL);
    }
    if (cc) FreeLibrary(cc);
    if (!tdi || FAILED(r)) {
        CloseChoice ch[1] = { { VMW_OK, button, NULL } };
        pressed = closewin_choose(h, head, text, ch, 1, IDCANCEL, NULL);
        if (pressed < 0) {
            wchar_t t[800];
            _snwprintf(t, 799, L"%ls\n\n%ls", head, text);
            t[799] = 0;
            pressed = vmw.msgbox(h, t, L"vslop", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES ? VMW_OK : IDCANCEL;
        }
    }
    return pressed == VMW_OK;
}

static int vmwin_confirm(HWND h, int cmd)
{
    VmwState s;
    memset(&s, 0, sizeof s);
    if (vmw.ops && vmw.ops->state) vmw.ops->state(&s);
    if (cmd == VMC_RESET)
        return s.crashed ? vmwin_ask(h, L"Reset the crashed virtual machine?",
                                     L"It starts again from its firmware, like a PC's reset button.", L"&Reset")
                         : vmwin_ask(h, L"Reset the virtual machine?",
                                     L"Unsaved work in the guest is lost: this is a PC's reset button.", L"&Reset");
    if (cmd == VMC_POWEROFF)
        return vmwin_ask(h, L"Turn the virtual machine off now?",
                         L"Like pulling the plug: anything the guest has not saved is lost. To let the guest shut "
                         L"itself down, use Machine > Press the power button.", L"&Turn off");
    return 1;
}

/* ---- Help */
static void vmwin_shortcuts(HWND h)
{
    wchar_t t[2400];
    int o = _snwprintf(t, 2399, L"Hold the host key, %hs, and press:\n\n", UI_HOSTKEY_NAME);
    for (int i = 0; i < UI_HOSTKEY_N && o > 0 && o < 2300; i++) {
        int k = _snwprintf(t + o, (size_t)(2399 - o), L"    %hs+%hs\t%hs\n", UI_HOSTKEY_NAME, ui_hostkey_keys[i].name,
                           ui_hostkey_keys[i].what);
        if (k > 0) o += k;
    }
    if (o > 0 && o < 2300)
        _snwprintf(t + o, (size_t)(2399 - o),
                   L"\n%hs alone: release the mouse.\n\nEvery other key goes to the guest: F11, F12, Alt, Alt+F4, "
                   L"Ctrl+Shift+V and the like. Alt and F10 do not open this window's menu; %hs+Home does.\n"
                   L"Click the picture to capture the mouse (not needed once the guest has a USB or virtio tablet).",
                   UI_HOSTKEY_NAME, UI_HOSTKEY_NAME);
    t[2399] = 0;
    vmw.msgbox(h, t, L"vslop: keyboard shortcuts", MB_OK | MB_ICONINFORMATION);
}

static void vmwin_about(HWND h)
{
    const wchar_t *about = vmw.ops && vmw.ops->about ? vmw.ops->about : L"vslop";
    HMODULE cc = vmw.no_taskdialog ? NULL : LoadLibraryW(L"comctl32.dll");
    closewin_tdi_fn tdi = cc ? (closewin_tdi_fn)(void (*)(void))GetProcAddress(cc, "TaskDialogIndirect") : NULL;
    HRESULT r = E_FAIL;
    if (tdi) {
        wchar_t text[1600];
        _snwprintf(text, 1599, L"%ls\n\n<a href=\"" UI_PROJECT_URL "\">" UI_PROJECT_URL "</a>", about);
        text[1599] = 0;
        TASKDIALOGCONFIG c;
        memset(&c, 0, sizeof c);
        c.cbSize = sizeof c;
        c.hwndParent = h;
        c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_ENABLE_HYPERLINKS;
        c.dwCommonButtons = TDCBF_OK_BUTTON;
        c.pszWindowTitle = L"About vslop";
        c.pszMainIcon = TD_INFORMATION_ICON;
        c.pszMainInstruction = L"VirtualSlop (vslop)";
        c.pszContent = text;
        c.pfCallback = vmw_td_cb;
        r = tdi(&c, NULL, NULL, NULL);
    }
    if (cc) FreeLibrary(cc);
    if (!tdi || FAILED(r)) {
        wchar_t text[1600];
        _snwprintf(text, 1599, L"VirtualSlop (vslop)\n\n%ls\n\n" UI_PROJECT_URL, about);
        text[1599] = 0;
        vmw.msgbox(h, text, L"About vslop", MB_OK | MB_ICONINFORMATION);
    }
}

/* ---- full screen */
static void vmwin_fullscreen(HWND h, int on)
{
    if (!on == !vmw.fullscreen) return;
    if (on) {
        MONITORINFO mi;
        memset(&mi, 0, sizeof mi);
        mi.cbSize = sizeof mi;
        vmw.wp.length = sizeof vmw.wp;
        if (!GetWindowPlacement(h, &vmw.wp) ||
            !GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) return;
        vmw.style = GetWindowLongPtrW(h, GWL_STYLE);
        vmw.fullscreen = 1;
        SetMenu(h, NULL);
        SetWindowLongPtrW(h, GWL_STYLE, (vmw.style & ~(LONG_PTR)WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        vmw.fs_since = GetTickCount();
        SetTimer(h, VMW_TIMER_HINT, 4000, NULL);
    } else {
        vmw.fullscreen = 0;
        SetWindowLongPtrW(h, GWL_STYLE, vmw.style);
        SetMenu(h, vmw.bar);
        SetWindowPlacement(h, &vmw.wp);
        SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    InvalidateRect(h, NULL, FALSE);
}

/* From WM_PAINT, after the picture: the full-screen note while it lasts */
static void vmwin_paint(HDC dc)
{
    if (!vmw.fullscreen || GetTickCount() - vmw.fs_since >= 4000) return;
    static const wchar_t t[] = L" Full screen: " UI_HOSTKEY_NAME L"+F leaves, " UI_HOSTKEY_NAME L"+Home shows the menu ";
    SetBkMode(dc, OPAQUE);
    SetBkColor(dc, RGB(255, 255, 225));
    SetTextColor(dc, RGB(0, 0, 0));
    HGDIOBJ old = SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
    TextOutW(dc, 8, 8, t, (int)(sizeof t / sizeof t[0]) - 1);
    SelectObject(dc, old);
}

/* ---- the menu as a pop-up (Right Ctrl+Home; the only way in full screen) */
static void vmwin_popup(HWND h)
{
    HMENU m = CreatePopupMenu();
    if (!m) return;
    vmwin_build(m, 0);
    vmwin_update(m);
    POINT p = { 8, 8 };
    ClientToScreen(h, &p);
    int id = TrackPopupMenu(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, p.x, p.y, 0, h, NULL);
    DestroyMenu(m);
    if (id) PostMessageW(h, WM_COMMAND, (WPARAM)id, 0);
}

/* ---- WM_COMMAND: one command; 1 = it was one of ours */
static int vmwin_command(HWND h, int id)
{
    int cmd = id - VMW_ID0;
    if (cmd <= VMC_NONE || cmd >= VMC_COUNT) return 0;
    if (ui_cmd_asks(cmd) && !vmwin_confirm(h, cmd)) return 1;
    switch (cmd) {
    case VMC_FULLSCREEN: vmwin_fullscreen(h, !vmw.fullscreen); break;
    case VMC_SHORTCUTS: vmwin_shortcuts(h); break;
    case VMC_ABOUT: vmwin_about(h); break;
    case VMC_MENU:
        if (vmw.ops && vmw.ops->cmd) vmw.ops->cmd(h, VMC_RELEASE_MOUSE);
        vmwin_popup(h);
        break;
    case VMC_CLOSE: PostMessageW(h, WM_SYSCOMMAND, SC_CLOSE, 0); break;   /* as the X: close_win.h asks */
    default: if (vmw.ops && vmw.ops->cmd) vmw.ops->cmd(h, cmd); break;
    }
    return 1;
}

/* ---- the host key: 1 = the key is ours (not the guest's) */
static int vmwin_key(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m != WM_KEYDOWN && m != WM_SYSKEYDOWN && m != WM_KEYUP && m != WM_SYSKEYUP) return 0;
    int down = m == WM_KEYDOWN || m == WM_SYSKEYDOWN, ext = (int)((l >> 24) & 1);
    int host = (w == VK_CONTROL && ext) || w == VK_RCONTROL;
    /* a dialog or menu took the host key's key-up: it is not held any more */
    if (vmw.hk.down && !host && !vmw.no_keystate && !(GetKeyState(VK_RCONTROL) & 0x8000)) vmw.hk.down = 0;
    int key = UIK_OTHER;
    if ((w >= 'A' && w <= 'Z') || (w >= '0' && w <= '9')) key = (int)w;
    else if (w == VK_DELETE) key = UIK_DEL;
    else if (w == VK_HOME) key = UIK_HOME;
    int id = (int)((l >> 16) & 0xFF) | ext << 8;
    int r = ui_hostkey(&vmw.hk, host, key, id, down, down && ((l >> 30) & 1));
    if (r == UI_HK_PASS) return 0;
    if (r == VMC_RELEASE_MOUSE) { if (vmw.ops && vmw.ops->cmd) vmw.ops->cmd(h, VMC_RELEASE_MOUSE); }
    else if (r > 0) PostMessageW(h, WM_COMMAND, (WPARAM)VMW_ID(r), 0);
    return 1;
}

/* From the window procedure, first (after close_win.h's): 1 = handled
 * (*res is the result) */
static int vmwin_msg(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *res)
{
    *res = 0;
    if (vmwin_key(h, m, w, l)) return 1;
    switch (m) {
    case WM_COMMAND:
        if (HIWORD(w) == 0 || HIWORD(w) == 1) return vmwin_command(h, LOWORD(w));
        return 0;
    case WM_INITMENUPOPUP: vmwin_update((HMENU)w); return 1;
    case WM_TIMER:
        if (w != VMW_TIMER_HINT) return 0;
        KillTimer(h, VMW_TIMER_HINT);
        InvalidateRect(h, NULL, FALSE);
        return 1;
    case WM_KILLFOCUS: ui_hostkey_reset(&vmw.hk); return 0;   /* and on to the window's own */
    }
    return 0;
}

#endif /* VSLOP_VMWIN_WIN_H */
