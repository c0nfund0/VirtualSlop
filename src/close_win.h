/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * close_win.h - the Windows window's close button (X): a dialog that asks
 * what to do (src/ui_close.h has the choices and -close), and, for "Keep
 * running in the background", the notification-area (tray) icon that
 * brings the window back.
 *
 *   The dialog: TaskDialogIndirect with command links (comctl32 6, which
 *   vslop.manifest asks for; looked up at run time), or, if that is
 *   missing or fails (the reason goes to stderr), vslop's own dialog with
 *   buttons named after the actions: Keep running in background, Shut
 *   down guest, Turn off now, Cancel.
 *
 *   Background: the window is hidden, not destroyed - the message loop,
 *   the timers and everything that finds the window (vslop-manager's Stop
 *   sends it WM_CLOSE) keep working. An icon goes into the notification
 *   area: a click shows the window again, its menu has Show window, Shut
 *   down the guest, Turn off now. If vslop owns its console alone (started
 *   from Explorer), the console hides with the window, so it is not closed
 *   by mistake: closing it would end vslop and the VM with it. If the icon
 *   cannot be added (no Explorer) and no viewer can attach (-attach), the
 *   window stays: there would be no way back to the screen.
 *
 * Only the user's X (WM_SYSCOMMAND SC_CLOSE: the button, the title bar's
 * menu, the taskbar's "Close window") comes here. Alt+F4 goes to the guest
 * (vslop.c), and a WM_CLOSE sent by another program turns the VM off as it
 * always did (DefWindowProc -> WM_DESTROY).
 *
 * Window thread only, except closewin_end() (any thread, at exit).
 * Tested under Wine: tests/test_close_win.c (the dialog's buttons, hide,
 * show, the icon's commands, a plain WM_CLOSE).
 */
#ifndef VSLOP_CLOSE_WIN_H
#define VSLOP_CLOSE_WIN_H
#include <windows.h>
#if defined(__MINGW32__) && (!defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600)
/* MinGW declares the task dialog only for Vista and later; vslop.c is
 * built for an older default. The function itself is looked up at run time. */
#pragma push_macro("_WIN32_WINNT")
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#include <commctrl.h>
#pragma pop_macro("_WIN32_WINNT")
#else
#include <commctrl.h>
#endif
#include <shellapi.h>
#include <stdio.h>
#include <wchar.h>
#include "ui_close.h"

typedef struct {
    void (*power_button)(void);   /* press the guest's ACPI power button */
    void (*hiding)(HWND);         /* the window is about to hide: let go of the mouse */
    int (*can_view)(void);        /* 1: a viewer can show the screen without the icon (-attach) */
    int (*can_save)(void);        /* 1: Save state is offered (NULL: never) */
    void (*savestate)(HWND);      /* save the state and switch off (says why not, if it cannot) */
} CloseOps;

#define CW_TRAY_MSG   (WM_APP + 40)
#define CW_BACKGROUND 101          /* the dialog's buttons */
#define CW_SHUTDOWN   102
#define CW_POWEROFF   103
#define CW_SAVESTATE  104
enum { CW_CMD_SHOW = 1, CW_CMD_SHUTDOWN, CW_CMD_POWEROFF };   /* the icon's menu */

static int closewin_msgbox_real(HWND h, const wchar_t *text, UINT flags) { return MessageBoxW(h, text, L"vslop", flags); }

static struct {
    int policy;
    const CloseOps *ops;
    HWND hwnd;
    int hidden, tray, told, con_hidden;
    int shut;                     /* the power button was pressed from here ... */
    DWORD shut_ms;                /* ... at this GetTickCount() */
    UINT taskbar_created;
    /* tests (tests/test_close_win.c) */
    int test_click;               /* the dialog's button to click as it opens; 0: the user picks */
    int no_taskdialog;            /* pretend comctl32 6 is missing */
    int no_tray;                  /* pretend there is no notification area */
    int (*msgbox)(HWND, const wchar_t *, UINT);
} cw;

static void closewin_init(HWND h, int policy, const CloseOps *ops)
{
    cw.hwnd = h;
    cw.policy = policy;
    cw.ops = ops;
    if (!cw.msgbox) cw.msgbox = closewin_msgbox_real;
    cw.taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");   /* Explorer restarted: the icon again */
}

/* For the title bar: what is going on, or "" */
static const char *closewin_title_note(void)
{
    return cw.shut ? " - shutting down (power button pressed)" : "";
}

/* ---- the icon */
static int closewin_tray(HWND h, DWORD op)
{
    NOTIFYICONDATAW nd;
    memset(&nd, 0, sizeof nd);
    nd.cbSize = sizeof nd;
    nd.hWnd = h;
    nd.uID = 1;
    if (op == NIM_DELETE) return Shell_NotifyIconW(NIM_DELETE, &nd) != 0;
    nd.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nd.uCallbackMessage = CW_TRAY_MSG;
    nd.hIcon = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);   /* src/vslop.ico */
    if (!nd.hIcon) nd.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    _snwprintf(nd.szTip, 127, L"vslop: the VM runs in the background. Click: show the window");
    if (!cw.told) {   /* once: say where the window went */
        nd.uFlags |= NIF_INFO;
        nd.dwInfoFlags = NIIF_INFO;
        _snwprintf(nd.szInfoTitle, 63, L"vslop keeps running");
        _snwprintf(nd.szInfo, 255, L"The VM runs on without its window. Click this icon to show the window again; "
                   L"right-click it to shut the guest down.");
    }
    if (!Shell_NotifyIconW(op, &nd)) return 0;
    cw.told = 1;
    return 1;
}

