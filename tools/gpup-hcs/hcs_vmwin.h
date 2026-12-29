// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * hcs_vmwin.h - run 18 (docs/GPUP_PLAN.md 5.24): the Hyper-V engine's
 * window gets vslop's VM window menus and host key. Labels, order, the
 * host key (Right Ctrl, src/ui_vmwin.h ui_hostkey_defs[]) and its
 * shortcuts are vslop's own (src/ui_vmwin.h, src/vmwin_win.h vmwin_build):
 * Machine / Input / Devices / View / Help, "Host key: Right Ctrl" on the
 * right. As in vslop the bar is hidden; the host key tapped alone shows it
 * (or releases a captured mouse), host key+Home shows it as a pop-up.
 *
 * What the engine cannot do is greyed, and the title says why while the
 * item is highlighted: Reset (HCS has no reset call), Save state and
 * snapshots (a VM with a GPU partition cannot be saved), Devices and
 * recording (not yet), typing layouts (keys go as scan codes: the guest's
 * own layout applies). Engine extras: Input > Lock the guest (host key+L;
 * Win+L locks the host, Windows lets no program stop it), View > Automatic
 * / Fast view / Boot view (RDP).
 *
 * The Machine commands go to gpup_hcs_probe, which owns the compute system,
 * over its pipe (--machine-pipe): pause, resume, shutdown, poweroff. This
 * file only uses the window's globals through the few functions at its top,
 * so it can move into vslop.exe next to vmwin_win.h.
 * Included by gpup_hcs_fastview.c after its globals.
 */
#ifndef GPUP_HCS_VMWIN_H
#define GPUP_HCS_VMWIN_H
#include "../../src/ui_vmwin.h"
#include <io.h>
#include <fcntl.h>
/* a file for writing through CreateFile (no CRT creation mode; this user's
 * default access), as a stdio stream; append: at its end, kept */
