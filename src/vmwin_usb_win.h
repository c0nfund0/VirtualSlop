/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmwin_usb_win.h - the VM window's Devices > USB devices menu (Windows;
 * task 0.4/U, owner 2026-12-20; option B: no helper process). Included by
 * vmwin_win.h, window thread only, apart from the worker below.
 *
 * This VM process runs in the process sandbox once the guest runs
 * (src/host/sandbox_win.c: a job object, the "no child processes"
 * mitigation), so it cannot run usbipd.exe, winget or a browser - and it
 * never tries: there is no helper process (the owner chose option B over
 * the helper with its own question, 2026-12-20). The menu attaches and
 * detaches devices that are already shared, and otherwise prints the
 * manual steps. Sharing a device
 * (usbipd bind, which needs administrator rights) and installing usbipd-win
 * are done from vslop-manager (Settings > USB devices), which is not
 * sandboxed, or by hand.
 *
 * The items are fixed. "Attach a shared device..." opens a list of the
 * devices shared on this computer, asked of the USB/IP server itself
 * (VmwOps.usb_list: a connection, no process), "Detach a device..." one of
 * those this VM has; both are filled by a thread, so the picture goes on.
 * The choice runs the machine's own attach/detach (VmwOps.usb_plug:
 * usb_pass.c, the control port's "usb attach/detach" code) on one worker
 * thread; the result comes back as VMW_MSG_USB_DONE: a note in the title
 * and a message box when it failed (with the share instructions if the
 * device was not shared).
 * "Share a device / install usbipd-win..." shows the instructions at once.
 * Without a USB controller the submenu is one greyed line saying so. Every
 * text shown that comes from outside (a device's name, the answer) is cleaned
 * (mgr_usb_clean) first; the bus ID is checked (mgr_usb_busid_ok) before
 * use.
 */
#ifndef VSLOP_VMWIN_USB_WIN_H
#define VSLOP_VMWIN_USB_WIN_H
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"   /* headers of static functions: part used here */
#endif
#include "manager_usb.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#define VMW_USB_ID0 (VMW_ID0 + 0x100)      /* item i of the submenu: VMW_USB_ID0 + i */
#define VMW_USB_N   4                      /* items: attach, detach, separator, instructions */
#define VMW_MSG_USB_DONE (WM_APP + 42)     /* the worker is done: wParam its result */

enum { VMU_ATTACH = 1, VMU_DETACH, VMU_INFO };

static struct {
    volatile LONG busy;          /* the worker runs (set and cleared on the window thread) */
    char what[96];               /* ... doing this */
    int action;                  /* VMU_ATTACH / VMU_DETACH */
    char busid[MGR_USB_BUSID];
    char msg[700];               /* its result, written by the worker before it posts DONE */
    HWND win;
    int done;                    /* tests: results seen */
    int (*ask)(HWND, const wchar_t *, const wchar_t *, wchar_t *, int);   /* tests: the dialog */
} vmu;

/* ---- a question with one edit field: Devices > Grow disk asks its size ---- */
static wchar_t vmwu_dlg_head[128], vmwu_dlg_text[300];
static wchar_t *vmu_dlg_out;
static int vmu_dlg_n;
static int vmu_test_dialog;   /* tests: the dialog answers itself (timer fills the edit and presses OK) */
static INT_PTR CALLBACK vmwu_dlg_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    (void)l;
    if (m == WM_INITDIALOG) {
        SetWindowTextW(d, vmwu_dlg_head);
        SetDlgItemTextW(d, 100, vmwu_dlg_text);
        SendDlgItemMessageW(d, 101, EM_LIMITTEXT, MGR_USB_BUSID - 1, 0);
        if (vmu_test_dialog) SetTimer(d, 91, 120, NULL);
        return TRUE;
    }
    if (m == WM_TIMER && w == 91 && vmu_test_dialog) {   /* the test's answer */
        KillTimer(d, 91);
        SetDlgItemTextW(d, 101, L"1-4");
        GetDlgItemTextW(d, 101, vmu_dlg_out, vmu_dlg_n);
        EndDialog(d, 1);
        return TRUE;
    }
    if (m == WM_COMMAND) {
        if (LOWORD(w) == IDOK) { GetDlgItemTextW(d, 101, vmu_dlg_out, vmu_dlg_n); EndDialog(d, 1); }
        else if (LOWORD(w) == IDCANCEL) EndDialog(d, 0);
        return TRUE;
    }
    return FALSE;
}
typedef struct { unsigned short atom, id; short x, y, cx, cy; unsigned long style; const wchar_t *text; } VmwuItem;
/* A dialog of n items, cx by cy dialog units; font: the shell's, else the
 * system's. DLGTEMPLATE and DLGITEMTEMPLATEs in one buffer, at the exact
 * offsets the format wants (the structs' sizeof is padded; the template is
 * not). The procedure sets the title. */
