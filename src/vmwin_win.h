/* SPDX-License-Identifier: GPL-3.0-or-later */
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
 * The menu bar shows only when asked for (owner, 2026-12-19; -menu auto,
 * the default): the window is the title bar and the picture. The host key
 * tapped alone (Right Ctrl down and up, no key between) releases a
 * captured mouse, shows the bar and opens it for the keyboard, as Alt does
 * in Explorer (WM_SYSCOMMAND SC_KEYMENU: the first menu highlighted,
 * arrows, Enter, the underlined letters). Leaving the menu - Esc, a
 * command, a click elsewhere, the host key tapped again (a WH_MSGFILTER
 * hook sees keys inside the menu's loop) - hides the bar again. The window
 * grows by the bar's height while it shows, so the picture (the client
 * area) keeps its size, and moves up if it would leave the screen; it
 * goes back when the bar hides (vmwin_bar()). A maximized window cannot
 * grow: there the picture shrinks a little while the bar shows.
 * -menu always: the bar stays (the tap still opens it for the keyboard).
 * Host key chords never show it. The title says "Right Ctrl: menu" for
 * the first VMW_HINT_MS (vmwin_hint()).
 *
 * Full screen (View, Right Ctrl+F): no frame, no menu bar, the monitor's
 * whole area; a note in the picture's top-left corner says how to leave
 * for the first 4 s. There the tap opens the menus as a pop-up in the
 * top-left corner (as Right Ctrl+Home).
 *
 * Window thread only. Tested under Wine: tests/test_vmwin_win.c (menu
 * routing, the host key, the confirm dialog's buttons, full screen, the
 * hidden bar: tap, Esc, click, client size, -menu always).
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
#define VMW_MSG_HIDE (WM_APP + 41)          /* hide the tapped-open bar (after the menu's loop) */
#define VMW_HINT_MS 8000                    /* "Right Ctrl: menu" in the title after start */

typedef struct {
    int paused, crashed, agent, kbd_fi, mouse_cap;
    int snapshot;            /* snapshots can be made (control port module, not crashed for load) */
    int recording;           /* a screen recording runs (host_record.h) */
    int savestate;           /* Save state can run (a -config VM with a disk it writes) */
    int usb;                 /* the machine has a USB controller: Devices > USB devices works */
    int cdrom;               /* the machine has a CD drive: Insert Guest Tools CD / Eject CD work (0.5) */
    int disk_attach;         /* the machine has an AHCI controller: Attach disk works (0.6) */
    int ndisk;               /* Detach disk's entries: the extra disks, each its AHCI port and file name */
    int disk_port[6];
    char disk_name[6][80];
    int hub;                 /* the machine has a shared-folder hub: Shared folders works (0.7) */
    int nshare;              /* Shared folders' entries: the hub's folders, each its slot, name, folder */
    int share_slot[16], share_shown[16], share_ro[16];
    char share_name[16][40];
    char share_path[16][120];
} VmwState;

typedef struct {
    void (*cmd)(HWND, int cmd);    /* carry out a command (after any question) */
    void (*state)(VmwState *);     /* for the menus' checks and greyed items */
    const wchar_t *about;          /* About's text: version, build, features */
    /* Devices > USB devices (vmwin_usb_win.h); NULL: none */
    int (*usb_here)(const char *busid);   /* attached to this VM now */
    int (*usb_plug)(int attach, const char *busid, char *msg, size_t n);   /* attach/detach (a worker thread): 1 = done */
    void (*note)(HWND, const char *utf8);  /* a short note in the title */
    void (*guest_key)(int sc, int ext, int down);   /* one key event to the guest (a host-key combination's
                                                     * key-up; Host+W); NULL: none */
} VmwOps;

