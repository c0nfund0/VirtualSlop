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
#define VMW_MSG_HOVER (WM_APP + 45)         /* one key for the guest from the hook: vmw_hover_event() */
#define VMW_MSG_HIDE (WM_APP + 41)          /* hide the tapped-open bar (after the menu's loop) */
#define VMW_HINT_MS 8000                    /* "Right Ctrl: menu" in the title after start */

typedef struct {
    int paused, crashed, agent, kbd_fi, mouse_cap;
    int agent_files;         /* files may go to the guest (-agent-files both or to-guest): Send files */
    int seamless, seamless_ok;   /* seamless mode on; it can start (an agent that reports its windows) */
    int snapshot;            /* snapshots can be made (control port module, not crashed for load) */
    int recording;           /* a screen recording runs (host_record.h) */
    int savestate;           /* Save state can run (a -config VM with a disk it writes) */
    int usb;                 /* the machine has a USB controller: Devices > USB devices works */
    int cdrom;               /* the machine has a CD drive: Insert disc, Insert Guest Tools CD, Eject CD work (0.5;
                              * every machine but one with -cd-drive off since 0.7) */
    int tools;               /* the guest tools disc is in the drive (Guest Tools CD's tick) */
    int tools_next;          /* the tick is for the next start: this engine changes no disc while the VM runs */
    int disk_attach;         /* the machine has an AHCI controller: Attach disk works (0.6) */
    int audio, mic;          /* the machine has a sound card; its microphone is on (Devices > Microphone, 0.7) */
    int ndisk;               /* Detach disk's entries: the extra disks, each its AHCI port and file name */
    int disk_port[6];
    char disk_name[6][80];
    int monitors;            /* Devices > Monitors: how many (-monitors; 1 = the submenu says so) */
    int monitor_on[4];       /* ... each one connected (monitor 1 always) */
    int ncard;               /* Network cable's entries: the network cards (0.7.0) */
    int card_up[4];          /* ... the cable in */
    char card_what[4][80];   /* ... "virtio-net, NAT" (net_link.h nlink_describe()) */
    int ngrow;               /* Grow disk's entries: the hard disks, in the order VMC_DISK_GROW0 + i names them */
    int grow_ok[VMC_DISK_GROWS];          /* 0: greyed, the text says why */
    char grow_text[VMC_DISK_GROWS][200];  /* "disk.img (NVMe, 128 GB)" */
} VmwState;

typedef struct {
    char busid[32];
    char what[160];   /* its name and VID:PID, as the list shows it (UTF-8, not cleaned yet) */
    int here;         /* attached to this VM */
} VmwUsbDev;

typedef struct {
    void (*cmd)(HWND, int cmd);    /* carry out a command (after any question) */
    void (*state)(VmwState *);     /* for the menus' checks and greyed items */
    const wchar_t *about;          /* About's text: version, build, features */
    /* Devices > USB devices (vmwin_usb_win.h); NULL: none */
    /* a worker thread; the devices shared on this computer and this VM's own, or (here_only) just
     * those: how many, -1 = the sharing service cannot be asked (why in err) */
    int (*usb_list)(int here_only, VmwUsbDev *out, int max, char *err, size_t n);
    int (*usb_plug)(int attach, const char *busid, char *msg, size_t n);   /* attach/detach (a worker thread): 1 = done */
    void (*note)(HWND, const char *utf8);  /* a short note in the title */
    void (*guest_key)(int sc, int ext, int down);   /* one key event to the guest (a host-key combination's
                                                     * key-up; Host+W); NULL: none */
    const EngineCaps *caps;        /* what the VM's engine can do (core/engine.h): a command it cannot do is
                                    * greyed, its note says why, and its host-key chord only says so;
                                    * NULL: every capability */
    int view_fast;                 /* View > Fast view is checked (the engine shows it) */
} VmwOps;

