/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmwin_usb_win.h - the VM window's Devices > USB devices menu (Windows;
 * task 0.4/U, owner 2026-12-20). Included by vmwin_win.h, window thread
 * only, apart from the worker below.
 *
 * Opening the submenu reads this computer's USB devices from usbipd-win
 * through the USB helper (usb_helper_win.h: the sandboxed VM process
 * cannot run usbipd.exe itself) and draws the items ui_usbmenu.h gives:
 * attached here ticked, shared devices to attach, unshared ones "(share and
 * attach)", devices another client has greyed; without usbipd-win
 * "Install usbipd-win...", "Manual install (download page)..." and "Check
 * again". A click's work - attach, detach, share (the elevation prompt
 * waits for the user), install - runs on one worker thread, so the picture
 * goes on; meanwhile the menu shows one greyed "Working" line and takes no
 * other click. The result comes back as VMW_MSG_USB_DONE: a note in the
 * title (VmwOps.note, e.g. "attached 1-4 ..."), and a message box when it
 * failed. Every text shown that comes from outside (device names, usbipd's
 * and the helper's messages, the machine's answer) is cleaned
 * (mgr_usb_clean) first.
 *
 * Attach and detach are the machine's own (VmwOps.usb_plug: usb_pass.c,
 * the control port's "usb attach/detach" code); share, install and the
 * download page go through the helper, which runs usbipd_win.h's code, the
 * manager's.
 */
#ifndef VSLOP_VMWIN_USB_WIN_H
#define VSLOP_VMWIN_USB_WIN_H
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"   /* headers of static functions: part used here */
#endif
#include "usb_helper_win.h"
#include "ui_usbmenu.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#define VMW_USB_ID0 (VMW_ID0 + 0x100)      /* item i of the submenu: VMW_USB_ID0 + i */
#define VMW_MSG_USB_DONE (WM_APP + 42)     /* the worker is done: wParam its result */

static struct {
    UiUsbItem items[UIU_MAX];    /* as last drawn; a click names one */
    int n;
    volatile LONG busy;          /* the worker runs (set and cleared on the window thread) */
    char what[96];               /* ... doing this */
    int action;                  /* its action, busid */
    char busid[MGR_USB_BUSID];
    char msg[700];               /* its result, written by the worker before it posts DONE */
    HWND win;
    int done;                    /* tests: results seen */
} vmu;

static void vmwu_add(HMENU m, const char *label, UINT id, int enabled, int checked)
{
    wchar_t w[UIU_LABEL];
    if (!MultiByteToWideChar(CP_UTF8, 0, label, -1, w, UIU_LABEL)) wcscpy(w, L"?");
    AppendMenuW(m, MF_STRING | (enabled ? 0 : MF_GRAYED) | (checked ? MF_CHECKED : 0), id, w);
}

/* WM_INITMENUPOPUP of the submenu: read the list, draw it */
static void vmwu_fill(HMENU m)
{
    while (GetMenuItemCount(m) > 0) DeleteMenu(m, 0, MF_BYPOSITION);
    VmwState s;
    memset(&s, 0, sizeof s);
    if (vmw.ops && vmw.ops->state) vmw.ops->state(&s);
    if (!s.usb || !vmw.ops->usb_plug) {
        vmu.n = 0;
        vmwu_add(m, "This VM has no USB controller (Settings: USB tablet and keyboard)", VMW_USB_ID0, 0, 0);
        return;
    }
    static MgrUsbHost d[MGR_USBIPD_DEVS];
    static int here[MGR_USBIPD_DEVS];
    char err[400] = "";
    int n = 0, state = UIU_LIST_OK;
    if (!vmu.busy) {
        HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
        int missing = 0;
        n = usbh_state(d, MGR_USBIPD_DEVS, &missing, err, sizeof err);
        SetCursor(old);
        if (n < 0) { state = missing ? UIU_LIST_MISSING : UIU_LIST_FAILED; n = 0; }
        for (int i = 0; i < n; i++) here[i] = d[i].busid[0] && vmw.ops->usb_here && vmw.ops->usb_here(d[i].busid);
    }
    vmu.n = ui_usb_menu(d, n, here, state, err, vmu.busy ? vmu.what : NULL, vmu.items);
    for (int i = 0; i < vmu.n; i++) {
        if (i && vmu.items[i].kind == UIU_INSTALL) AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        vmwu_add(m, vmu.items[i].label, (UINT)(VMW_USB_ID0 + i), vmu.items[i].enabled, vmu.items[i].checked);
    }
}