static INT_PTR vmwu_dialog(HWND h, int font, short cx, short cy, const VmwuItem *items, int n, DLGPROC proc)
{
    union { unsigned long align; unsigned char b[1024]; } u;
    unsigned char *p = u.b;
    memset(&u, 0, sizeof u);
    *(unsigned long *)(p + 0) = DS_MODALFRAME | WS_POPUP | WS_CAPTION | WS_SYSMENU | (font ? DS_SHELLFONT : 0);
    *(unsigned short *)(p + 8) = (unsigned short)n;   /* cdit */
    *(short *)(p + 14) = cx; *(short *)(p + 16) = cy;
    p += 18 + 3 * 2;                                  /* no menu, class or title */
    if (font) {
        *(unsigned short *)p = 8; p += 2;
        wcscpy((wchar_t *)p, L"MS Shell Dlg"); p += sizeof L"MS Shell Dlg";
    }
    p = (unsigned char *)(((uintptr_t)p + 3) & ~(uintptr_t)3);   /* items are DWORD-aligned */
    for (int i = 0; i < n; i++) {
        *(unsigned long *)(p + 0) = items[i].style | WS_CHILD | WS_VISIBLE;
        *(short *)(p + 8) = items[i].x; *(short *)(p + 10) = items[i].y;
        *(short *)(p + 12) = items[i].cx; *(short *)(p + 14) = items[i].cy;
        *(unsigned short *)(p + 16) = items[i].id;
        p += 18;
        *(unsigned short *)p = 0xFFFF; p += 2;            /* class: atom follows */
        *(unsigned short *)p = items[i].atom; p += 2;
        wcscpy((wchar_t *)p, items[i].text); p += (wcslen(items[i].text) + 1) * 2;
        p += 2;                                           /* no creation data */
        p = (unsigned char *)(((uintptr_t)p + 3) & ~(uintptr_t)3);
    }
    return DialogBoxIndirectParamW(NULL, (DLGTEMPLATE *)u.b, h, proc, 0);
}
/* 1 = the user entered text into out[n] */
static int vmwu_ask_text(HWND h, const wchar_t *head, const wchar_t *text, wchar_t *out, int n)
{
    if (vmu.ask) return vmu.ask(h, head, text, out, n);
    wcsncpy(vmwu_dlg_head, head, 127); vmwu_dlg_head[127] = 0;
    wcsncpy(vmwu_dlg_text, text, 299); vmwu_dlg_text[299] = 0;
    vmu_dlg_out = out; vmu_dlg_n = n;
    static const VmwuItem items[4] = {
        { 0x0082, 100, 6, 4, 168, 36, SS_LEFT, L"" },
        { 0x0081, 101, 6, 43, 168, 12, WS_BORDER | ES_AUTOHSCROLL, L"" },
        { 0x0080, IDOK, 50, 61, 34, 12, BS_DEFPUSHBUTTON, L"OK" },
        { 0x0080, IDCANCEL, 96, 61, 34, 12, BS_PUSHBUTTON, L"Cancel" },
    };
    return vmwu_dialog(h, 0, 180, 78, items, 4, vmwu_dlg_proc) == 1 && out[0];
}

/* ---- the list of devices ---- */
#define VMU_DEVS 68   /* the server's 64 and this VM's 4 */
static struct {
    volatile LONG st;    /* 0 idle, 1 the thread works, 2 its answer waits */
    int here_only;       /* what it was asked */
    int n;               /* the answer: devices, -1 = failed (err) */
    VmwUsbDev d[VMU_DEVS];
    char err[300];
} vmul;
static int vmul_detach;              /* the open dialog: 1 detach, 0 attach */
static char vmul_busid[MGR_USB_BUSID];
static int vmu_test_pick = -1;       /* tests: the line to choose (the dialog presses its own button), -2 = Cancel */
static void (*vmu_test_shot)(HWND);   /* tests: takes a picture of the filled list */
static wchar_t vmu_test_list[2000];  /* tests: the lines and the text above them */