static struct {
    const VmwOps *ops;
    HMENU bar;
    int fullscreen;
    LONG_PTR style;
    WINDOWPLACEMENT wp;
    DWORD fs_since;
    UiHostKeyState hk;
    int always;                  /* -menu always: the bar stays */
    int tapped;                  /* the bar shows because of a tap: it hides when the menu is left */
    int shift;                   /* the window moved up by this to show the bar (on screen) */
    int shown_top;               /* ... to here */
    int resizing;                /* the window changes size for the bar: not the user's resize (vslop.c's WM_SIZE) */
    int in_loop;                 /* in the menu's modal loop */
    int loop_host;               /* the host key went down inside it (a tap there leaves the menu) */
    int eat_esc_up;              /* Esc hid the bar: its key-up is not the guest's either */
    HHOOK filter;                /* WH_MSGFILTER while in the menu's loop */
    HANDLE ll_thread;            /* -host-key win: the thread holding the WH_KEYBOARD_LL hook */
    DWORD ll_tid;
    HWND volatile ll_win;        /* ... the window it hands the Windows key to (NULL: none) */
    volatile LONG ll_ok;         /* ... the hook is in place: the Windows key's state is ll_down, not GetKeyState() */
    volatile LONG ll_down;       /* ... the Windows key went down to us and is held (written by the hook's thread) */
    uint8_t ll_taken[256 / 8];   /* ... keys whose key-down went to us while it was held: their key-up does too
                                  * (the hook's thread only) */
    int (*trace)(void);          /* nonzero: -debug keys (vslop.c's keys_dbg); NULL: none */
    DWORD hint_until;            /* GetTickCount(): the title's hint until then */
    /* tests (tests/test_vmwin_win.c) */
    int test_click;              /* the confirm dialog's button to click as it opens; 0: the user picks */
    int no_taskdialog;
    int no_keystate;             /* posted key messages: GetKeyState does not know the host key */
    int no_menuloop;             /* a tap shows the bar without entering the menu's loop */
    int taps;                    /* taps that opened the menu (loop or pop-up) */
    int (*msgbox)(HWND, const wchar_t *, const wchar_t *, UINT);
    int asked;                   /* questions asked */
    int test_share;              /* the shared folder dialog answers itself: name "docs", read-only, OK */
} vmw;

static int vmw_msgbox_real(HWND h, const wchar_t *t, const wchar_t *c, UINT f) { return MessageBoxW(h, t, c, f); }
static HMENU vmw_usb_menus[2];   /* Devices > USB devices: in the bar, in the pop-up (vmwin_usb_win.h) */
static HMENU vmw_disk_menus[2];  /* Devices > Detach disk: filled when it opens (vmw_disk_fill()) */
static HMENU vmw_share_menus[2]; /* Devices > Shared folders: filled when it opens (vmw_share_fill()) */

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
    vmw_item(m, VMC_SAVESTATE, L"Sa&ve state and power off");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_SNAP_SAVE, L"&Save snapshot");
    vmw_item(m, VMC_SNAP_LOAD, L"&Load snapshot...");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_CLOSE, L"&Close...");
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&Machine");

    m = CreatePopupMenu();
    vmw_item(m, VMC_CAD, L"Send Ctrl+Alt+&Del");
    vmw_item(m, VMC_PASTE, L"&Type the clipboard's text");
    vmw_item(m, VMC_SEND_WIN, L"Send the &Windows key");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_KBD_US, L"Typing layout: &US");
    vmw_item(m, VMC_KBD_FI, L"Typing layout: &Finnish/Swedish");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_RELEASE_MOUSE, L"&Release the mouse");
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&Input");

    m = CreatePopupMenu();
    {   /* filled when it opens (vmwin_usb_win.h); one item so it shows as a submenu */
        HMENU u = CreatePopupMenu();
        AppendMenuW(u, MF_STRING | MF_GRAYED, VMW_ID0 + 0x100, L"...");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)u, L"&USB devices");
        vmw_usb_menus[bar ? 0 : 1] = u;
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    }
    vmw_item(m, VMC_SEND_FILES, L"&Send files to the guest...");
    vmw_item(m, VMC_RECEIVED, L"Open &received files");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_CD_TOOLS, L"Insert &Guest Tools CD");
    vmw_item(m, VMC_CD_EJECT, L"&Eject CD");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_DISK_ATTACH, L"Attach &disk...");
    {
        HMENU d = CreatePopupMenu();
        AppendMenuW(d, MF_STRING | MF_GRAYED, VMW_ID(VMC_DISK_DETACH0), L"...");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)d, L"De&tach disk");
        vmw_disk_menus[bar ? 0 : 1] = d;
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        d = CreatePopupMenu();
        AppendMenuW(d, MF_STRING | MF_GRAYED, VMW_ID(VMC_SHARE_ADD), L"...");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)d, L"Shared &folders");
        vmw_share_menus[bar ? 0 : 1] = d;
    }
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

    if (bar) {
        wchar_t hk[48];
        _snwprintf(hk, 47, L"Host key: %hs", UI_HOSTKEY_NAME);
        hk[47] = 0;
        AppendMenuW(parent, MF_STRING | MF_GRAYED | MF_RIGHTJUSTIFY, VMW_ID_HOSTKEY, hk);
    }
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
    VMW_EN(VMC_SAVESTATE, s.savestate && !s.crashed);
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
    VMW_EN(VMC_DISK_ATTACH, s.disk_attach && !s.crashed);
    VMW_EN(VMC_CD_TOOLS, s.cdrom);
    VMW_EN(VMC_CD_EJECT, s.cdrom);
    {   /* without a CD drive the item says why it is greyed (none is added while the VM runs) */
        wchar_t t[160];
        const char *k = ui_hostkey_of(VMC_CD_TOOLS);
        _snwprintf(t, 159, L"%ls%ls%hs", s.cdrom ? L"Insert &Guest Tools CD" : L"Insert &Guest Tools CD (this VM has no CD drive)",
                   *k ? L"\t" : L"", k);
        t[159] = 0;
        ModifyMenuW(m, VMW_ID(VMC_CD_TOOLS), MF_BYCOMMAND | MF_STRING | (s.cdrom ? 0 : MF_GRAYED), VMW_ID(VMC_CD_TOOLS), t);
    }