/* the worker: one click's work */
static DWORD WINAPI vmwu_worker(LPVOID arg)
{
    char err[400] = "", m[700] = "";
    int r = 0;
    (void)arg;
    switch (vmu.action) {
    case UIU_SHARE_ATTACH:
        r = usbh_bind(vmu.busid, err, sizeof err);
        if (r != 1) { snprintf(m, sizeof m, r < 0 ? "USB device %s was not shared: %s" : "USB device %s could not be shared: %s", vmu.busid, err); break; }
        /* fall through - shared, now attach */
    case UIU_ATTACH: case UIU_DETACH: {
        char pm[600] = "";
        r = vmw.ops->usb_plug(vmu.action != UIU_DETACH, vmu.busid, pm, sizeof pm);
        snprintf(m, sizeof m, "%s%s%s%s", vmu.action == UIU_SHARE_ATTACH && r ? "shared " : "", vmu.action == UIU_SHARE_ATTACH && r ? vmu.busid : "",
                 vmu.action == UIU_SHARE_ATTACH && r ? "; " : "", pm);
        break;
    }
    case UIU_DO_INSTALL:
        r = usbh_simple("install", 15000, err, sizeof err);
        if (r == 1) { snprintf(m, sizeof m, "usbipd-win is being installed in its own window: open Devices > USB devices again when it has closed"); break; }
        if (r != -2) { snprintf(m, sizeof m, "usbipd-win could not be installed: %s", err); break; }
        /* fall through - no winget: the download page */
    case UIU_DO_URL: {
        int nw = r == -2;
        r = usbh_simple("url", 15000, err, sizeof err);
        snprintf(m, sizeof m, "%s%s", nw ? "winget is not on this computer. " : "",
                 r == 1 ? "The usbipd-win download page is open in the web browser." : "Cannot open the web browser: the page is " MGR_USBIPD_URL);
        vmu.action = UIU_DO_URL;   /* the steps follow */
        break;
    }
    }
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
    wchar_t w[900];
    if (vmu.action == UIU_DO_URL) {
        int k = MultiByteToWideChar(CP_UTF8, 0, vmu.msg, -1, w, 400);
        if (k <= 0) k = 1;
        _snwprintf(w + k - 1, 900 - (size_t)k, L"\n\n%hs", MGR_USBIPD_STEPS);
        w[899] = 0;
        vmw.msgbox(h, w, L"vslop: usbipd-win", MB_OK | MB_ICONINFORMATION);
    } else if (!ok && vmu.action != UIU_DO_INSTALL) {
        if (!MultiByteToWideChar(CP_UTF8, 0, vmu.msg, -1, w, 900)) wcscpy(w, L"The USB device could not be attached.");
        vmw.msgbox(h, w, L"vslop: USB devices", MB_OK | MB_ICONWARNING);
    } else if (!ok) {
        if (!MultiByteToWideChar(CP_UTF8, 0, vmu.msg, -1, w, 900)) wcscpy(w, L"usbipd-win could not be installed.");
        vmw.msgbox(h, w, L"vslop: usbipd-win", MB_OK | MB_ICONWARNING);
    }
}

/* Check again: the list read now, the answer in the title */
static void vmwu_check(HWND h)
{
    static MgrUsbHost d[MGR_USBIPD_DEVS];
    char err[400] = "", m[500];
    int missing = 0, n = usbh_state(d, MGR_USBIPD_DEVS, &missing, err, sizeof err), k = 0;
    for (int i = 0; i < n; i++) k += d[i].busid[0] != 0;
    if (n >= 0) snprintf(m, sizeof m, "usbipd-win is installed: %d USB device%s (Devices > USB devices)", k, k == 1 ? "" : "s");
    else if (missing) snprintf(m, sizeof m, "usbipd-win is still not installed");
    else snprintf(m, sizeof m, "cannot list the USB devices: %s", err);
    mgr_usb_clean(m);
    if (vmw.ops->note) vmw.ops->note(h, m);
}

/* a click on item i of the submenu */
static void vmwu_click(HWND h, int i)
{
    if (i < 0 || i >= vmu.n || vmu.busy || !vmu.items[i].enabled) return;
    const UiUsbItem *it = &vmu.items[i];
    char what[96];
    snprintf(what, sizeof what, "%s %s", it->action == UIU_DETACH ? "detaching" : "attaching", it->busid);
    switch (it->action) {
    case UIU_ATTACH: case UIU_DETACH: vmwu_start(h, it->action, it->busid, what); break;
    case UIU_SHARE_ATTACH: {
        wchar_t t[600];
        _snwprintf(t, 599, L"Windows will ask for administrator rights to share this device (bus ID %hs) with VMs; it "
                           L"stays shared until you unshare it (usbipd unbind --busid %hs). Then it is attached to this VM.\n\n"
                           L"Sharing runs: usbipd bind --busid %hs", it->busid, it->busid, it->busid);
        t[599] = 0;
        if (!vmwin_ask(h, L"Share this USB device with VMs?", t, L"&Share and attach")) break;
        snprintf(what, sizeof what, "sharing and attaching %s", it->busid);
        vmwu_start(h, UIU_SHARE_ATTACH, it->busid, what);
        break;
    }
    case UIU_DO_INSTALL:
        if (!vmwin_ask(h, L"Install usbipd-win?", L"A console window opens and runs\n\n    " MGR_USBIPD_WINGET L"\n\n"
                       L"winget shows what it installs and Windows asks for administrator rights. When the window has "
                       L"closed, open Devices > USB devices again.", L"&Install"))
            break;
        vmwu_start(h, UIU_DO_INSTALL, NULL, "installing usbipd-win");
        break;
    case UIU_DO_URL: vmwu_start(h, UIU_DO_URL, NULL, "opening the download page"); break;
    case UIU_DO_CHECK: vmwu_check(h); break;
    }
}

#endif /* VSLOP_VMWIN_USB_WIN_H */