static FILE *hm_wopen(const wchar_t *path, int append)
{
    HANDLE h = CreateFileW(path, append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, NULL, append ? OPEN_ALWAYS : CREATE_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    int fd = _open_osfhandle((intptr_t)h, append ? _O_APPEND : 0);
    if (fd < 0) { CloseHandle(h); return NULL; }
    FILE *f = _fdopen(fd, append ? "ab" : "wb");
    if (!f) _close(fd);
    return f;
}

#define HM_ID0 0x2000
#define HM_ID(c) (HM_ID0 + (c))
#define HM_LOCK 0x2100
#define HM_VIEW_AUTO 0x2101
#define HM_VIEW_FAST 0x2102
#define HM_VIEW_RDP 0x2103
#define HM_HOSTKEY 0x2104
#define HM_USB 0x2105
#define HM_DETACH 0x2106
#define WM_APP_CMD (WM_APP + 20)

static HMENU g_bar;
static int g_paused, g_full;
static LONG g_saved_style;
static WINDOWPLACEMENT g_saved_wp;
static const wchar_t *g_machine_pipe, *g_vm_dir;
static UiHostKeyState g_hk;
static wchar_t g_hint[200];
static ULONGLONG g_hint_until;
static void update_title(void);
static void send_view(void);
static void mode_tick(void);
static void rel_leave(const char *why);
static int send_msg(uint32_t type, const void *p, uint32_t n);

static void hm_item(HMENU m, int cmd, const wchar_t *text)
{
    wchar_t t[160];
    const char *k = ui_hostkey_of(cmd);
    if (*k)
        _snwprintf(t, 159, L"%ls\t%hs", text, k);
    else
        _snwprintf(t, 159, L"%ls", text);
    t[159] = 0;
    AppendMenuW(m, MF_STRING, HM_ID(cmd), t);
}

/* vslop's five menus (src/vmwin_win.h vmwin_build), the same labels */
static void hm_build(HMENU parent, int bar)
{
    wchar_t t[80];
    HMENU m = CreatePopupMenu();
    hm_item(m, VMC_PAUSE, L"&Pause");
    hm_item(m, VMC_RESET, L"&Reset...");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    hm_item(m, VMC_POWER_BUTTON, L"Press the power &button (shut down)");
    hm_item(m, VMC_POWEROFF, L"Power &off...");
    hm_item(m, VMC_SAVESTATE, L"Sa&ve state and power off");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    hm_item(m, VMC_SNAP_SAVE, L"&Save snapshot");
    hm_item(m, VMC_SNAP_LOAD, L"&Load snapshot...");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    hm_item(m, VMC_CLOSE, L"&Close...");
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&Machine");

    m = CreatePopupMenu();
    hm_item(m, VMC_CAD, L"Send Ctrl+Alt+&Del");
    hm_item(m, VMC_PASTE, L"&Type the clipboard's text");
    hm_item(m, VMC_SEND_WIN, L"Send the &Windows key");
    _snwprintf(t, 79, L"&Lock the guest\t%hs+L", UI_HOSTKEY_NAME);
    t[79] = 0;
    AppendMenuW(m, MF_STRING, HM_LOCK, t);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    hm_item(m, VMC_KBD_US, L"Typing layout: &US");
    hm_item(m, VMC_KBD_FI, L"Typing layout: &Finnish/Swedish");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    hm_item(m, VMC_RELEASE_MOUSE, L"&Release the mouse");
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&Input");

    m = CreatePopupMenu();
    HMENU u = CreatePopupMenu();
    AppendMenuW(u, MF_STRING | MF_GRAYED, HM_USB, L"...");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)u, L"&USB devices");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    hm_item(m, VMC_SEND_FILES, L"&Send files to the guest...");
    hm_item(m, VMC_RECEIVED, L"Open &received files");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    hm_item(m, VMC_CD_TOOLS, L"Insert &Guest Tools CD");
    hm_item(m, VMC_CD_EJECT, L"&Eject CD");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    hm_item(m, VMC_DISK_ATTACH, L"Attach &disk...");
    HMENU d = CreatePopupMenu();
    AppendMenuW(d, MF_STRING | MF_GRAYED, HM_DETACH, L"...");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)d, L"De&tach disk");
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&Devices");

    m = CreatePopupMenu();
    hm_item(m, VMC_FULLSCREEN, L"&Full screen");
    hm_item(m, VMC_FIT, L"Fit the &window to the guest screen");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    hm_item(m, VMC_SCREENSHOT, L"Save a &screenshot");
    hm_item(m, VMC_RECORD, L"Start &recording (screen and sound)");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, HM_VIEW_AUTO, L"&Automatic: the fast view when it is up");
    AppendMenuW(m, MF_STRING, HM_VIEW_FAST, L"F&ast view\tCtrl+Alt+F");
    AppendMenuW(m, MF_STRING, HM_VIEW_RDP, L"&Boot view (RDP)\tCtrl+Alt+F");
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&View");

    m = CreatePopupMenu();
    hm_item(m, VMC_SHORTCUTS, L"&Keyboard shortcuts...");
    hm_item(m, VMC_WEBSITE, L"Project &website");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    hm_item(m, VMC_ABOUT, L"&About vslop...");
    AppendMenuW(parent, MF_POPUP, (UINT_PTR)m, L"&Help");

    if (bar) {
        _snwprintf(t, 79, L"Host key: %hs", UI_HOSTKEY_NAME);
        t[79] = 0;
        AppendMenuW(parent, MF_STRING | MF_GRAYED | MF_RIGHTJUSTIFY, HM_HOSTKEY, t);
    }
}

/* why an item is greyed, or NULL */
static const wchar_t *hm_reason(UINT id)
{
    int c = (int)id - HM_ID0;
    if (id == HM_USB || id == HM_DETACH)
        c = VMC_SEND_FILES;
    switch (c) {
    case VMC_RESET:
        return L"Reset: the Hyper-V engine has no reset; press the power button and start the VM again";
    case VMC_SAVESTATE:
    case VMC_SNAP_SAVE:
    case VMC_SNAP_LOAD:
        return L"A VM with a GPU partition cannot be saved: no saved state, no snapshots (Hyper-V refuses)";
    case VMC_KBD_US:
    case VMC_KBD_FI:
        return L"Keys go to the guest as scan codes: the guest's own typing layout applies";
    case VMC_SEND_FILES:
    case VMC_RECEIVED:
    case VMC_CD_TOOLS:
    case VMC_CD_EJECT:
    case VMC_DISK_ATTACH:
        return L"Devices: not yet with the Hyper-V engine";
    case VMC_RECORD:
        return L"Recording: not yet with the Hyper-V engine";
    case VMC_PAUSE:
    case VMC_POWER_BUTTON:
    case VMC_POWEROFF:
        return g_machine_pipe ? NULL : L"No connection to the VM's process (started without --machine-pipe)";
    }
    return NULL;
}