/* The console, when vslop is its only process (started from Explorer): it
 * hides and comes back with the window. A shared console (cmd) stays. */
static void closewin_console(int show)
{
    HWND c = GetConsoleWindow();
    if (!c) return;
    if (!show) {
        DWORD list[2];
        if (GetConsoleProcessList(list, 2) != 1) return;
        ShowWindow(c, SW_HIDE);
        cw.con_hidden = 1;
    } else if (cw.con_hidden) {
        ShowWindow(c, SW_SHOWNOACTIVATE);
        cw.con_hidden = 0;
    }
}

static void closewin_show(HWND h)
{
    if (!cw.hidden) { SetForegroundWindow(h); return; }
    cw.hidden = 0;
    closewin_console(1);
    ShowWindow(h, SW_SHOW);
    SetForegroundWindow(h);
    if (cw.tray) { closewin_tray(h, NIM_DELETE); cw.tray = 0; }
}

static int closewin_hide(HWND h)
{
    if (cw.hidden) return 1;
    cw.tray = cw.no_tray ? 0 : closewin_tray(h, NIM_ADD);
    if (!cw.tray && !(cw.ops && cw.ops->can_view && cw.ops->can_view())) {
        cw.msgbox(h, L"vslop could not put its icon into the notification area, so the window could not be shown "
                     L"again: it stays open.\n\nThe VM keeps running either way.", MB_OK | MB_ICONWARNING);
        return 0;
    }
    if (cw.ops && cw.ops->hiding) cw.ops->hiding(h);
    cw.hidden = 1;
    ShowWindow(h, SW_HIDE);
    closewin_console(0);
    fprintf(stderr, "vslop: the window is closed; the VM keeps running%s\n",
            cw.tray ? " (its notification-area icon shows the window again)" : " (a viewer can attach: -attach)");
    return 1;
}

static void closewin_shutdown(HWND h)
{
    if (cw.ops && cw.ops->power_button) cw.ops->power_button();
    cw.shut = 1;
    cw.shut_ms = GetTickCount();
    fprintf(stderr, "vslop: power button pressed; vslop exits when the guest switches off\n");
    (void)h;
}

/* Carry out one choice */
static void closewin_do(HWND h, int action)
{
    switch (action) {
    case CLOSE_BACKGROUND: closewin_hide(h); break;
    case CLOSE_SHUTDOWN: closewin_shutdown(h); break;
    case CLOSE_SAVESTATE: if (cw.ops && cw.ops->savestate) cw.ops->savestate(h); break;
    case CLOSE_POWEROFF:
        if (cw.tray) { closewin_tray(h, NIM_DELETE); cw.tray = 0; }
        DestroyWindow(h);   /* WM_DESTROY: vslop ends, as a close always did */
        break;
    default: break;
    }
}