#undef VMW_EN
#undef VMW_CK
}

/* Devices > Detach disk, as it opens: one item per extra disk (AHCI port, name) */
static void vmw_disk_fill(HMENU m)
{
    while (GetMenuItemCount(m) > 0) DeleteMenu(m, 0, MF_BYPOSITION);
    VmwState s;
    memset(&s, 0, sizeof s);
    if (vmw.ops && vmw.ops->state) vmw.ops->state(&s);
    for (int i = 0; i < s.ndisk && i < 6; i++) {
        wchar_t n[80], t[120];
        if (!MultiByteToWideChar(CP_UTF8, 0, s.disk_name[i], -1, n, 80)) n[0] = 0;
        _snwprintf(t, 119, L"AHCI port %d: %ls", s.disk_port[i], n);
        t[119] = 0;
        AppendMenuW(m, MF_STRING | (s.crashed ? MF_GRAYED : 0), VMW_ID(VMC_DISK_DETACH0 + s.disk_port[i]), t);
    }
    if (!s.ndisk) AppendMenuW(m, MF_STRING | MF_GRAYED, VMW_ID(VMC_DISK_DETACH0), L"(no disk that can be detached)");
}

/* Devices > Shared folders, as it opens (0.7): Add shared folder..., the
 * hub's folders named at the start but not in it (Add NAME), then those
 * in it (Remove NAME) */
static void vmw_share_fill(HMENU m)
{
    while (GetMenuItemCount(m) > 0) DeleteMenu(m, 0, MF_BYPOSITION);
    VmwState s;
    memset(&s, 0, sizeof s);
    if (vmw.ops && vmw.ops->state) vmw.ops->state(&s);
    UINT off = (!s.hub || s.crashed) ? MF_GRAYED : 0;
    AppendMenuW(m, MF_STRING | off, VMW_ID(VMC_SHARE_ADD), L"&Add shared folder...");
    if (!s.hub) {
        AppendMenuW(m, MF_STRING | MF_GRAYED, VMW_ID(VMC_SHARE_ATTACH0), L"(this VM has no shared-folder hub: start it with -share-hub)");
        return;
    }
    for (int pass = 0; pass < 2; pass++) {
        int sep = 0;
        for (int i = 0; i < s.nshare && i < 16; i++) {
            if (s.share_shown[i] != pass) continue;
            if (!sep++) AppendMenuW(m, MF_SEPARATOR, 0, NULL);
            wchar_t n[40], f[120], t[200];
            if (!MultiByteToWideChar(CP_UTF8, 0, s.share_name[i], -1, n, 40)) n[0] = 0;
            if (!MultiByteToWideChar(CP_UTF8, 0, s.share_path[i], -1, f, 120)) f[0] = 0;
            _snwprintf(t, 199, L"%ls %ls (%ls%ls)", pass ? L"Remove" : L"Add", n, f, s.share_ro[i] ? L", read-only" : L"");
            t[199] = 0;
            int base = pass ? VMC_SHARE_REMOVE0 : VMC_SHARE_ATTACH0;
            AppendMenuW(m, MF_STRING | (s.crashed ? MF_GRAYED : 0), VMW_ID(base + s.share_slot[i]), t);
        }
    }
}

/* Add shared folder's second step (0.7): the folder's name in the hub and
 * read-only. name[n] comes in as the suggestion (the folder's own name);
 * 1 = OK with a name, *ro set. */