static void hm_update(HMENU m)
{
    static const int cmds[] = {VMC_PAUSE, VMC_RESET, VMC_POWER_BUTTON, VMC_POWEROFF, VMC_SAVESTATE, VMC_SNAP_SAVE,
                               VMC_SNAP_LOAD, VMC_KBD_US, VMC_KBD_FI, VMC_SEND_FILES, VMC_RECEIVED, VMC_CD_TOOLS,
                               VMC_CD_EJECT, VMC_DISK_ATTACH, VMC_RECORD, VMC_SCREENSHOT};
    for (size_t i = 0; i < sizeof cmds / sizeof cmds[0]; i++) {
        int off = hm_reason((UINT)HM_ID(cmds[i])) != NULL || (cmds[i] == VMC_SCREENSHOT && !g_fb);
        EnableMenuItem(m, HM_ID(cmds[i]), MF_BYCOMMAND | (off ? MF_GRAYED : MF_ENABLED));
    }
    CheckMenuItem(m, HM_ID(VMC_PAUSE), MF_BYCOMMAND | (g_paused ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuItem(m, HM_ID(VMC_FULLSCREEN), MF_BYCOMMAND | (g_full ? MF_CHECKED : MF_UNCHECKED));
    CheckMenuRadioItem(m, HM_VIEW_AUTO, HM_VIEW_RDP,
                       g_manual == 0 ? HM_VIEW_AUTO : g_manual == 1 ? HM_VIEW_FAST : HM_VIEW_RDP, MF_BYCOMMAND);
}

/* a line to gpup_hcs_probe; 1 when it answered "ok" */
static int hm_machine(const char *cmd)
{
    if (!g_machine_pipe)
        return 0;
    HANDLE p = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 3 && p == INVALID_HANDLE_VALUE; i++) {
        p = CreateFileW(g_machine_pipe, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (p == INVALID_HANDLE_VALUE && !WaitNamedPipeW(g_machine_pipe, 2000))
            break;
    }
    if (p == INVALID_HANDLE_VALUE) {
        logf_("machine %s: the VM's process does not answer (%lu)\n", cmd, (unsigned long)GetLastError());
        return 0;
    }
    DWORD mode = PIPE_READMODE_MESSAGE, n = 0;
    SetNamedPipeHandleState(p, &mode, NULL, NULL);
    char ans[64] = "";
    int ok = WriteFile(p, cmd, (DWORD)strlen(cmd), &n, NULL) && ReadFile(p, ans, sizeof ans - 1, &n, NULL);
    if (ok)
        ans[n] = 0;
    CloseHandle(p);
    logf_("machine %s: %s\n", cmd, ok ? ans : "no answer");
    return ok && !strcmp(ans, "ok");
}

static int hm_ask(const wchar_t *head, const wchar_t *text)
{
    wchar_t t[600];
    _snwprintf(t, 599, L"%ls\n\n%ls", head, text);
    t[599] = 0;
    return MessageBoxW(g_wnd, t, L"VirtualSlop", MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONWARNING) == IDOK;
}

static void hm_paste(void)
{
    if (!OpenClipboard(g_wnd))
        return;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    const wchar_t *t = h ? GlobalLock(h) : NULL;
    size_t n = t ? wcslen(t) : 0, sent = 0;
    if (n > 65536)
        n = 65536;
    for (size_t i = 0; i < n; i += 120) {
        size_t k = n - i < 120 ? n - i : 120;
        unsigned char b[240];
        for (size_t j = 0; j < k; j++) {
            b[2 * j] = (unsigned char)(t[i + j] & 0xff);
            b[2 * j + 1] = (unsigned char)(t[i + j] >> 8);
        }
        if (!send_msg(FV_TEXT, b, (uint32_t)(2 * k)))
            break;
        sent += k;
    }
    if (h)
        GlobalUnlock(h);
    CloseClipboard();
    logf_("typed the clipboard's text: %zu characters\n", sent);
}

/* ---- a PNG of the fast view's picture (stored deflate: no library) */
static uint32_t hm_crc(uint32_t c, const unsigned char *p, size_t n)
{
    static uint32_t tab[256];
    if (!tab[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++)
                v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            tab[i] = v;
        }
    c = ~c;
    while (n--)
        c = tab[(c ^ *p++) & 0xff] ^ (c >> 8);
    return ~c;
}
static void hm_be32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24), p[1] = (unsigned char)(v >> 16), p[2] = (unsigned char)(v >> 8),
    p[3] = (unsigned char)v;
}
static int hm_chunk(FILE *f, const char *type, const unsigned char *d, size_t n)
{
    unsigned char h[8];
    hm_be32(h, (uint32_t)n);
    memcpy(h + 4, type, 4);
    uint32_t c = hm_crc(0, h + 4, 4);
    c = hm_crc(c, d, n);
    unsigned char t[4];
    hm_be32(t, c);
    return fwrite(h, 1, 8, f) == 8 && (!n || fwrite(d, 1, n, f) == n) && fwrite(t, 1, 4, f) == 4;
}
static int hm_png(const wchar_t *path, const unsigned char *bgra, int w, int h)
{
    size_t row = (size_t)w * 3 + 1, raw = row * (size_t)h;
    size_t nblk = raw / 65535 + 1, zn = 2 + raw + nblk * 5 + 4;
    unsigned char *z = malloc(zn), *r = malloc(row);
    FILE *f = hm_wopen(path, 0);
    int ok = z && r && f;
    if (ok) {
        size_t o = 0, left = raw, blk = 0;
        uint32_t a = 1, b = 0;
        z[o++] = 0x78, z[o++] = 0x01;
        for (int y = 0; y < h; y++) {
            r[0] = 0;
            const unsigned char *s = bgra + (size_t)y * (size_t)w * 4;
            for (int x = 0; x < w; x++)
                r[1 + 3 * x] = s[4 * x + 2], r[2 + 3 * x] = s[4 * x + 1], r[3 + 3 * x] = s[4 * x];
            for (size_t i = 0; i < row; i++) {
                if (!blk) { /* a stored block's header */
                    blk = left < 65535 ? left : 65535;
                    z[o++] = left == blk ? 1 : 0;
                    z[o++] = (unsigned char)blk, z[o++] = (unsigned char)(blk >> 8);
                    z[o++] = (unsigned char)~blk, z[o++] = (unsigned char)(~blk >> 8);
                }
                z[o++] = r[i];
                a = (a + r[i]) % 65521u, b = (b + a) % 65521u;
                blk--, left--;
            }
        }
        hm_be32(z + o, (b << 16) | a);
        o += 4;
        unsigned char ih[13];
        hm_be32(ih, (uint32_t)w), hm_be32(ih + 4, (uint32_t)h);
        ih[8] = 8, ih[9] = 2, ih[10] = ih[11] = ih[12] = 0;
        static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
        ok = fwrite(sig, 1, 8, f) == 8 && hm_chunk(f, "IHDR", ih, 13) && hm_chunk(f, "IDAT", z, o) &&
             hm_chunk(f, "IEND", NULL, 0);
    }
    if (f && fclose(f))
        ok = 0;
    free(z);
    free(r);
    return ok;
}
static void hm_screenshot(void)
{
    wchar_t dir[MAX_PATH], path[MAX_PATH + 96];
    if (g_vm_dir) {
        wcsncpy(dir, g_vm_dir, MAX_PATH - 16);
        dir[MAX_PATH - 16] = 0;
    } else {
        DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH - 16);
        dir[n < MAX_PATH - 16 ? n : 0] = 0;
        wchar_t *s = wcsrchr(dir, L'\\');
        if (s)
            *s = 0;
    }
    wcscat(dir, L"\\screenshots");
    CreateDirectoryW(dir, NULL);
    SYSTEMTIME t;
    GetLocalTime(&t);
    _snwprintf(path, MAX_PATH + 95, L"%ls\\%ls-%04u%02u%02u-%02u%02u%02u.png", dir, g_name, t.wYear, t.wMonth,
               t.wDay, t.wHour, t.wMinute, t.wSecond);
    path[MAX_PATH + 95] = 0;
    EnterCriticalSection(&g_lock);
    int w = g_w, h = g_h, ok = 0;
    unsigned char *copy = g_fb && w > 0 && h > 0 ? malloc((size_t)w * h * 4) : NULL;
    if (copy)
        memcpy(copy, g_fb, (size_t)w * h * 4);
    LeaveCriticalSection(&g_lock);
    if (copy)
        ok = hm_png(path, copy, w, h);
    free(copy);
    logf_("screenshot %s: %ls\n", ok ? "saved" : "NOT saved", path);
    _snwprintf(g_hint, 199, ok ? L"screenshot saved: %ls" : L"screenshot NOT saved: %ls", path);
    g_hint[199] = 0;
    g_hint_until = GetTickCount64() + 5000;
    update_title();
}