/* ---- the dialog
 * Two ways, the same three choices and Cancel:
 *   - TaskDialogIndirect with command links (comctl32 6: only when the
 *     manifest is in effect - it must be resource ID 1, src/vslop.rc);
 *   - else a dialog of our own, built in memory (closewin_choose()): a
 *     button named after each action with a line saying what it does.
 *     Needs nothing but user32.
 * Enter: Keep running in background; Esc: Cancel. */
typedef HRESULT (WINAPI *closewin_tdi_fn)(const TASKDIALOGCONFIG *, int *, int *, BOOL *);
typedef struct { DWORD cbSize, dwMajorVersion, dwMinorVersion, dwBuildNumber, dwPlatformID; } closewin_dllver;
typedef HRESULT (CALLBACK *closewin_dllver_fn)(closewin_dllver *);

static HRESULT CALLBACK closewin_td_cb(HWND d, UINT n, WPARAM w, LPARAM l, LONG_PTR ref)
{
    (void)w; (void)l; (void)ref;
    if (n == TDN_CREATED && cw.test_click) PostMessageW(d, TDM_CLICK_BUTTON, (WPARAM)cw.test_click, 0);
    return S_OK;
}

/* Why there was no task dialog, once on the console: comctl32's version
 * says whether the manifest was in effect (5.x: it was not). */
static void closewin_td_note(HMODULE cc, int found, HRESULT r)
{
    static int said;
    if (said++) return;
    closewin_dllver v;
    memset(&v, 0, sizeof v);
    v.cbSize = sizeof v;
    closewin_dllver_fn gv = cc ? (closewin_dllver_fn)(void (*)(void))GetProcAddress(cc, "DllGetVersion") : NULL;
    if (!gv || FAILED(gv(&v))) v.dwMajorVersion = v.dwMinorVersion = 0;
    if (!cc)
        fprintf(stderr, "vslop: close dialog: comctl32.dll did not load (error %lu); using vslop's own dialog\n",
                (unsigned long)GetLastError());
    else if (!found)
        fprintf(stderr, "vslop: close dialog: comctl32 %lu.%lu has no TaskDialogIndirect (the manifest's common "
                "controls 6 not in effect?); using vslop's own dialog\n",
                (unsigned long)v.dwMajorVersion, (unsigned long)v.dwMinorVersion);
    else
        fprintf(stderr, "vslop: close dialog: TaskDialogIndirect failed, HRESULT 0x%08lx (comctl32 %lu.%lu); "
                "using vslop's own dialog\n", (unsigned long)r, (unsigned long)v.dwMajorVersion,
                (unsigned long)v.dwMinorVersion);
}

/* A dialog template (DLGTEMPLATEEX) written into a WORD buffer */
typedef struct { WORD *b; int n, cap, items, bad; } closewin_tpl;
static void cwt_w(closewin_tpl *t, WORD w) { if (t->n < t->cap) t->b[t->n++] = w; else t->bad = 1; }
static void cwt_d(closewin_tpl *t, DWORD d) { cwt_w(t, LOWORD(d)); cwt_w(t, HIWORD(d)); }
static void cwt_s(closewin_tpl *t, const wchar_t *s) { do cwt_w(t, (WORD)*s); while (*s++); }
static void cwt_item(closewin_tpl *t, WORD cls, DWORD style, int x, int y, int cx, int cy, int id, const wchar_t *text)
{
    if (t->n & 1) cwt_w(t, 0);   /* DWORD aligned */
    cwt_d(t, 0);                 /* helpID */
    cwt_d(t, 0);                 /* exStyle */
    cwt_d(t, style | WS_CHILD | WS_VISIBLE);
    cwt_w(t, (WORD)x); cwt_w(t, (WORD)y); cwt_w(t, (WORD)cx); cwt_w(t, (WORD)cy);
    cwt_d(t, (DWORD)id);
    cwt_w(t, 0xFFFF); cwt_w(t, cls);   /* 0x80 button, 0x82 static */
    cwt_s(t, text);
    cwt_w(t, 0);                 /* no creation data */
    t->items++;
}

