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
 * detaches devices that are already shared, by bus ID (e.g. 1-4; "vslop
 * usb NAME list" in a terminal shows this computer's devices and their
 * bus IDs), and otherwise prints the manual steps. Sharing a device
 * (usbipd bind, which needs administrator rights) and installing usbipd-win
 * are done from vslop-manager (Settings > USB devices), which is not
 * sandboxed, or by hand.
 *
 * The items are fixed (no live list: reading usbipd's list would need a
 * process): "Attach a shared device..." and "Detach a device..." ask for
 * the bus ID in a small dialog, then run the machine's own attach/detach
 * (VmwOps.usb_plug: usb_pass.c, the control port's "usb attach/detach"
 * code) on one worker thread, so the picture goes on; the result comes back
 * as VMW_MSG_USB_DONE: a note in the title and a message box when it
 * failed (with the share instructions if the device was not shared).
 * "Share a device / install usbipd-win..." shows the instructions at once.
 * Without a USB controller the submenu is one greyed line saying so. Every
 * text shown that comes from outside (the machine's answer) is cleaned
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

/* ---- the bus ID dialog (DialogBoxIndirect, one edit); Devices > Grow disk
 * asks its size with it too ---- */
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
/* 1 = the user entered text into out[n] */
static int vmwu_ask_text(HWND h, const wchar_t *head, const wchar_t *text, wchar_t *out, int n)
{
    if (vmu.ask) return vmu.ask(h, head, text, out, n);
    wcsncpy(vmwu_dlg_head, head, 127); vmwu_dlg_head[127] = 0;
    wcsncpy(vmwu_dlg_text, text, 299); vmwu_dlg_text[299] = 0;
    vmu_dlg_out = out; vmu_dlg_n = n;
    /* DLGTEMPLATE + 4 DLGITEMTEMPLATEs in one buffer, at the exact offsets
     * the format wants (the structs' sizeof is padded; the template is not) */
    unsigned char b[1024];
    memset(b, 0, sizeof b);
    unsigned char *p = b;
    *(unsigned long *)(p + 0) = DS_MODALFRAME | WS_POPUP | WS_CAPTION | WS_SYSMENU;   /* style */
    *(unsigned long *)(p + 4) = 0;                    /* dwExtendedStyle */
    *(unsigned short *)(p + 8) = 4;                   /* cdit */
    *(short *)(p + 10) = 0; *(short *)(p + 12) = 0; *(short *)(p + 14) = 180; *(short *)(p + 16) = 78;
    p += 18;
    *(unsigned short *)p = 0; p += 2;                /* menu: none */
    *(unsigned short *)p = 0; p += 2;                /* window class: none */
    wcscpy((wchar_t *)p, head); p += (wcslen(head) + 1) * 2;
    p = (unsigned char *)(((uintptr_t)p + 3) & ~(uintptr_t)3);   /* items are DWORD-aligned */
    /* items: static text 100, edit 101, OK, Cancel */
    static const struct { unsigned short atom, id; short x, y, cx, cy; unsigned long style; const wchar_t *text; } items[4] = {
        { 0x0082, 100, 6, 4, 168, 36, SS_LEFT, L"" },
        { 0x0081, 101, 6, 43, 168, 12, WS_BORDER | ES_AUTOHSCROLL, L"" },
        { 0x0080, IDOK, 50, 61, 34, 12, BS_DEFPUSHBUTTON, L"OK" },
        { 0x0080, IDCANCEL, 96, 61, 34, 12, BS_PUSHBUTTON, L"Cancel" },
    };
    for (int i = 0; i < 4; i++) {
        *(unsigned long *)(p + 0) = items[i].style | WS_CHILD | WS_VISIBLE;   /* style */
        *(unsigned long *)(p + 4) = 0;                    /* dwExtendedStyle */
        *(short *)(p + 8) = items[i].x; *(short *)(p + 10) = items[i].y;
        *(short *)(p + 12) = items[i].cx; *(short *)(p + 14) = items[i].cy;
        *(unsigned short *)(p + 16) = items[i].id;
        p += 18;
        *(unsigned short *)p = 0xFFFF; p += 2;            /* class: atom follows */
        *(unsigned short *)p = items[i].atom; p += 2;
        wcscpy((wchar_t *)p, items[i].text); p += (wcslen(items[i].text) + 1) * 2;
        *(unsigned short *)p = 0; p += 2;                 /* no creation data */
        p = (unsigned char *)(((uintptr_t)p + 3) & ~(uintptr_t)3);
    }
    return DialogBoxIndirectParamW(NULL, (DLGTEMPLATE *)b, h, vmwu_dlg_proc, 0) == 1 && out[0];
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
        "Then attach it here: Devices > USB devices > Attach a shared device... - its bus ID "
        "(e.g. 1-4; \"vslop usb NAME list\" in a terminal lists this computer's devices).", -1, w, 1100);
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
    wchar_t id[MGR_USB_BUSID], head[128], text[300];
    _snwprintf(head, 127, L"vslop: %ls a USB device", attach ? L"attach" : L"detach"); head[127] = 0;
    _snwprintf(text, 299, L"The bus ID of the device (e.g. 1-4); \"vslop usb NAME list\" in a terminal lists this computer's devices.\n"
                          L"%ls:", attach ? L"Attach a device already shared with VMs" : L"Detach a device from this VM"); text[299] = 0;
    if (!vmwu_ask_text(h, head, text, id, MGR_USB_BUSID)) return;   /* cancelled */
    char a[MGR_USB_BUSID];
    int k = WideCharToMultiByte(CP_UTF8, 0, id, -1, a, sizeof a, NULL, NULL);
    if (k <= 0 || !mgr_usb_busid_ok(a)) {
        if (vmw.ops->note) vmw.ops->note(h, "USB: not a bus ID (e.g. 1-4)");
        return;
    }
    char what[96];
    snprintf(what, sizeof what, "%s %s", attach ? "attaching" : "detaching", a);
    vmwu_start(h, attach ? VMU_ATTACH : VMU_DETACH, a, what);
}

#endif /* VSLOP_VMWIN_USB_WIN_H */