static wchar_t *vmw_sh_name;
static int vmw_sh_n, *vmw_sh_ro;
static const wchar_t *vmw_sh_text;
static INT_PTR CALLBACK vmw_share_dlg_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    (void)l;
    if (m == WM_INITDIALOG) {
        SetDlgItemTextW(d, 100, vmw_sh_text);
        SetDlgItemTextW(d, 101, vmw_sh_name);
        SendDlgItemMessageW(d, 101, EM_LIMITTEXT, 36, 0);
        if (vmw.test_share) SetTimer(d, 92, 120, NULL);
        return TRUE;
    }
    if (m == WM_TIMER && w == 92 && vmw.test_share) {   /* the test's answer */
        KillTimer(d, 92);
        SetDlgItemTextW(d, 101, L"docs");
        CheckDlgButton(d, 102, BST_CHECKED);
        PostMessageW(d, WM_COMMAND, IDOK, 0);
        return TRUE;
    }
    if (m == WM_COMMAND) {
        if (LOWORD(w) == IDOK) {
            GetDlgItemTextW(d, 101, vmw_sh_name, vmw_sh_n);
            *vmw_sh_ro = IsDlgButtonChecked(d, 102) == BST_CHECKED;
            EndDialog(d, 1);
        } else if (LOWORD(w) == IDCANCEL) EndDialog(d, 0);
        return TRUE;
    }
    return FALSE;
}
static int vmwin_ask_share(HWND h, const wchar_t *folder, wchar_t *name, int n, int *ro)
{
    static wchar_t text[400];
    _snwprintf(text, 399, L"%ls\n\nIts name in the guest (a folder in the shared-folder hub): letters, digits, '_', '-', '.'", folder);
    text[399] = 0;
    vmw_sh_text = text; vmw_sh_name = name; vmw_sh_n = n; vmw_sh_ro = ro;
    *ro = 0;
    unsigned char b[1400];   /* DLGTEMPLATE + 5 items, as vmwin_usb_win.h's bus ID dialog */
    memset(b, 0, sizeof b);
    unsigned char *p = b;
    const wchar_t *head = L"vslop: add shared folder";
    *(unsigned long *)(p + 0) = DS_MODALFRAME | WS_POPUP | WS_CAPTION | WS_SYSMENU;
    *(unsigned long *)(p + 4) = 0;
    *(unsigned short *)(p + 8) = 5;
    *(short *)(p + 10) = 0; *(short *)(p + 12) = 0; *(short *)(p + 14) = 220; *(short *)(p + 16) = 92;
    p += 18;
    *(unsigned short *)p = 0; p += 2;
    *(unsigned short *)p = 0; p += 2;
    wcscpy((wchar_t *)p, head); p += (wcslen(head) + 1) * 2;
    p = (unsigned char *)(((uintptr_t)p + 3) & ~(uintptr_t)3);
    static const struct { unsigned short atom, id; short x, y, cx, cy; unsigned long style; const wchar_t *text; } items[5] = {
        { 0x0082, 100, 6, 4, 208, 34, SS_LEFT, L"" },
        { 0x0081, 101, 6, 40, 208, 12, WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, L"" },
        { 0x0080, 102, 6, 56, 208, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"&Read-only (the guest cannot change anything in it)" },
        { 0x0080, IDOK, 112, 74, 46, 13, BS_DEFPUSHBUTTON | WS_TABSTOP, L"&Add" },
        { 0x0080, IDCANCEL, 166, 74, 46, 13, BS_PUSHBUTTON | WS_TABSTOP, L"Cancel" },
    };
    for (int i = 0; i < 5; i++) {
        *(unsigned long *)(p + 0) = items[i].style | WS_CHILD | WS_VISIBLE;
        *(unsigned long *)(p + 4) = 0;
        *(short *)(p + 8) = items[i].x; *(short *)(p + 10) = items[i].y;
        *(short *)(p + 12) = items[i].cx; *(short *)(p + 14) = items[i].cy;
        *(unsigned short *)(p + 16) = items[i].id;
        p += 18;
        *(unsigned short *)p = 0xFFFF; p += 2;
        *(unsigned short *)p = items[i].atom; p += 2;
        wcscpy((wchar_t *)p, items[i].text); p += (wcslen(items[i].text) + 1) * 2;
        *(unsigned short *)p = 0; p += 2;
        p = (unsigned char *)(((uintptr_t)p + 3) & ~(uintptr_t)3);
    }
    return DialogBoxIndirectParamW(NULL, (DLGTEMPLATE *)b, h, vmw_share_dlg_proc, 0) == 1 && name[0];
}

/* MENU: UI_MENU_AUTO (the bar hidden until a tap) or UI_MENU_ALWAYS. The
 * window should have been made for that: AdjustWindowRect(..., always). */