static struct {
    const VmwOps *ops;
    HMENU bar;
    int fullscreen;
    int no_fullscreen;           /* seamless mode is on: full screen waits until it ends */
    LONG_PTR style;
    WINDOWPLACEMENT wp;
    DWORD fs_since;
    UiHostKeyState hk;
    uint8_t guest_held[2][256 / 8];   /* keys (E0, scan code) that went down to the guest and are not up yet */
    int always;                  /* -menu always: the bar stays */
    int tapped;                  /* the bar shows because of a tap: it hides when the menu is left */
    int shift;                   /* the window moved up by this to show the bar (on screen) */
    int shown_top;               /* ... to here */
    int resizing;                /* the window changes size for the bar: not the user's resize (vslop.c's WM_SIZE) */
    int in_loop;                 /* in the menu's modal loop */
    int loop_host;               /* the host key went down inside it (a tap there leaves the menu) */
    int eat_esc_up;              /* Esc hid the bar: its key-up is not the guest's either */
    HHOOK filter;                /* WH_MSGFILTER while in the menu's loop */
    HANDLE ll_thread;            /* the thread holding the WH_KEYBOARD_LL hook (Alt+Tab; -host-key win) */
    DWORD ll_tid;
    HWND volatile ll_win;        /* ... the window it hands the Windows key to (NULL: none) */
    volatile LONG ll_ok;         /* ... the hook is in place: the Windows key's state is ll_down, not GetKeyState() */
    volatile LONG ll_down;       /* ... the Windows key went down to us and is held (written by the hook's thread) */
    uint8_t ll_taken[256 / 8];   /* ... keys whose key-down went to us while it was held: their key-up does too
                                  * (the hook's thread only) */
    int (*trace)(void);          /* nonzero: -debug keys (vslop.c's keys_dbg); NULL: none */
    int hov, hov_shift;          /* Alt+Tab over the picture of a window that is not in front: Alt (and Shift)
                                  * are down for the guest (the hook's thread only) */
    uint8_t hov_taken[256 / 8];  /* ... and these keys went to it */
    int tab_host;                /* Input > Alt+Tab goes to the guest is off: Windows keeps it */
    DWORD hint_until;            /* GetTickCount(): the title's hint until then */
    /* tests (tests/test_vmwin_win.c) */
    int test_click;              /* the confirm dialog's button to click as it opens; 0: the user picks */
    int no_taskdialog;
    int no_keystate;             /* posted key messages: GetKeyState does not know the host key */
    int no_menuloop;             /* a tap shows the bar without entering the menu's loop */
    int taps;                    /* taps that opened the menu (loop or pop-up) */
    int (*msgbox)(HWND, const wchar_t *, const wchar_t *, UINT);
    int asked;                   /* questions asked */
} vmw;

static int vmw_msgbox_real(HWND h, const wchar_t *t, const wchar_t *c, UINT f) { return MessageBoxW(h, t, c, f); }
static HMENU vmw_usb_menus[2];   /* Devices > USB devices: in the bar, in the pop-up (vmwin_usb_win.h) */
static HMENU vmw_disk_menus[2];  /* Devices > Detach disk: filled when it opens (vmw_disk_fill()) */
static HMENU vmw_mon_menus[2];   /* Devices > Monitors: filled when it opens (vmw_mon_fill()) */
static HMENU vmw_net_menus[2];   /* Devices > Network cable: filled when it opens (vmw_net_fill()) */

static HMENU vmw_grow_menus[2];  /* Devices > Grow disk: the same (vmw_grow_fill()) */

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
    vmw_item(m, VMC_CPUS, L"CP&Us...");
    vmw_item(m, VMC_MEMORY, L"&Memory...");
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
    vmw_item(m, VMC_LOCK, L"&Lock the guest");
    vmw_item(m, VMC_TAB_GUEST, L"&Alt+Tab goes to the guest");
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
    vmw_item(m, VMC_CD_INSERT, L"&Insert disc...");
    vmw_item(m, VMC_CD_TOOLS, L"&Guest Tools CD");
    vmw_item(m, VMC_CD_EJECT, L"&Eject CD");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_DISK_ATTACH, L"Attach &disk...");
    {
        HMENU d = CreatePopupMenu();
        AppendMenuW(d, MF_STRING | MF_GRAYED, VMW_ID(VMC_DISK_DETACH0), L"...");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)d, L"De&tach disk");
        vmw_disk_menus[bar ? 0 : 1] = d;
        HMENU c = CreatePopupMenu();
        AppendMenuW(c, MF_STRING | MF_GRAYED, VMW_ID(VMC_NET_CABLE0), L"...");
        AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        AppendMenuW(m, MF_POPUP, (UINT_PTR)c, L"&Network cable");
        vmw_net_menus[bar ? 0 : 1] = c;
    }
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_MIC, L"&Microphone");
    {
        HMENU d = CreatePopupMenu();
        AppendMenuW(d, MF_STRING | MF_GRAYED, VMW_ID(VMC_MONITOR0), L"...");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)d, L"&Monitors");
        vmw_mon_menus[bar ? 0 : 1] = d;
    }
    {
        HMENU g = CreatePopupMenu();
        AppendMenuW(g, MF_STRING | MF_GRAYED, VMW_ID(VMC_DISK_GROW0), L"...");
        AppendMenuW(m, MF_POPUP, (UINT_PTR)g, L"Gro&w disk");
        vmw_grow_menus[bar ? 0 : 1] = g;
    }
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&Devices");

    m = CreatePopupMenu();
    vmw_item(m, VMC_FULLSCREEN, L"&Full screen");
    vmw_item(m, VMC_FIT, L"Fit the &window to the guest screen");
    vmw_item(m, VMC_SEAMLESS, L"Sea&mless mode");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    vmw_item(m, VMC_VIEW_FAST, L"Fast &view");
    vmw_item(m, VMC_VIEW_RDP, L"&Boot view (RDP)");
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