typedef struct { int id; const wchar_t *label, *note; } CloseChoice;
static int closewin_choose_def;

static INT_PTR CALLBACK closewin_dlg_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    (void)l;
    if (m == WM_INITDIALOG) {
        SendMessageW(d, DM_SETDEFID, (WPARAM)closewin_choose_def, 0);
        SetFocus(GetDlgItem(d, closewin_choose_def));
        return FALSE;   /* focus set here */
    }
    if (m == WM_COMMAND && HIWORD(w) == BN_CLICKED && LOWORD(w)) { EndDialog(d, LOWORD(w)); return TRUE; }
    if (m == WM_CLOSE) { EndDialog(d, IDCANCEL); return TRUE; }
    return FALSE;
}

/* Ask with vslop's own dialog (title "vslop"): HEAD, TEXT, one row per
 * choice (a button with the action's name, a note beside it), FOOT, and
 * Cancel. DEF: the button Enter presses. The chosen id, IDCANCEL, or -1
 * if the dialog could not be made. */
static int closewin_choose(HWND h, const wchar_t *head, const wchar_t *text, const CloseChoice *c, int n, int def,
                           const wchar_t *foot)
{
    static WORD buf[4096];
    closewin_tpl t = { buf, 0, 4096, 0, 0 };
    const int W = 300, row = 30, top = 40;
    int bottom = top + n * row + (foot ? 4 : 0);
    int H = bottom + 24;
    cwt_w(&t, 1); cwt_w(&t, 0xFFFF);   /* DLGTEMPLATEEX */
    cwt_d(&t, 0); cwt_d(&t, 0);         /* helpID, exStyle */
    cwt_d(&t, DS_SHELLFONT | DS_MODALFRAME | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU);
    int count_at = t.n;
    cwt_w(&t, 0);                       /* the item count, below */
    cwt_w(&t, 0); cwt_w(&t, 0); cwt_w(&t, (WORD)W); cwt_w(&t, (WORD)H);
    cwt_w(&t, 0); cwt_w(&t, 0);         /* no menu, the dialog class */
    cwt_s(&t, L"vslop");
    cwt_w(&t, 9); cwt_w(&t, FW_NORMAL); cwt_w(&t, 0x0100);   /* 9 pt, not italic, DEFAULT_CHARSET */
    cwt_s(&t, L"MS Shell Dlg");
    /* tab order: the choices first (the first button gets the focus), Cancel last */
    for (int i = 0; i < n; i++) {
        int y = top + i * row;
        cwt_item(&t, 0x80, WS_TABSTOP | (c[i].id == def ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON), 7, y, 112, 14, c[i].id,
                 c[i].label);
        if (c[i].note) cwt_item(&t, 0x82, SS_LEFT | SS_NOPREFIX, 126, y + 1, W - 133, row - 4, -1, c[i].note);
    }
    cwt_item(&t, 0x80, WS_TABSTOP | (def == IDCANCEL ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON), W - 57, H - 20, 50, 14,
             IDCANCEL, L"Cancel");
    cwt_item(&t, 0x82, SS_LEFT | SS_NOPREFIX, 7, 7, W - 14, 10, -1, head);
    cwt_item(&t, 0x82, SS_LEFT | SS_NOPREFIX, 7, 19, W - 14, 18, -1, text);
    if (foot) cwt_item(&t, 0x82, SS_LEFT | SS_NOPREFIX, 7, H - 22, W - 70, 18, -1, foot);
    if (t.bad) return -1;
    buf[count_at] = (WORD)t.items;
    closewin_choose_def = def;
    INT_PTR r = DialogBoxIndirectParamW(GetModuleHandleW(NULL), (LPCDLGTEMPLATEW)buf, h, closewin_dlg_proc, 0);
    if (r <= 0) {
        fprintf(stderr, "vslop: close dialog: DialogBoxIndirectParam failed (error %lu)\n", (unsigned long)GetLastError());
        return -1;
    }
    return (int)r;
}