static void vmw_llkey_set(HWND h, int on);
static void vmwin_init(HWND h, const VmwOps *ops, int menu)
{
    vmw.ops = ops;
    vmw_llkey_set(h, 1);   /* -host-key win: the Windows key's hook */
    if (!vmw.msgbox) vmw.msgbox = vmw_msgbox_real;
    ui_hostkey_reset(&vmw.hk);
    vmw.always = menu == UI_MENU_ALWAYS;
    vmw.tapped = vmw.shift = 0;
    vmw.hint_until = GetTickCount() + VMW_HINT_MS;
    vmw.bar = CreateMenu();
    if (!vmw.bar) return;
    vmwin_build(vmw.bar, 1);
    SetMenu(h, vmw.always ? vmw.bar : NULL);
}

/* 1: the title should end in "Right Ctrl: menu" (the bar is hidden; the
 * first seconds after start) */
static int vmwin_hint(void)
{
    return !vmw.always && !vmw.fullscreen && !vmw.tapped && (LONG)(vmw.hint_until - GetTickCount()) > 0;
}

/* Show or hide the menu bar, the picture (the client area) keeping its
 * size: the window grows or shrinks by the bar's height. Growing, it moves
 * up if its bottom would leave the work area; hiding, it moves back down
 * if the user has not moved it meanwhile. */
static void vmwin_bar(HWND h, int on)
{
    if (!vmw.bar || vmw.fullscreen) return;
    if (!on == !GetMenu(h)) return;
    RECT c0, c1, wr;
    GetClientRect(h, &c0);
    GetWindowRect(h, &wr);
    vmw.resizing++;
    SetMenu(h, on ? vmw.bar : NULL);
    if (!IsZoomed(h) && !IsIconic(h)) {
        GetClientRect(h, &c1);
        int dy = (c0.bottom - c0.top) - (c1.bottom - c1.top), top = wr.top;
        int ht = wr.bottom - wr.top + dy;
        if (on) {
            MONITORINFO mi;
            memset(&mi, 0, sizeof mi);
            mi.cbSize = sizeof mi;
            if (GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi) && wr.top + ht > mi.rcWork.bottom)
                top = mi.rcWork.bottom - ht < mi.rcWork.top ? mi.rcWork.top : mi.rcWork.bottom - ht;
            if (top > wr.top) top = wr.top;
            vmw.shift = wr.top - top;
            vmw.shown_top = top;
        } else {
            if (vmw.shift && wr.top == vmw.shown_top) top = wr.top + vmw.shift;
            vmw.shift = 0;
        }
        if (dy || top != wr.top)
            SetWindowPos(h, NULL, wr.left, top, wr.right - wr.left, ht, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
    vmw.resizing--;
}

/* Hide the bar a tap showed (-menu auto); nothing otherwise */
static void vmwin_untap(HWND h)
{
    if (!vmw.tapped) return;
    vmw.tapped = 0;
    if (!vmw.always) vmwin_bar(h, 0);
}

/* The host key (-host-key): by the message's scan code and E0 bit */
static int vmw_is_host(LPARAM l) { return ui_hostkey_is_sc((int)((l >> 16) & 0xFF), (int)((l >> 24) & 1)); }
/* Its virtual key, to ask GetKeyState() whether it is held */
static int vmw_host_vk(void)
{
    static const struct { uint8_t sc, ext; int vk; } v[] = {
        { 0x1D, 1, VK_RCONTROL }, { 0x1D, 0, VK_LCONTROL }, { 0x38, 1, VK_RMENU }, { 0x38, 0, VK_LMENU },
        { 0x36, 0, VK_RSHIFT }, { 0x5D, 1, VK_APPS }, { 0x46, 0, VK_SCROLL }, { 0x5B, 1, VK_LWIN },
    };
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++)
        if (ui_hostkey_is_sc(v[i].sc, v[i].ext) == 1) return v[i].vk;   /* a combination: its first key */
    return VK_RCONTROL;
}

/* Is the host key held? GetKeyState() knows only keys that came from
 * the keyboard: the Windows key the hook takes (-host-key win) reaches the
 * window as posted messages, which do not change it, so there the hook's
 * own record says. */
static int vmw_host_held(void)
{
    if (vmw.ll_ok && vmw_host_vk() == VK_LWIN) return vmw.ll_down != 0;
    return (GetKeyState(vmw_host_vk()) & 0x8000) != 0;
}