/* "Memory... (not with -engine hcs yet)": why an item is greyed, once, and
 * only if its text gives no reason already */
static void vmw_item_why(HMENU m, int cmd, const char *why)
{
    wchar_t o[360] = L"", t[360], w[160];
    if (!why || GetMenuStringW(m, VMW_ID(cmd), o, 360, MF_BYCOMMAND) <= 0) return;
    _snwprintf(w, 159, L"%hs", why);
    w[159] = 0;
    wchar_t *more = wcsstr(w, L" (");   /* the long version is vmw_engine_note()'s */
    if (more) *more = 0;
    if (wcsstr(o, w) || wcsstr(o, L"(this VM has no")) return;
    wchar_t *k = wcschr(o, L'\t');   /* its key is no use while it is greyed */
    if (k) *k = 0;
    _snwprintf(t, 359, L"%ls (%ls)", o, w);
    t[359] = 0;
    ModifyMenuW(m, VMW_ID(cmd), MF_BYCOMMAND | MF_STRING | MF_GRAYED, VMW_ID(cmd), t);
}

/* Checks and greyed items, from the machine's state (WM_INITMENUPOPUP) */
static void vmw_menu_text(const char *utf8, wchar_t *out, int n);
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
    VMW_EN(VMC_SEND_FILES, s.agent && s.agent_files);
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
    {
        int fast = vmw.ops && vmw.ops->view_fast;
        VMW_CK(VMC_VIEW_FAST, fast);
        VMW_CK(VMC_VIEW_RDP, !fast && vmw.ops && vmw.ops->caps && engine_can(vmw.ops->caps, ECAP_DISPLAY_SWITCH));
    }
    VMW_EN(VMC_FULLSCREEN, !s.seamless);
    VMW_CK(VMC_SEAMLESS, s.seamless);
    VMW_CK(VMC_TAB_GUEST, !vmw.tab_host);
    VMW_EN(VMC_SEAMLESS, s.seamless || s.seamless_ok);
    VMW_EN(VMC_DISK_ATTACH, s.disk_attach && !s.crashed);
    VMW_EN(VMC_CD_EJECT, s.cdrom);
    VMW_EN(VMC_CD_INSERT, s.cdrom);
    {   /* without a CD drive (-cd-drive off) the item says why it is greyed (none is added while the VM runs) */
        wchar_t t[160];
        const char *k = ui_hostkey_of(VMC_CD_TOOLS);
        _snwprintf(t, 159, L"%ls%ls%hs", s.tools_next ? L"&Guest Tools CD (from the VM's next start)" :
                   s.cdrom ? L"&Guest Tools CD" : L"&Guest Tools CD (this VM has no CD drive)",
                   *k ? L"\t" : L"", k);
        t[159] = 0;
        ModifyMenuW(m, VMW_ID(VMC_CD_TOOLS), MF_BYCOMMAND | MF_STRING | (s.cdrom || s.tools_next ? 0 : MF_GRAYED), VMW_ID(VMC_CD_TOOLS), t);
        VMW_CK(VMC_CD_TOOLS, s.tools);
    }
    {   /* ticked while the guest may hear this computer's microphone; without a sound card greyed, saying why */
        const wchar_t *t = !s.audio ? L"&Microphone (this VM has no sound card)"
                         : s.mic ? L"&Microphone (on: the guest hears this computer's while it records)" : L"&Microphone";
        ModifyMenuW(m, VMW_ID(VMC_MIC), MF_BYCOMMAND | MF_STRING | (s.audio ? 0 : MF_GRAYED), VMW_ID(VMC_MIC), t);
        VMW_CK(VMC_MIC, s.audio && s.mic);
    }
    /* last: what the engine cannot do is greyed whatever the state says */
    if (vmw.ops && vmw.ops->caps)
        for (int c = 1; c < VMC_COUNT; c++) {
            const char *why = NULL;
            if (ui_cmd_allowed(vmw.ops->caps, c, &why)) continue;
            vmw_item_why(m, c, why);
            VMW_EN(c, 0);
        }