/* Ask: CLOSE_BACKGROUND, CLOSE_SHUTDOWN, CLOSE_POWEROFF or CLOSE_CANCEL */
static int closewin_ask(HWND h)
{
    wchar_t content[300];
    unsigned ago = cw.shut ? (unsigned)((GetTickCount() - cw.shut_ms) / 1000) : 0;
    if (cw.shut)
        _snwprintf(content, 299, L"The guest's power button was pressed %u s ago; the guest has not switched off yet.", ago);
    else
        _snwprintf(content, 299, L"The guest is still running.");
    content[299] = 0;
    static const wchar_t head[] = L"Close this virtual machine's window?";
    static const wchar_t foot[] = L"To skip this question: -close background, shutdown or poweroff (close = ... in a -config file).";
    HMODULE cc = cw.no_taskdialog ? NULL : LoadLibraryW(L"comctl32.dll");
    closewin_tdi_fn tdi = cc ? (closewin_tdi_fn)(void (*)(void))GetProcAddress(cc, "TaskDialogIndirect") : NULL;
    HRESULT r = E_FAIL;
    int pressed = 0;
    int save = cw.ops && cw.ops->can_save && cw.ops->savestate && cw.ops->can_save();
    if (tdi) {
        TASKDIALOG_BUTTON b[4] = {
            { CW_BACKGROUND, L"Keep running in the background\n"
                             L"The window closes and the VM keeps running. Click vslop's icon in the notification "
                             L"area (or vslop-manager's Open screen) to show it again." },
            { CW_SHUTDOWN,   L"Shut down the guest\n"
                             L"Press the VM's power button: the guest shuts itself down and vslop exits when it "
                             L"switches off. The window stays open meanwhile." },
            { CW_POWEROFF,   L"Turn off now\n"
                             L"Like pulling the plug: anything the guest has not saved is lost." },
            { CW_SAVESTATE,  L"Save the state and turn off\n"
                             L"The running state is kept with the disks; the next start continues from it." },
        };
        TASKDIALOGCONFIG c;
        memset(&c, 0, sizeof c);
        c.cbSize = sizeof c;
        c.hwndParent = h;
        c.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
        c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
        c.pszWindowTitle = L"vslop";
        c.pszMainInstruction = head;
        c.pszContent = content;
        c.cButtons = save ? 4 : 3;
        c.pButtons = b;
        c.nDefaultButton = CW_BACKGROUND;
        c.pszFooter = foot;
        c.pfCallback = closewin_td_cb;
        r = tdi(&c, &pressed, NULL, NULL);
    }
    if (!cw.no_taskdialog && (!tdi || FAILED(r))) closewin_td_note(cc, tdi != NULL, r);
    if (cc) FreeLibrary(cc);
    if (!tdi || FAILED(r)) {   /* vslop's own dialog */
        static const CloseChoice ch[4] = {
            { CW_BACKGROUND, L"&Keep running in background",
              L"The window closes and the VM keeps running. Click vslop's icon in the notification area to show it again." },
            { CW_SHUTDOWN, L"&Shut down guest",
              L"Presses the VM's power button: the guest shuts itself down and vslop exits when it switches off." },
            { CW_POWEROFF, L"&Turn off now", L"Like pulling the plug: anything the guest has not saved is lost." },
            { CW_SAVESTATE, L"Sa&ve state, turn off", L"The running state is kept with the disks; the next start continues from it." },
        };
        pressed = closewin_choose(h, head, content, ch, save ? 4 : 3, CW_BACKGROUND, foot);
        if (pressed < 0) {   /* not even that: a message box, its buttons explained in the text */
            wchar_t t[700];
            _snwprintf(t, 699, L"%ls\n\nYes: keep running in the background (vslop's icon in the notification area "
                       L"shows the window again).\nNo: %ls\nCancel: go back to the VM.", content,
                       cw.shut ? L"turn off now - anything the guest has not saved is lost."
                                  : L"shut down the guest (its power button; vslop exits when it switches off).");
            t[699] = 0;
            int a = cw.msgbox(h, t, MB_YESNOCANCEL | MB_ICONQUESTION);
            return a == IDYES ? CLOSE_BACKGROUND : a == IDNO ? (cw.shut ? CLOSE_POWEROFF : CLOSE_SHUTDOWN) : CLOSE_CANCEL;
        }
    }
    return pressed == CW_BACKGROUND ? CLOSE_BACKGROUND : pressed == CW_SHUTDOWN ? CLOSE_SHUTDOWN :
           pressed == CW_POWEROFF ? CLOSE_POWEROFF : pressed == CW_SAVESTATE && save ? CLOSE_SAVESTATE : CLOSE_CANCEL;
}

