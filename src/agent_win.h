/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * agent_win.h - the guest agent's parts of a Windows VM window: the
 * clipboard both ways, files sent from a file dialog, the received files'
 * folder (src/ctl/agent.c, docs/GUEST_AGENT.md). Header-only, as
 * vmwin_win.h: vslop.c's window (the native engine) and hcs_view_win.c's
 * (-engine hcs, the agent on its Hyper-V socket) both use it, so the two
 * engines' windows treat the guest's text and files the same way.
 *
 * Text is UTF-8 with LF line ends between vslop and the agents. The
 * caller decides when the clipboard moves (only while its window is
 * focused, docs/GUEST_AGENT.md); these do the moving. Window thread only.
 */
#ifndef VSLOP_AGENT_WIN_H
#define VSLOP_AGENT_WIN_H
#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include "ctl/agent.h"
#include "ctl/agent_proto.h"

#ifndef WM_CLIPBOARDUPDATE
#define WM_CLIPBOARDUPDATE 0x031D
#endif

/* Watch the host's clipboard (WM_CLIPBOARDUPDATE to h). Looked up: MinGW
 * declares it only for _WIN32_WINNT >= 0x0600. */
static void agw_clip_listen(HWND h)
{
    typedef BOOL (WINAPI *AddCfl)(HWND);
    HMODULE u = GetModuleHandleA("user32.dll");
    AddCfl add = u ? (AddCfl)(void (*)(void))GetProcAddress(u, "AddClipboardFormatListener") : NULL;
    if (!add || !add(h)) fprintf(stderr, "vslop: cannot watch the clipboard (%lu): copies on the host do not reach the guest\n", GetLastError());
}

/* The host's clipboard text to the guest (CR LF -> LF). */
static void agw_clip_out(HWND h)
{
    if (!agent_connected() || !IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(h)) return;
    HANDLE d = GetClipboardData(CF_UNICODETEXT);
    const wchar_t *w = d ? (const wchar_t *)GlobalLock(d) : NULL;
    char *u = NULL;
    int n = 0;
    if (w) {
        size_t wl = 0, cap = GlobalSize(d) / sizeof(wchar_t);
        while (wl < cap && w[wl]) wl++;
        if (wl && wl <= AGP_CLIP_MAX) {
            n = WideCharToMultiByte(CP_UTF8, 0, w, (int)wl, NULL, 0, NULL, NULL);
            u = n > 0 ? (char *)malloc((size_t)n) : NULL;
            if (u) WideCharToMultiByte(CP_UTF8, 0, w, (int)wl, u, n, NULL, NULL);
        }
        GlobalUnlock(d);
    }
    CloseClipboard();
    if (!u) return;
    int o = 0;   /* CR LF -> LF */
    for (int i = 0; i < n; i++) if (!(u[i] == '\r' && i + 1 < n && u[i + 1] == '\n')) u[o++] = u[i];
    if ((size_t)o <= AGP_CLIP_MAX) agent_clip_to_guest(u, (size_t)o);
    free(u);
}

/* The guest's clipboard text, if it changed since *seen, onto the host's
 * (LF -> CR LF). */
static void agw_clip_in(HWND h, uint32_t *seen)
{
    if (agent_clip_gen() == *seen) return;
    size_t n = 0;
    char *t = agent_clip_from_guest(seen, &n);
    if (!t) return;
    size_t extra = 0;   /* LF -> CR LF */
    for (size_t i = 0; i < n; i++) if (t[i] == '\n' && (i == 0 || t[i - 1] != '\r')) extra++;
    char *c = (char *)malloc(n + extra + 1);
    int wl = 0;
    wchar_t *w = NULL;
    if (c) {
        size_t o = 0;
        for (size_t i = 0; i < n; i++) { if (t[i] == '\n' && (i == 0 || t[i - 1] != '\r')) c[o++] = '\r'; c[o++] = t[i]; }
        wl = MultiByteToWideChar(CP_UTF8, 0, c, (int)o, NULL, 0);
        w = wl > 0 ? (wchar_t *)malloc(((size_t)wl + 1) * sizeof(wchar_t)) : NULL;
        if (w) { MultiByteToWideChar(CP_UTF8, 0, c, (int)o, w, wl); w[wl] = 0; }
    }
    free(c); free(t);
    if (!w) return;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, ((size_t)wl + 1) * sizeof(wchar_t));
    if (g) {
        memcpy(GlobalLock(g), w, ((size_t)wl + 1) * sizeof(wchar_t));
        GlobalUnlock(g);
        if (OpenClipboard(h)) {
            EmptyClipboard();
            if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
            CloseClipboard();
        } else GlobalFree(g);
    }
    free(w);
}