#undef VMW_EN
#undef VMW_CK
}

/* A note for a command the engine cannot do: "Reset: Hyper-V's ..." */
static void vmw_engine_note(HWND h, int cmd)
{
    const char *why = NULL;
    if (!vmw.ops || !vmw.ops->note || ui_cmd_allowed(vmw.ops->caps, cmd, &why) || !why) return;
    char t[200];
    snprintf(t, sizeof t, "not available: %s", why);
    vmw.ops->note(h, t);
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

/* Devices > Network cable, as it opens: one item per card, ticked while its
 * cable is in; a click plugs or pulls it (VMC_NET_CABLE0 + card) */
static void vmw_net_fill(HMENU m)
{
    while (GetMenuItemCount(m) > 0) DeleteMenu(m, 0, MF_BYPOSITION);
    VmwState s;
    memset(&s, 0, sizeof s);
    if (vmw.ops && vmw.ops->state) vmw.ops->state(&s);
    for (int i = 0; i < s.ncard && i < 4; i++) {
        wchar_t w[80], t[120];
        if (!MultiByteToWideChar(CP_UTF8, 0, s.card_what[i], -1, w, 80)) w[0] = 0;
        _snwprintf(t, 119, L"Card &%d (%ls)", i + 1, w);
        t[119] = 0;
        AppendMenuW(m, MF_STRING | (s.card_up[i] ? MF_CHECKED : 0) | (s.crashed ? MF_GRAYED : 0), VMW_ID(VMC_NET_CABLE0 + i), t);
    }
    int can = !(vmw.ops && vmw.ops->caps) || engine_can(vmw.ops->caps, ECAP_NET_CABLE);
    if (!s.ncard) AppendMenuW(m, MF_STRING | MF_GRAYED, VMW_ID(VMC_NET_CABLE0),
                              can ? L"(this VM has no network card)" : L"(not with this VM's engine yet)");
}
/* Devices > Monitors, as it opens: monitors 2..N, each ticked while it is
 * connected; clicking one connects or disconnects it (its window's X
 * disconnects it too). Monitor 1 is the main window and always connected. */
static void vmw_mon_fill(HMENU m)
{
    while (GetMenuItemCount(m) > 0) DeleteMenu(m, 0, MF_BYPOSITION);
    VmwState s;
    memset(&s, 0, sizeof s);
    if (vmw.ops && vmw.ops->state) vmw.ops->state(&s);
    AppendMenuW(m, MF_STRING | MF_GRAYED | MF_CHECKED, VMW_ID(VMC_MONITOR0), L"Monitor 1 (this window)");
    for (int k = 1; k < s.monitors && k < 4; k++) {
        wchar_t t[64];
        _snwprintf(t, 63, L"Monitor &%d", k + 1);
        t[63] = 0;
        AppendMenuW(m, MF_STRING | (s.monitor_on[k] ? MF_CHECKED : 0) | (s.crashed ? MF_GRAYED : 0), VMW_ID(VMC_MONITOR0 + k), t);
    }
    int can = !(vmw.ops && vmw.ops->caps) || engine_can(vmw.ops->caps, ECAP_MONITORS);
    if (s.monitors < 2)
        AppendMenuW(m, MF_STRING | MF_GRAYED, VMW_ID(VMC_MONITOR0 + 1),
                    can ? L"(one monitor: more with -monitors, or Settings > Display)" : L"(this VM's engine shows one monitor)");
}
/* A menu item's text from outside (a file name): no accelerator, no tab */
static void vmw_menu_text(const char *utf8, wchar_t *out, int n)
{
    wchar_t w[260];
    int o = 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, 260)) w[0] = 0;
    for (int i = 0; w[i] && o < n - 2; i++) {
        if (w[i] == L'&') out[o++] = L'&';
        out[o++] = w[i] < 0x20 ? L'?' : w[i];
    }
    out[o] = 0;
}

/* Devices > Grow disk, as it opens: every hard disk, those that cannot
 * grow while the VM runs greyed, saying why */