static DWORD WINAPI vmul_worker(LPVOID arg)
{
    (void)arg;
    vmul.err[0] = 0;
    vmul.n = vmw.ops->usb_list ? vmw.ops->usb_list(vmul.here_only, vmul.d, VMU_DEVS, vmul.err, sizeof vmul.err) : 0;
    InterlockedExchange(&vmul.st, 2);
    return 0;
}
static void vmul_ask(HWND d)
{
    SendDlgItemMessageW(d, 102, LB_RESETCONTENT, 0, 0);
    EnableWindow(GetDlgItem(d, IDOK), FALSE);
    EnableWindow(GetDlgItem(d, 103), FALSE);
    SetDlgItemTextW(d, 100, L"Looking for devices...");
    if (vmul.st == 1) return;   /* an earlier dialog's: its answer is checked when it comes */
    vmul.here_only = vmul_detach;
    vmul.st = 1;
    HANDLE t = CreateThread(NULL, 0, vmul_worker, NULL, 0, NULL);
    if (t) CloseHandle(t);
    else { vmul.n = -1; snprintf(vmul.err, sizeof vmul.err, "no thread for it"); vmul.st = 2; }
}
/* may the selected line be chosen */
static int vmul_sel(HWND d)
{
    int i = (int)SendDlgItemMessageW(d, 102, LB_GETCURSEL, 0, 0);
    return i >= 0 && i < vmul.n && vmul.st == 0 && vmul.d[i].here == vmul_detach ? i : -1;
}
static void vmul_show(HWND d)
{
    wchar_t w[700];
    int first = -1;
    for (int i = 0; i < vmul.n; i++) {
        char t[300];
        mgr_usb_clean(vmul.d[i].what);
        mgr_usb_clean(vmul.d[i].busid);
        snprintf(t, sizeof t, "%s  -  %s%s", vmul.d[i].what, vmul.d[i].busid, vmul.d[i].here && !vmul_detach ? "  -  attached to this VM" : "");
        if (!MultiByteToWideChar(CP_UTF8, 0, t, -1, w, 700)) wcscpy(w, L"?");
        SendDlgItemMessageW(d, 102, LB_ADDSTRING, 0, (LPARAM)w);
        if (first < 0 && vmul.d[i].here == vmul_detach) first = i;
    }
    if (first >= 0) SendDlgItemMessageW(d, 102, LB_SETCURSEL, (WPARAM)first, 0);
    if (vmul.n < 0) {
        char t[500];
        mgr_usb_clean(vmul.err);
        snprintf(t, sizeof t, "Cannot list the shared devices: %s", vmul.err);
        if (!MultiByteToWideChar(CP_UTF8, 0, t, -1, w, 700)) wcscpy(w, L"Cannot list the shared devices.");
        SetDlgItemTextW(d, 100, w);
    } else if (vmul_detach)
        SetDlgItemTextW(d, 100, vmul.n ? L"Devices this VM has now. A detached one goes back to this computer." : L"This VM has no USB device of this computer.");
    else
        SetDlgItemTextW(d, 100, vmul.n ? L"Devices shared on this computer. Not in the list? Share it first: vslop-manager, Settings > USB devices."
                                       : L"No device of this computer is shared. Share one first: vslop-manager, Settings > USB devices, \"Share\".");
    EnableWindow(GetDlgItem(d, 103), TRUE);
    EnableWindow(GetDlgItem(d, IDOK), vmul_sel(d) >= 0);
}
static INT_PTR CALLBACK vmul_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    (void)l;
    if (m == WM_INITDIALOG) {
        SetWindowTextW(d, vmul_detach ? L"vslop: detach a USB device" : L"vslop: attach a USB device");
        SetDlgItemTextW(d, IDOK, vmul_detach ? L"&Detach" : L"&Attach");
        if (vmul.st == 2) vmul.st = 0;   /* an answer nobody waited for */
        vmul_ask(d);
        SetTimer(d, 92, 50, NULL);
        return TRUE;
    }
    if (m == WM_TIMER && w == 92) {
        if (vmul.st != 2) return TRUE;
        InterlockedExchange(&vmul.st, 0);
        if (vmul.here_only != vmul_detach) { vmul_ask(d); return TRUE; }
        vmul_show(d);
        if (vmu_test_dialog) {
            if (vmu_test_shot) vmu_test_shot(d);
            int o = GetDlgItemTextW(d, 100, vmu_test_list, 600);
            for (int i = 0; i < vmul.n && o < 1500; i++) {
                vmu_test_list[o++] = L'\n';
                o += (int)SendDlgItemMessageW(d, 102, LB_GETTEXT, (WPARAM)i, (LPARAM)(vmu_test_list + o));
            }
            if (vmu_test_pick >= 0) {
                SendDlgItemMessageW(d, 102, LB_SETCURSEL, (WPARAM)vmu_test_pick, 0);
                SendMessageW(d, WM_COMMAND, MAKEWPARAM(102, LBN_SELCHANGE), 0);
            }
            PostMessageW(d, WM_COMMAND, vmu_test_pick != -2 && IsWindowEnabled(GetDlgItem(d, IDOK)) ? IDOK : IDCANCEL, 0);
        }
        return TRUE;
    }
    if (m == WM_COMMAND) {
        int i = vmul_sel(d), id = LOWORD(w);
        if (id == 102 && HIWORD(w) == LBN_SELCHANGE) EnableWindow(GetDlgItem(d, IDOK), i >= 0);
        else if (id == 103) vmul_ask(d);
        else if (id == IDCANCEL) EndDialog(d, 0);
        else if ((id == IDOK || (id == 102 && HIWORD(w) == LBN_DBLCLK)) && i >= 0) {
            mgr_copy(vmul_busid, sizeof vmul_busid, vmul.d[i].busid);
            EndDialog(d, 1);
        }
        return TRUE;
    }
    return FALSE;
}
/* 1 = a device was chosen: vmul_busid */
static int vmul_pick(HWND h, int detach)
{
    static const VmwuItem items[5] = {
        { 0x0082, 100, 8, 7, 264, 26, SS_LEFT | SS_NOPREFIX, L"" },
        { 0x0083, 102, 8, 36, 264, 82, WS_BORDER | WS_VSCROLL | WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT, L"" },
        { 0x0080, 103, 8, 125, 60, 14, WS_TABSTOP | BS_PUSHBUTTON, L"&Look again" },
        { 0x0080, IDOK, 158, 125, 55, 14, WS_TABSTOP | BS_DEFPUSHBUTTON, L"&Attach" },
        { 0x0080, IDCANCEL, 217, 125, 55, 14, WS_TABSTOP | BS_PUSHBUTTON, L"Cancel" },
    };
    vmul_detach = detach;
    vmul_busid[0] = 0;
    return vmwu_dialog(h, 1, 280, 146, items, 5, vmul_proc) == 1;
}