/* Devices > Open received files: the -agent-dir folder in Explorer. */
static void agw_open_folder(HWND h)
{
    const char *d = agent_dir();
    CreateDirectoryA(d, NULL);   /* the default folder is made on the first file; show it before that too */
    char full[MAX_PATH * 2];
    if (!GetFullPathNameA(d, sizeof full, full, NULL)) return;
    wchar_t w[MAX_PATH * 2];
    if (!MultiByteToWideChar(CP_UTF8, 0, full, -1, w, MAX_PATH * 2)) return;
    /* The sandbox (src/host/sandbox_win.c) forbids child processes, so
     * ShellExecute's new explorer.exe would be refused: ask the running
     * shell over COM to show the folder (it opens the window in its own
     * process), and only then try ShellExecute (in case the job object
     * could not be applied); failing both, say where the files are. */
    HRESULT ci = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    PIDLIST_ABSOLUTE pidl = NULL;
    int shown = 0;
    if (SUCCEEDED(SHParseDisplayName(w, NULL, &pidl, 0, NULL)) && pidl) {
        shown = SUCCEEDED(SHOpenFolderAndSelectItems(pidl, 0, NULL, 0));
        CoTaskMemFree(pidl);
    }
    if (SUCCEEDED(ci)) CoUninitialize();
    if (!shown && (INT_PTR)ShellExecuteW(h, L"open", w, NULL, NULL, SW_SHOWNORMAL) <= 32) {
        wchar_t m[MAX_PATH * 2 + 64];
        _snwprintf(m, sizeof m / sizeof m[0], L"Received files are in:\n%ls", w);
        m[sizeof m / sizeof m[0] - 1] = 0;
        MessageBoxW(h, m, L"vslop: received files", MB_OK | MB_ICONINFORMATION);
    }
}

/* Devices > Send files to the guest: a file dialog, each file chosen to
 * agent_send_path(). How many were queued; err gets the last refusal
 * (empty: none). -1 = the dialog itself failed (CommDlgExtendedError()),
 * 0 also when cancelled. */
static int agw_send_dialog(HWND h, char *err, size_t errn)
{
    static wchar_t files[32768];
    files[0] = 0;
    err[0] = 0;
    OPENFILENAMEW of;
    memset(&of, 0, sizeof of);
    of.lStructSize = sizeof of;
    of.hwndOwner = h;
    of.lpstrFilter = L"All files\0*.*\0";
    of.lpstrFile = files;
    of.nMaxFile = sizeof files / sizeof files[0];
    of.lpstrTitle = L"Send files to the guest (they arrive in Downloads\\vslop there)";
    of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY | OFN_ALLOWMULTISELECT | OFN_EXPLORER;
    if (!GetOpenFileNameW(&of)) return CommDlgExtendedError() ? -1 : 0;
    /* one file: its full path; several: the folder, then each name */
    const wchar_t *dir = files, *f = files + wcslen(files) + 1;
    int sent = 0;
    do {
        wchar_t p[MAX_PATH * 4];
        if (*f) _snwprintf(p, MAX_PATH * 4 - 1, L"%ls\\%ls", dir, f);
        else _snwprintf(p, MAX_PATH * 4 - 1, L"%ls", dir);
        p[MAX_PATH * 4 - 1] = 0;
        char u[AGENT_PATH_MAX];
        if (WideCharToMultiByte(CP_UTF8, 0, p, -1, u, (int)sizeof u, NULL, NULL) && agent_send_path(u, err, errn)) sent++;
        if (*f) f += wcslen(f) + 1;
    } while (*f);
    return sent;
}

/* Files dropped on a VM window (WM_DROPFILES): each to agent_send_path()
 * (its limits and -agent-files' setting; a folder refused). Says what
 * went and the last refusal ("the guest agent is not running in the
 * guest" when it is not connected). The window takes drops only when
 * vslop runs with the user's normal rights: agw_drop_ok(). */
static void agw_drop(HWND h, HDROP d)
{
    UINT n = DragQueryFileW(d, 0xFFFFFFFF, NULL, 0), sent = 0;
    char err[256] = "";
    for (UINT i = 0; i < n; i++) {
        wchar_t p[MAX_PATH * 4];
        if (!DragQueryFileW(d, i, p, sizeof p / sizeof p[0])) continue;
        DWORD at = GetFileAttributesW(p);
        if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY)) {
            snprintf(err, sizeof err, "folders cannot be sent (zip the folder first)");
            continue;
        }
        char u[AGENT_PATH_MAX];
        if (!WideCharToMultiByte(CP_UTF8, 0, p, -1, u, (int)sizeof u, NULL, NULL)) continue;
        if (agent_send_path(u, err, sizeof err)) sent++;
    }
    DragFinish(d);
    if (sent) fprintf(stderr, "vslop: %u file(s) going to the guest (Downloads\\vslop there)\n", sent);
    if (err[0]) {
        wchar_t m[300];
        MultiByteToWideChar(CP_UTF8, 0, err, -1, m, 300);
        MessageBoxW(h, m, L"vslop: files to the guest", MB_OK | MB_ICONINFORMATION);
    }
}
/* May the window take dropped files? Not when vslop runs elevated: the
 * paths would come from a program with less rights (Windows blocks such
 * drops, and vslop does not open its message filter for them), and an
 * elevated vslop could read files that program cannot. Devices > Send
 * files is the user's own choice in vslop's own dialog, so it stays. */
static int agw_drop_ok(void)
{
    HANDLE t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return 0;
    TOKEN_ELEVATION e;
    DWORD n = 0;
    int el = GetTokenInformation(t, TokenElevation, &e, sizeof e, &n) && e.TokenIsElevated;
    CloseHandle(t);
    return !el;
}

#endif /* VSLOP_AGENT_WIN_H */