static void vmw_grow_fill(HMENU m)
{
    while (GetMenuItemCount(m) > 0) DeleteMenu(m, 0, MF_BYPOSITION);
    VmwState s;
    const char *why = NULL;
    wchar_t t[300];
    memset(&s, 0, sizeof s);
    if (!ui_cmd_allowed(vmw.ops ? vmw.ops->caps : NULL, VMC_DISK_GROW0, &why)) {
        vmw_menu_text(why ? why : "not with this engine", t, 300);
        AppendMenuW(m, MF_STRING | MF_GRAYED, VMW_ID(VMC_DISK_GROW0), t);
        return;
    }
    if (vmw.ops && vmw.ops->state) vmw.ops->state(&s);
    for (int i = 0; i < s.ngrow && i < VMC_DISK_GROWS; i++) {
        vmw_menu_text(s.grow_text[i], t, 296);
        if (s.grow_ok[i]) wcscat(t, L"...");
        AppendMenuW(m, MF_STRING | (s.crashed || !s.grow_ok[i] ? MF_GRAYED : 0), VMW_ID(VMC_DISK_GROW0 + i), t);
    }
    if (!s.ngrow) AppendMenuW(m, MF_STRING | MF_GRAYED, VMW_ID(VMC_DISK_GROW0), L"(this VM has no hard disk)");
}

/* MENU: UI_MENU_AUTO (the bar hidden until a tap) or UI_MENU_ALWAYS. The
 * window should have been made for that: AdjustWindowRect(..., always). */
static void vmw_llkey_set(HWND h, int on);
static void vmwin_init(HWND h, const VmwOps *ops, int menu)
{
    vmw.ops = ops;
    vmw_llkey_set(h, 1);   /* Alt+Tab; -host-key win: the Windows key */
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
                   L"again hides it. It also releases a captured mouse.\n\nIn seamless mode, %hs + dragging "
                   L"with the left button moves the guest's windows together.\n\nEvery other key goes to the guest: F11, "
                   L"F12, Alt, Alt+F4, Ctrl+Shift+V and the like. Alt and F10 do not open this window's menu.\n"
                   L"Click the picture to capture the mouse (not needed once the guest has a USB or virtio tablet).",
                   UI_HOSTKEY_NAME, UI_HOSTKEY_NAME, UI_HOSTKEY_NAME);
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
    if (!on == !vmw.fullscreen || (on && vmw.no_fullscreen)) return;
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
    if (!ui_cmd_allowed(vmw.ops ? vmw.ops->caps : NULL, cmd, NULL)) { vmw_engine_note(h, cmd); return 1; }   /* a chord */
    if (ui_cmd_asks(cmd) && !vmwin_confirm(h, cmd)) return 1;
    switch (cmd) {
    case VMC_FULLSCREEN: vmwin_fullscreen(h, !vmw.fullscreen); break;
    case VMC_SHORTCUTS: vmwin_shortcuts(h); break;
    case VMC_ABOUT: vmwin_about(h); break;
    case VMC_TAB_GUEST: vmw.tab_host = !vmw.tab_host; break;   /* until the VM ends */
    case VMC_MENU:
        if (vmw.ops && vmw.ops->cmd) vmw.ops->cmd(h, VMC_RELEASE_MOUSE);
        vmwin_popup(h);
        break;
    case VMC_CLOSE: PostMessageW(h, WM_SYSCOMMAND, SC_CLOSE, 0); break;   /* as the X: close_win.h asks */
    default: if (vmw.ops && vmw.ops->cmd) vmw.ops->cmd(h, cmd); break;
    }
    return 1;
}

/* A dialog or menu took the host key's key-up: it is not held any more */
static void vmw_host_stale(void)
{
    if (!vmw.hk.down || vmw.no_keystate || vmw_host_held()) return;
    if (vmw.trace && vmw.trace()) fprintf(stderr, "keys: the host key is not held any more: the chord is forgotten\n");
    vmw.hk.down = vmw.hk.held = vmw.hk.swallow = 0;
}
/* A mouse button pressed with the host key: 1, and letting the key go is no
 * tap (ui_hostkey_click()). A host key pressed while another window had the
 * focus counts too, but for the Windows key: Windows saw that one go down
 * and opens its Start menu when it comes up. */
static int vmw_host_click(void)
{
    int held = 0;
    vmw_host_stale();
    if (!vmw.no_keystate && vmw_host_vk() != VK_LWIN)
        held = (GetAsyncKeyState(vmw_host_vk()) & 0x8000) &&
               (!ui_hostkey_def()->sdl2 || (GetAsyncKeyState(VK_RSHIFT) & 0x8000));   /* the one combination: + Right Shift */
    return ui_hostkey_click(&vmw.hk, held);
}