/* ---- the menu ---- */
static void vmwu_add(HMENU m, const wchar_t *label, UINT id, int enabled)
{
    AppendMenuW(m, MF_STRING | (enabled ? 0 : MF_GRAYED), id, label);
}
/* WM_INITMENUPOPUP of the submenu: the fixed items */
static void vmwu_fill(HMENU m)
{
    while (GetMenuItemCount(m) > 0) DeleteMenu(m, 0, MF_BYPOSITION);
    VmwState s;
    memset(&s, 0, sizeof s);
    if (vmw.ops && vmw.ops->state) vmw.ops->state(&s);
    if (!s.usb || !vmw.ops->usb_plug) {
        vmwu_add(m, L"This VM has no USB controller (Settings: USB tablet and keyboard)", VMW_USB_ID0, 0);
        return;
    }
    if (vmu.busy) {
        wchar_t w[128];
        MultiByteToWideChar(CP_UTF8, 0, vmu.what, -1, w, 128);
        wchar_t t[160];
        _snwprintf(t, 159, L"Working: %ls", w); t[159] = 0;
        vmwu_add(m, t, VMW_USB_ID0, 0);
        return;
    }
    vmwu_add(m, L"&Attach a shared device...", VMW_USB_ID0 + 0, 1);
    vmwu_add(m, L"&Detach a device...", VMW_USB_ID0 + 1, 1);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmwu_add(m, L"&Share a device / install usbipd-win...", VMW_USB_ID0 + 2, 1);
}