static void hm_fullscreen(void)
{
    if (!g_full) {
        g_saved_wp.length = sizeof g_saved_wp;
        GetWindowPlacement(g_wnd, &g_saved_wp);
        g_saved_style = GetWindowLongW(g_wnd, GWL_STYLE);
        MONITORINFO mi = {.cbSize = sizeof mi};
        GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetMenu(g_wnd, NULL);
        SetWindowLongW(g_wnd, GWL_STYLE, (g_saved_style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
        SetWindowPos(g_wnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        g_full = 1;
    } else {
        SetWindowLongW(g_wnd, GWL_STYLE, g_saved_style);
        SetWindowPlacement(g_wnd, &g_saved_wp);
        SetWindowPos(g_wnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        g_full = 0;
    }
}

static void hm_fit(void)
{
    int w = g_w, h = g_h;
    if (g_mode == 0 && g_rdp_res)
        swscanf(g_rdp_res, L"%dx%d", &w, &h);
    if (g_full || w <= 0 || h <= 0)
        return;
    RECT r = {0, 0, w, h};
    AdjustWindowRectEx(&r, (DWORD)GetWindowLongW(g_wnd, GWL_STYLE), GetMenu(g_wnd) != NULL,
                       (DWORD)GetWindowLongW(g_wnd, GWL_EXSTYLE));
    SetWindowPos(g_wnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
}

static void hm_shortcuts(void)
{
    wchar_t t[2048];
    size_t o = (size_t)_snwprintf(t, 2047, L"Hold %hs and press:\n\n", UI_HOSTKEY_NAME);
    for (int i = 0; i < UI_HOSTKEY_N && o < 1900; i++) {
        const wchar_t *why = hm_reason((UINT)HM_ID(ui_hostkey_keys[i].cmd)) ? L" (not with this engine)" : L"";
        o += (size_t)_snwprintf(t + o, 2047 - o, L"%hs\t%hs%ls\n", ui_hostkey_keys[i].name, ui_hostkey_keys[i].what,
                                why);
    }
    _snwprintf(t + o, 2047 - o,
               L"L\tLock the guest (Win+L locks this computer)\n\n%hs alone: release the mouse, or show the "
               L"menu\nCtrl+Alt+F: fast view / boot view (RDP)",
               UI_HOSTKEY_NAME);
    t[2047] = 0;
    MessageBoxW(g_wnd, t, L"VirtualSlop - keyboard shortcuts", MB_OK | MB_ICONINFORMATION);
}

static void hm_popup(void)
{
    HMENU m = CreatePopupMenu();
    hm_build(m, 0);
    hm_update(m);
    POINT p = {0, 0};
    ClientToScreen(g_wnd, &p);
    UINT id = (UINT)TrackPopupMenu(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, p.x, p.y, 0, g_wnd, NULL);
    DestroyMenu(m);
    if (id)
        PostMessageW(g_wnd, WM_COMMAND, id, 0);
}

static void hm_show_bar(void)
{
    if (g_full) {
        hm_popup();
        return;
    }
    if (!GetMenu(g_wnd))
        SetMenu(g_wnd, g_bar);
    PostMessageW(g_wnd, WM_SYSCOMMAND, SC_KEYMENU, 0);
}

static void hm_action(uint32_t what)
{
    struct fv_action a = {what, 0};
    logf_("to the guest: %s\n", what == 1 ? "Ctrl+Alt+Del" : what == 2 ? "lock" : "the Windows key");
    send_msg(FV_ACTION, &a, sizeof a);
}

static void hm_cmd(UINT id)
{
    const wchar_t *why = hm_reason(id);
    if (why) {
        MessageBoxW(g_wnd, why, L"VirtualSlop", MB_OK | MB_ICONINFORMATION);
        return;
    }
    switch (id) {
    case HM_LOCK:
        hm_action(2);
        return;
    case HM_VIEW_AUTO:
    case HM_VIEW_FAST:
    case HM_VIEW_RDP:
        g_manual = id == HM_VIEW_AUTO ? 0 : id == HM_VIEW_FAST ? 1 : 2;
        logf_("View menu: %s\n", g_manual == 0 ? "automatic" : g_manual == 1 ? "fast view" : "boot view (RDP)");
        send_view();
        mode_tick();
        update_title();
        return;
    }
    switch ((int)id - HM_ID0) {
    case VMC_PAUSE:
        if (hm_machine(g_paused ? "resume" : "pause"))
            g_paused = !g_paused;
        update_title();
        break;
    case VMC_POWER_BUTTON:
        hm_machine("shutdown");
        break;
    case VMC_POWEROFF:
        if (hm_ask(L"Turn the virtual machine off now?",
                   L"Like pulling the plug: anything the guest has not saved is lost. To let the guest shut "
                   L"itself down, use Machine > Press the power button."))
            hm_machine("poweroff");
        break;
    case VMC_CLOSE:
        PostMessageW(g_wnd, WM_CLOSE, 0, 0);
        break;
    case VMC_CAD:
        hm_action(1);
        break;
    case VMC_PASTE:
        hm_paste();
        break;
    case VMC_SEND_WIN:
        hm_action(3);
        break;
    case VMC_RELEASE_MOUSE:
        if (g_rel) {
            g_rel_released = 1;
            rel_leave(UI_HOSTKEY_NAME);
        }
        break;
    case VMC_FULLSCREEN:
        hm_fullscreen();
        break;
    case VMC_FIT:
        hm_fit();
        break;
    case VMC_SCREENSHOT:
        hm_screenshot();
        break;
    case VMC_SHORTCUTS:
        hm_shortcuts();
        break;
    case VMC_WEBSITE:
        ShellExecuteW(g_wnd, L"open", L"" UI_PROJECT_URL, NULL, NULL, SW_SHOWNORMAL);
        break;
    case VMC_ABOUT:
        MessageBoxW(g_wnd,
                    L"VirtualSlop " VSLOP_VERSION_NUM L"\n\nThis window: the Hyper-V engine with the host's GPU "
                    L"(GPU-P), a test build of the gpup-hcs research branch.",
                    L"About vslop", MB_OK | MB_ICONINFORMATION);
        break;
    case VMC_MENU:
        hm_popup();
        break;
    }
}

/* the host key, from the window's low-level keyboard hook: 1 = eaten */
static int hm_key(const KBDLLHOOKSTRUCT *k, int down)
{
    static uint8_t held[512 / 8];
    int ext = (k->flags & LLKHF_EXTENDED) != 0, sc = (int)(k->scanCode & 0xff), id = sc | (ext << 8);
    int is_host = ui_hostkey_is_sc(sc, ext);
    DWORD vk = k->vkCode;
    int key = (vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') ? (int)vk
              : vk == VK_DELETE                                    ? UIK_DEL
              : vk == VK_HOME                                      ? UIK_HOME
              : vk == VK_RETURN                                    ? UIK_ENTER
                                                                   : UIK_OTHER;
    uint8_t bit = (uint8_t)(1u << (id & 7));
    int repeat = down && (held[id >> 3] & bit);
    if (down)
        held[id >> 3] |= bit;
    else
        held[id >> 3] &= (uint8_t)~bit;
    if (g_hk.down && down && !repeat && !is_host && vk == 'L')
        PostMessageW(g_wnd, WM_COMMAND, HM_LOCK, 0);
    int r = ui_hostkey(&g_hk, is_host, key, id, down, repeat);
    if (r == UI_HK_PASS)
        return 0;
    if (r > 0)
        PostMessageW(g_wnd, WM_APP_CMD, (WPARAM)r, 0);
    return 1;
}
#endif