/* ---- the host key: 1 = the key is ours (not the guest's) */
static int vmwin_key(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m != WM_KEYDOWN && m != WM_SYSKEYDOWN && m != WM_KEYUP && m != WM_SYSKEYUP) return 0;
    int down = m == WM_KEYDOWN || m == WM_SYSKEYDOWN, ext = (int)((l >> 24) & 1);
    int host = vmw_is_host(l);
    if (!host) vmw_host_stale();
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
        vmw.guest_held[e & 1][(sc & 0xFF) >> 3] &= (uint8_t)~(1u << (sc & 7));
        return 1;
    }
    if (r == VMC_RELEASE_MOUSE) vmwin_tap(h);
    else if (r > 0) PostMessageW(h, WM_COMMAND, (WPARAM)VMW_ID(r), 0);
    return 1;
}

/* ---- moving a window by its title bar
 * Windows moves a window in a modal loop inside DefWindowProc
 * (WM_ENTERSIZEMOVE ... WM_EXITSIZEMOVE), sending WM_MOVING with the
 * rectangle for each step of the mouse. On the owner's Windows 11 the VM
 * window stayed put and jumped to the new place on release, while other
 * windows moved live (2026-12-28). So the window moves itself to each
 * WM_MOVING's rectangle at once (SetWindowPos), whether Windows would
 * have moved it live, later, or only at the end: the step that is already
 * there is a no-op, and WM_MOVING goes on to DefWindowProc unchanged.
 * vmw_mv.active (any window of this thread in the loop; the frame thread
 * reads it) makes the picture's repaints rarer and cheaper meanwhile
 * (vslop.c's paint_step(), render_fb()), so the window thread stays free
 * for the loop. A resize (WM_SIZING) is left to Windows. Used by the VM
 * window and the monitor windows; tested in tests/test_vmwin_win.c. */
static struct {
    volatile LONG active;        /* nonzero: in a move/size loop */
    DWORD since;                 /* GetTickCount() at WM_ENTERSIZEMOVE */
    unsigned moving, applied;    /* WM_MOVING seen, and moved by us, in this loop (VSLOP_DEBUG=frame) */
} vmw_mv;
/* From a window procedure: never handles the message (the caller goes on
 * to DefWindowProc). */