/* ---- the worker: attach/detach ---- */
static DWORD WINAPI vmwu_worker(LPVOID arg)
{
    char m[700] = "";
    (void)arg;
    int r = vmw.ops->usb_plug(vmu.action == VMU_ATTACH, vmu.busid, m, sizeof m);
    if (r != 1 && vmu.action == VMU_ATTACH)
        snprintf(m + strlen(m), sizeof m - strlen(m),
                 "\n\nNot shared yet? Share it in vslop-manager (Settings > USB devices) or as administrator:\n"
                 "    usbipd bind --busid %s", vmu.busid);
    mgr_usb_clean(m);
    memcpy(vmu.msg, m, sizeof vmu.msg);
    PostMessageW(vmu.win, VMW_MSG_USB_DONE, (WPARAM)(r == 1), 0);
    return 0;
}
static void vmwu_start(HWND h, int action, const char *busid, const char *what)
{
    if (vmu.busy) return;
    vmu.action = action;
    mgr_copy(vmu.busid, sizeof vmu.busid, busid ? busid : "");
    snprintf(vmu.what, sizeof vmu.what, "%s", what);
    vmu.win = h;
    vmu.busy = 1;
    HANDLE t = CreateThread(NULL, 0, vmwu_worker, NULL, 0, NULL);
    if (!t) {
        vmu.busy = 0;
        if (vmw.ops->note) vmw.ops->note(h, "USB: cannot start the work (no thread)");
        return;
    }
    CloseHandle(t);
}
static void vmwu_done(HWND h, int ok)
{
    vmu.busy = 0;
    vmu.done++;
    if (vmw.ops->note) vmw.ops->note(h, vmu.msg);
    if (!ok) {
        wchar_t w[900];
        if (!MultiByteToWideChar(CP_UTF8, 0, vmu.msg, -1, w, 900)) wcscpy(w, L"The USB device could not be attached.");
        vmw.msgbox(h, w, L"vslop: USB devices", MB_OK | MB_ICONWARNING);
    }
}

/* the instructions box (option B: vslop.exe only says how, it never runs
 * usbipd/winget itself) */
static void vmwu_howto(HWND h)
{
    wchar_t w[1100];
    int k = MultiByteToWideChar(CP_UTF8, 0,
        "Share a device or install usbipd-win from vslop-manager (Settings > USB devices: "
        "Install usbipd-win, Share) - it is not sandboxed.\n\n"
        "Or by hand, as administrator:\n"
        "    usbipd bind --busid BUSID        share one device (until: usbipd unbind --busid BUSID)\n"
        "    " MGR_USBIPD_WINGET "        install usbipd-win\n"
        "    or the .msi from " MGR_USBIPD_URL "\n\n"
        "Then attach it here: Devices > USB devices > Attach a shared device...\n"
        "(\"vslop usb NAME list\" in a terminal lists this computer's devices and their BUSIDs.)", -1, w, 1100);
    if (k <= 0) { wcscpy(w, L"Share the device in vslop-manager (Settings > USB devices) or with: usbipd bind --busid BUSID"); k = (int)wcslen(w) + 1; }
    w[1099] = 0;
    vmw.msgbox(h, w, L"vslop: USB devices", MB_OK | MB_ICONINFORMATION);
}

/* a click on item i of the submenu */
static void vmwu_click(HWND h, int i)
{
    if (i < 0 || i >= VMW_USB_N || vmu.busy) return;
    if (i == 2) { vmwu_howto(h); return; }
    VmwState s;
    memset(&s, 0, sizeof s);
    if (vmw.ops && vmw.ops->state) vmw.ops->state(&s);
    if (!s.usb || !vmw.ops->usb_plug) return;
    int attach = i == 0;
    if (!vmul_pick(h, !attach)) return;   /* cancelled */
    char a[MGR_USB_BUSID];
    mgr_copy(a, sizeof a, vmul_busid);
    if (!mgr_usb_busid_ok(a)) {
        if (vmw.ops->note) vmw.ops->note(h, "USB: the device's bus ID is malformed");
        return;
    }
    char what[96];
    snprintf(what, sizeof what, "%s %s", attach ? "attaching" : "detaching", a);
    vmwu_start(h, attach ? VMU_ATTACH : VMU_DETACH, a, what);
}

#endif /* VSLOP_VMWIN_USB_WIN_H */