/* The menu's modal loop: the host key tapped there leaves the menu */
static LRESULT CALLBACK vmw_filter(int code, WPARAM w, LPARAM l)
{
    MSG *m = (MSG *)l;
    if (code == MSGF_MENU && m) {
        int host = vmw_is_host(m->lParam);
        if (m->message == WM_KEYDOWN || m->message == WM_SYSKEYDOWN) {
            if (host) { if (!((m->lParam >> 30) & 1)) vmw.loop_host = 1; return 1; }
            vmw.loop_host = 0;
        } else if ((m->message == WM_KEYUP || m->message == WM_SYSKEYUP) && host) {
            if (vmw.loop_host) EndMenu();
            vmw.loop_host = 0;
            return 1;
        }
    }
    return CallNextHookEx(vmw.filter, code, w, l);
}

/* The host key tapped alone: the mouse released (vslop.c), the menu open
 * for the keyboard - the bar's, or in full screen the pop-up */
static void vmwin_tap(HWND h)
{
    if (vmw.ops && vmw.ops->cmd) vmw.ops->cmd(h, VMC_RELEASE_MOUSE);
    if (vmw.tapped) { vmwin_untap(h); return; }   /* the bar showed without the loop: the tap hides it */
    vmw.taps++;
    if (vmw.fullscreen) { PostMessageW(h, WM_COMMAND, (WPARAM)VMW_ID(VMC_MENU), 0); return; }   /* the pop-up, outside the key's message */
    if (!vmw.always) { vmw.tapped = 1; vmwin_bar(h, 1); }
    if (!vmw.no_menuloop) PostMessageW(h, WM_SYSCOMMAND, SC_KEYMENU, 0);   /* as Alt: the first menu highlighted */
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

#include "vmwin_usb_win.h"   /* Devices > USB devices (needs vmwin_ask) */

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
                   L"\n%hs alone (pressed and let go): the menu bar, open for the arrow keys; Esc or %hs "
                   L"again hides it. It also releases a captured mouse.\n\nEvery other key goes to the guest: F11, "
                   L"F12, Alt, Alt+F4, Ctrl+Shift+V and the like. Alt and F10 do not open this window's menu.\n"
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
        vmw.tapped = 0;
        SetMenu(h, NULL);
        SetWindowLongPtrW(h, GWL_STYLE, (vmw.style & ~(LONG_PTR)WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
        vmw.fs_since = GetTickCount();
        SetTimer(h, VMW_TIMER_HINT, 4000, NULL);
    } else {
        vmw.fullscreen = 0;
        SetWindowLongPtrW(h, GWL_STYLE, vmw.style);
        SetMenu(h, vmw.always ? vmw.bar : NULL);
        SetWindowPlacement(h, &vmw.wp);
        SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    InvalidateRect(h, NULL, FALSE);
}

/* From WM_PAINT, after the picture: the full-screen note while it lasts */
static void vmwin_paint(HDC dc)
{
    if (!vmw.fullscreen || GetTickCount() - vmw.fs_since >= 4000) return;
    wchar_t t[96];
    int tn = _snwprintf(t, 95, L" Full screen: %hs+F leaves, %hs alone shows the menu ", UI_HOSTKEY_NAME, UI_HOSTKEY_NAME);
    if (tn < 0 || tn > 95) tn = 95;
    t[95] = 0;
    SetBkMode(dc, OPAQUE);
    SetBkColor(dc, RGB(255, 255, 225));
    SetTextColor(dc, RGB(0, 0, 0));
    HGDIOBJ old = SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
    TextOutW(dc, 8, 8, t, tn);
    SelectObject(dc, old);
}

/* ---- the menu as a pop-up (Right Ctrl+Home; in full screen the tap too) */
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
    if (id >= VMW_USB_ID0 && id < VMW_USB_ID0 + VMW_USB_N) { vmwin_untap(h); vmwu_click(h, id - VMW_USB_ID0); return 1; }
    int cmd = id - VMW_ID0;
    if (cmd <= VMC_NONE || cmd >= VMC_COUNT) return 0;
    vmwin_untap(h);   /* a command from the tapped-open bar: the bar goes first (Fit, full screen see the window without it) */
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
    int host = vmw_is_host(l);
    /* a dialog or menu took the host key's key-up: it is not held any more */
    if (vmw.hk.down && !host && !vmw.no_keystate && !vmw_host_held()) {
        if (vmw.trace && vmw.trace()) fprintf(stderr, "keys: the host key is not held any more: the chord is forgotten\n");
        vmw.hk.down = vmw.hk.held = vmw.hk.swallow = 0;
    }
    int key = UIK_OTHER;
    if ((w >= 'A' && w <= 'Z') || (w >= '0' && w <= '9')) key = (int)w;
    else if (w == VK_DELETE) key = UIK_DEL;
    else if (w == VK_HOME) key = UIK_HOME;
    int id = (int)((l >> 16) & 0xFF) | ext << 8;
    int r = ui_hostkey(&vmw.hk, host, key, id, down, down && ((l >> 30) & 1));
    if (r == UI_HK_PASS) return 0;
    if (r == UI_HK_COMBO) {   /* the combination's other key went down to the guest: let it go there */
        int sc, e, u;
        ui_hostkey_other(host, &sc, &e, &u);
        if (vmw.ops && vmw.ops->guest_key) vmw.ops->guest_key(sc, e, 0);
        return 1;
    }
    if (r == VMC_RELEASE_MOUSE) vmwin_tap(h);
    else if (r > 0) PostMessageW(h, WM_COMMAND, (WPARAM)VMW_ID(r), 0);
    return 1;
}

/* ---- the Windows key as the host key (-host-key win)
 * Windows acts on Win+letter itself (Win+P its Project panel, Win+R Run)
 * before a window sees the letter. While this window is in front, a
 * low-level keyboard hook takes the Windows key's own events and posts
 * them to the window as ordinary key messages (the scan code and E0 as
 * the hardware sent them), so Windows never sees it held and Win+P is
 * just P to it - and Host+P to vslop. While a Windows key it took is held,
 * the hook takes the other keys too (and later their key-ups), posted in
 * the order they came: posted messages are read before keyboard input,
 * so a P left to the keyboard could reach the window before the Win-down
 * posted just ahead of it, or its key-up before its own posted key-down.
 * Nothing is stored or passed elsewhere; while another window is in front
 * the hook passes everything on (the key-ups of keys it took excepted).
 * Injected events (SendInput) are left alone.
 * Win+L and Ctrl+Alt+Del cannot be taken (Windows keeps them). */

/* One keyboard event as the hook sees it, FG: our window is in front.
 * 1 = taken (posted to the window), 0 = pass it on. The hook's thread
 * only (tests call it directly). */
static int vmw_ll_event(const KBDLLHOOKSTRUCT *k, int fg)
{
    HWND h = vmw.ll_win;
    if (!h || (k->flags & LLKHF_INJECTED)) return 0;
    int up = (k->flags & LLKHF_UP) != 0, win = k->vkCode == VK_LWIN || k->vkCode == VK_RWIN;
    unsigned vk = k->vkCode & 0xFF;
    uint8_t bit = (uint8_t)(1u << (vk & 7));
    int taken = (vmw.ll_taken[vk >> 3] & bit) != 0;
    if (win ? !fg && !taken : !taken && !(fg && vmw.ll_down && !up)) {
        if (vmw.trace && vmw.trace() && win) fprintf(stderr, "keys: hook: vk %02X %s passed on (not in front)\n", vk, up ? "up" : "down");
        return 0;
    }
    LPARAM lp = 1 | (LPARAM)(k->scanCode & 0xFF) << 16 | (LPARAM)((k->flags & LLKHF_EXTENDED) ? 1 : 0) << 24;
    if (up) lp |= (LPARAM)3 << 30;
    else if (taken) lp |= (LPARAM)1 << 30;   /* held: a repeat */
    if (up) vmw.ll_taken[vk >> 3] &= (uint8_t)~bit;
    else vmw.ll_taken[vk >> 3] |= bit;
    if (win) {
        int held = (vmw.ll_taken[VK_LWIN >> 3] & (1u << (VK_LWIN & 7))) || (vmw.ll_taken[VK_RWIN >> 3] & (1u << (VK_RWIN & 7)));
        InterlockedExchange(&vmw.ll_down, held);
    }
    UINT m = up ? WM_KEYUP : WM_KEYDOWN;
    if (!win && (k->flags & LLKHF_ALTDOWN)) { m = up ? WM_SYSKEYUP : WM_SYSKEYDOWN; lp |= (LPARAM)1 << 29; }
    if (vmw.trace && vmw.trace())
        fprintf(stderr, "keys: hook: vk %02X scan %02X%s %s posted to the window\n", vk, (unsigned)(k->scanCode & 0xFF),
                (k->flags & LLKHF_EXTENDED) ? " E0" : "", up ? "up" : "down");
    PostMessageW(h, m, (WPARAM)vk, lp);
    return 1;
}
static LRESULT CALLBACK vmw_llkey(int code, WPARAM w, LPARAM l)
{
    if (code == HC_ACTION && vmw.ll_win) {
        const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)l;
        if (vmw_ll_event(k, GetForegroundWindow() == vmw.ll_win)) return 1;
    }
    return CallNextHookEx(NULL, code, w, l);
}
/* The hook lives on a thread of its own, for the window's whole life:
 * Windows silently drops a low-level hook whose thread is slow to answer
 * (LowLevelHooksTimeout), and the window's thread may be busy drawing or
 * saving a snapshot. The hook acts only while the window is in front. */