static void vmw_move_msg(HWND h, UINT m, LPARAM l)
{
    switch (m) {
    case WM_ENTERSIZEMOVE:
        InterlockedIncrement(&vmw_mv.active);
        vmw_mv.since = GetTickCount();
        vmw_mv.moving = vmw_mv.applied = 0;
        break;
    case WM_EXITSIZEMOVE:
        if (vmw_mv.active > 0) InterlockedDecrement(&vmw_mv.active);
        break;
    case WM_MOVING: {
        const RECT *r = (const RECT *)l;
        RECT now;
        vmw_mv.moving++;
        if (r && GetWindowRect(h, &now) && (now.left != r->left || now.top != r->top) &&
            SetWindowPos(h, NULL, r->left, r->top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER))
            vmw_mv.applied++;
        break; }
    }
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
 * Win+L and Ctrl+Alt+Del cannot be taken (Windows keeps them).
 *
 * With any host key the hook also takes what would switch the host's
 * windows while this one is in front: the Tab and Esc of Alt+Tab, Alt+Esc
 * and Ctrl+Esc, posted the same way; Alt and Ctrl themselves come as
 * ordinary keys. Not in a menu, in seamless mode (the guest's windows are
 * among the host's) or with Input > Alt+Tab goes to the guest off. */
static int vmw_ll_switch(const KBDLLHOOKSTRUCT *k)
{
    if (vmw.tab_host || vmw.in_loop || vmw.no_fullscreen) return 0;
    if (k->flags & LLKHF_ALTDOWN) return k->vkCode == VK_TAB || k->vkCode == VK_ESCAPE;
    return k->vkCode == VK_ESCAPE && (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
}

/* One keyboard event as the hook sees it, FG: our window is in front.
 * 1 = taken (posted to the window), 0 = pass it on. The hook's thread
 * only (tests call it directly). */
static int vmw_ll_event(const KBDLLHOOKSTRUCT *k, int fg)
{
    HWND h = vmw.ll_win;
    if (!h || (k->flags & LLKHF_INJECTED)) return 0;
    int up = (k->flags & LLKHF_UP) != 0, win = vmw_host_vk() == VK_LWIN && (k->vkCode == VK_LWIN || k->vkCode == VK_RWIN);
    unsigned vk = k->vkCode & 0xFF;
    uint8_t bit = (uint8_t)(1u << (vk & 7));
    int taken = (vmw.ll_taken[vk >> 3] & bit) != 0;
    if (win ? !fg && !taken : !taken && !(fg && !up && (vmw.ll_down || vmw_ll_switch(k)))) {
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
/* ---- Alt+Tab with the pointer over the guest's picture while another
 * program is in front: it is the guest's as well, without a click (and the
 * other program stays in front). Alt went to that program, so the guest
 * first gets an Alt of its own, and its key-up when Alt is let go; until
 * then the other keys are the guest's (Tab again, the arrows). Alt and
 * Shift themselves still reach the host, which saw them go down. */
static int vmw_hover_wants(const KBDLLHOOKSTRUCT *k)   /* would this key start it */
{
    return !(k->flags & (LLKHF_INJECTED | LLKHF_UP)) && (k->flags & LLKHF_ALTDOWN) &&
           (k->vkCode == VK_TAB || k->vkCode == VK_ESCAPE) && vmw_ll_switch(k);
}
static int vmw_pointer_over(HWND h)   /* the picture of h or of one of the VM's monitor windows, not covered by another window */
{
    POINT p;
    RECT r;
    wchar_t c[32];
    HWND w, top;
    if (!GetCursorPos(&p) || !(w = WindowFromPoint(p)) || !(top = GetAncestor(w, GA_ROOT))) return 0;
    if (top != h) {
        DWORD pid = 0;
        GetWindowThreadProcessId(top, &pid);
        if (pid != GetCurrentProcessId() || !GetClassNameW(top, c, 32) || wcscmp(c, L"vslop-monitor")) return 0;
    }
    if (!GetClientRect(top, &r)) return 0;
    MapWindowPoints(top, NULL, (POINT *)&r, 2);
    return PtInRect(&r, p);
}
static void vmw_hover_post(HWND h, unsigned sc, int ext, int down, int mask)
{
    PostMessageW(h, VMW_MSG_HOVER, (WPARAM)(sc & 0xFF) | (WPARAM)(ext ? 0x100 : 0) | (WPARAM)(down ? 0x200 : 0) | (WPARAM)(mask ? 0x400 : 0), 0);
}
/* One event as the hook sees it; start: it may begin here (Alt+Tab, another
 * window in front, the pointer over the picture). 1 = taken. The hook's
 * thread only (tests call it directly). */
static int vmw_hover_event(HWND h, const KBDLLHOOKSTRUCT *k, int start)
{
    unsigned vk = k->vkCode & 0xFF;
    uint8_t bit = (uint8_t)(1u << (vk & 7)), *t = &vmw.hov_taken[vk >> 3];
    int up = (k->flags & LLKHF_UP) != 0, ext = (k->flags & LLKHF_EXTENDED) != 0;
    if (k->flags & LLKHF_INJECTED) return 0;
    if (up && (*t & bit)) {   /* also after Alt: a Tab let go last */
        *t &= (uint8_t)~bit;
        vmw_hover_post(h, k->scanCode, ext, 0, 0);
        return 1;
    }
    int alt = vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU, shift = vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT;
    if (vmw.hov && (alt ? up : !up && !(k->flags & LLKHF_ALTDOWN))) {   /* Alt let go (or its key-up was never seen) */
        if (vmw.hov_shift) vmw_hover_post(h, 0x2A, 0, 0, 0);
        vmw_hover_post(h, 0x38, 0, 0, 0);
        vmw.hov = vmw.hov_shift = 0;
        return 0;
    }
    if (!vmw.hov) {
        if (!start) return 0;
        vmw.hov = 1;
        vmw.hov_shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        vmw_hover_post(h, 0x38, 0, 1, 1);
        if (vmw.hov_shift) vmw_hover_post(h, 0x2A, 0, 1, 0);
    } else if (shift) {
        if (vmw.hov_shift == up) vmw_hover_post(h, 0x2A, 0, !up, 0);
        vmw.hov_shift = !up;
        return 0;
    }
    if (up || alt) return 0;   /* went down before this began: the host's */
    *t |= bit;
    vmw_hover_post(h, k->scanCode, ext, 1, 0);
    return 1;
}
/* VMW_MSG_HOVER, the window's thread */
static void vmw_hover_key(WPARAM w)
{
    if (vmw.ops && vmw.ops->guest_key) vmw.ops->guest_key((int)(w & 0xFF), (w & 0x100) != 0, (w & 0x200) != 0);
    if (!(w & 0x400)) return;
    /* the program in front saw Alt go down and will see it go up with
     * nothing between, which opens its menu: a key that means nothing
     * (an unassigned virtual key) goes between */
    INPUT in[2];
    memset(in, 0, sizeof in);
    in[0].type = in[1].type = INPUT_KEYBOARD;
    in[0].ki.wVk = in[1].ki.wVk = 0xE8;
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof *in);
}
static LRESULT CALLBACK vmw_llkey(int code, WPARAM w, LPARAM l)
{
    if (code == HC_ACTION && vmw.ll_win) {
        const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)l;
        HWND h = vmw.ll_win;
        if (h && vmw_hover_event(h, k, vmw_hover_wants(k) && GetForegroundWindow() != h && vmw_pointer_over(h))) return 1;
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
    /* no_keystate: the Hyper-V engine's window, which has a hook of its own (and tests) */
    on = on && h && (!vmw.no_keystate || !strcmp(ui_hostkey_def()->opt, "win"));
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

/* ---- the keys the guest holds down. Their key-up goes elsewhere when the
 * focus leaves (Alt+Tab) or a menu takes the keyboard: the guest would
 * keep Alt, Ctrl or the Windows key down, and every letter be a shortcut. */
static void vmw_guest_note(UINT m, LPARAM l)
{
    unsigned sc = (unsigned)((l >> 16) & 0xFF), e = (unsigned)((l >> 24) & 1);
    if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) vmw.guest_held[e][sc >> 3] |= (uint8_t)(1u << (sc & 7));
    else if (m == WM_KEYUP || m == WM_SYSKEYUP) vmw.guest_held[e][sc >> 3] &= (uint8_t)~(1u << (sc & 7));
}
static void vmw_guest_release(void)
{
    for (int e = 0; e < 2; e++)
        for (int sc = 0; sc < 256; sc++) {
            if (!(vmw.guest_held[e][sc >> 3] & (1u << (sc & 7)))) continue;
            if (vmw.ops && vmw.ops->guest_key) vmw.ops->guest_key(sc, e, 0);
            if (vmw.trace && vmw.trace()) fprintf(stderr, "keys: scan %02X%s let go for the guest\n", (unsigned)sc, e ? " E0" : "");
        }
    memset(vmw.guest_held, 0, sizeof vmw.guest_held);
}

/* From the window procedure, first (after close_win.h's): 1 = handled
 * (*res is the result) */
static int vmwin_msg(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *res)
{
    *res = 0;
    vmw_move_msg(h, m, l);   /* never handled: on to DefWindowProc */
    if (vmwin_key(h, m, w, l)) return 1;
    if (m == WM_KEYUP && w == VK_ESCAPE && vmw.eat_esc_up) { vmw.eat_esc_up = 0; return 1; }
    if (vmw.tapped && !vmw.in_loop) {   /* the bar shows outside the menu's loop: Esc or a click hides it */
        if (m == WM_KEYDOWN && w == VK_ESCAPE) { vmwin_untap(h); vmw.eat_esc_up = 1; return 1; }
        if (m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN) { vmwin_untap(h); return 1; }
    }
    vmw_guest_note(m, l);
    switch (m) {
    case WM_ENTERMENULOOP:
        vmw_guest_release();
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
        else if ((HMENU)w == vmw_mon_menus[0] || (HMENU)w == vmw_mon_menus[1]) vmw_mon_fill((HMENU)w);
        else if ((HMENU)w == vmw_net_menus[0] || (HMENU)w == vmw_net_menus[1]) vmw_net_fill((HMENU)w);
        else if ((HMENU)w == vmw_grow_menus[0] || (HMENU)w == vmw_grow_menus[1]) vmw_grow_fill((HMENU)w);
        else vmwin_update((HMENU)w);
        return 1;
    case WM_MENUSELECT:   /* a greyed item the engine cannot do: its reason in the title */
        if (!(HIWORD(w) & MF_POPUP) && HIWORD(w) != 0xFFFF) vmw_engine_note(h, (int)LOWORD(w) - VMW_ID0);
        return 0;
    case VMW_MSG_HOVER: vmw_hover_key(w); return 1;
    case VMW_MSG_USB_DONE: vmwu_done(h, (int)w); return 1;
    case WM_TIMER:
        if (w != VMW_TIMER_HINT) return 0;
        KillTimer(h, VMW_TIMER_HINT);
        InvalidateRect(h, NULL, FALSE);
        return 1;
    case WM_KILLFOCUS: ui_hostkey_reset(&vmw.hk); vmw_guest_release(); return 0;   /* and on to the window's own */
    case WM_DESTROY: vmw_llkey_set(h, 0); return 0;
    }
    return 0;
}

#endif /* VSLOP_VMWIN_WIN_H */