/* The icon's "Turn off now...": 1 if confirmed */
static int closewin_confirm_off(HWND h)
{
    static const CloseChoice ch[1] = {
        { CW_POWEROFF, L"&Turn off", L"Like pulling the plug: anything the guest has not saved is lost." },
    };
    int r = closewin_choose(h, L"Turn the VM off now?", L"To let the guest shut itself down instead, use Shut down the "
                            L"guest in the icon's menu.", ch, 1, IDCANCEL, NULL);
    if (r < 0)
        r = cw.msgbox(h, L"Turn the VM off now?\n\nLike pulling the plug: anything the guest has not saved is lost.",
                      MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES ? CW_POWEROFF : IDCANCEL;
    return r == CW_POWEROFF;
}

/* The icon's menu commands (also called by the tests) */
static void closewin_tray_cmd(HWND h, int cmd)
{
    if (cmd == CW_CMD_SHOW) closewin_show(h);
    else if (cmd == CW_CMD_SHUTDOWN) closewin_shutdown(h);
    else if (cmd == CW_CMD_POWEROFF && closewin_confirm_off(h))
        closewin_do(h, CLOSE_POWEROFF);
}

static void closewin_tray_menu(HWND h)
{
    HMENU m = CreatePopupMenu();
    if (!m) return;
    AppendMenuW(m, MF_STRING, CW_CMD_SHOW, L"&Show window");
    AppendMenuW(m, MF_STRING, CW_CMD_SHUTDOWN, L"Shut &down the guest (power button)");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, CW_CMD_POWEROFF, L"&Turn off now...");
    SetMenuDefaultItem(m, CW_CMD_SHOW, FALSE);
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(h);   /* or the menu does not go away when clicked elsewhere */
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, 0, h, NULL);
    PostMessageW(h, WM_NULL, 0, 0);
    DestroyMenu(m);
    if (cmd) closewin_tray_cmd(h, cmd);
}

/* From the window procedure, first: 1 = handled (*r is the result) */
static int closewin_msg(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *r)
{
    *r = 0;
    if (m == WM_SYSCOMMAND && (w & 0xFFF0) == SC_CLOSE) {   /* the user's X */
        int a = cw.policy;
        if (a == CLOSE_ASK) a = closewin_ask(h);
        closewin_do(h, a);
        return 1;
    }
    if (m == CW_TRAY_MSG) {
        switch (LOWORD(l)) {
        case WM_LBUTTONUP: case WM_LBUTTONDBLCLK: case NIN_SELECT: case NIN_KEYSELECT: closewin_show(h); break;
        case WM_RBUTTONUP: case WM_CONTEXTMENU: closewin_tray_menu(h); break;
        }
        return 1;
    }
    if (m == cw.taskbar_created && cw.taskbar_created) {
        if (cw.tray) { cw.told = 1; cw.tray = closewin_tray(h, NIM_ADD); }
        return 1;
    }
    if (m == WM_DESTROY && cw.tray) { closewin_tray(h, NIM_DELETE); cw.tray = 0; }   /* and on to the window's own */
    return 0;
}

/* vslop is ending (any thread): no icon left behind */
static void closewin_end(void)
{
    if (cw.tray && cw.hwnd) { cw.tray = 0; closewin_tray(cw.hwnd, NIM_DELETE); }
}

#endif /* VSLOP_CLOSE_WIN_H */