static DWORD WINAPI vmw_llkey_thread(LPVOID arg)
{
    (void)arg;
    MSG m;
    PeekMessageW(&m, NULL, 0, 0, PM_NOREMOVE);   /* this thread's message queue, before anyone posts to it */
    HHOOK hk = SetWindowsHookExW(WH_KEYBOARD_LL, vmw_llkey, GetModuleHandleW(NULL), 0);
    if (!hk) return 1;
    InterlockedExchange(&vmw.ll_ok, 1);
    while (GetMessageW(&m, NULL, 0, 0) > 0) DispatchMessageW(&m);
    InterlockedExchange(&vmw.ll_ok, 0);
    UnhookWindowsHookEx(hk);
    return 0;
}
static void vmw_llkey_set(HWND h, int on)
{
    on = on && h && !strcmp(ui_hostkey_def()->opt, "win");
    if (on && !vmw.ll_thread) {
        vmw.ll_win = h;
        vmw.ll_thread = CreateThread(NULL, 0, vmw_llkey_thread, NULL, 0, &vmw.ll_tid);
        if (!vmw.ll_thread) vmw.ll_win = NULL;
    } else if (!on && vmw.ll_thread) {
        vmw.ll_win = NULL;
        PostThreadMessageW(vmw.ll_tid, WM_QUIT, 0, 0);
        WaitForSingleObject(vmw.ll_thread, 2000);
        CloseHandle(vmw.ll_thread);
        vmw.ll_thread = NULL;
    }
}

/* From the window procedure, first (after close_win.h's): 1 = handled
 * (*res is the result) */
static int vmwin_msg(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *res)
{
    *res = 0;
    if (vmwin_key(h, m, w, l)) return 1;
    if (m == WM_KEYUP && w == VK_ESCAPE && vmw.eat_esc_up) { vmw.eat_esc_up = 0; return 1; }
    if (vmw.tapped && !vmw.in_loop) {   /* the bar shows outside the menu's loop: Esc or a click hides it */
        if (m == WM_KEYDOWN && w == VK_ESCAPE) { vmwin_untap(h); vmw.eat_esc_up = 1; return 1; }
        if (m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN) { vmwin_untap(h); return 1; }
    }
    switch (m) {
    case WM_ENTERMENULOOP:
        vmw.in_loop++;
        vmw.loop_host = 0;
        if (!vmw.filter) vmw.filter = SetWindowsHookExW(WH_MSGFILTER, vmw_filter, NULL, GetCurrentThreadId());
        return 0;
    case WM_EXITMENULOOP:
        if (vmw.in_loop > 0) vmw.in_loop--;
        if (!vmw.in_loop && vmw.filter) { UnhookWindowsHookEx(vmw.filter); vmw.filter = NULL; }
        if (!w && vmw.tapped) PostMessageW(h, VMW_MSG_HIDE, 0, 0);   /* the bar's loop is over: hide it once it has unwound */
        return 0;
    case VMW_MSG_HIDE: if (!vmw.in_loop) vmwin_untap(h); return 1;
    case WM_COMMAND:
        if (HIWORD(w) == 0 || HIWORD(w) == 1) return vmwin_command(h, LOWORD(w));
        return 0;
    case WM_INITMENUPOPUP:
        if ((HMENU)w == vmw_usb_menus[0] || (HMENU)w == vmw_usb_menus[1]) vmwu_fill((HMENU)w);
        else if ((HMENU)w == vmw_disk_menus[0] || (HMENU)w == vmw_disk_menus[1]) vmw_disk_fill((HMENU)w);
        else if ((HMENU)w == vmw_share_menus[0] || (HMENU)w == vmw_share_menus[1]) vmw_share_fill((HMENU)w);
        else vmwin_update((HMENU)w);
        return 1;
    case VMW_MSG_USB_DONE: vmwu_done(h, (int)w); return 1;
    case WM_TIMER:
        if (w != VMW_TIMER_HINT) return 0;
        KillTimer(h, VMW_TIMER_HINT);
        InvalidateRect(h, NULL, FALSE);
        return 1;
    case WM_KILLFOCUS: ui_hostkey_reset(&vmw.hk); return 0;   /* and on to the window's own */
    case WM_DESTROY: vmw_llkey_set(h, 0); return 0;
    }
    return 0;
}

#endif /* VSLOP_VMWIN_WIN_H */
