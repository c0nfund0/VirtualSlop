/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * usbipd_win.h - usbipd-win's command line, run by vslop-manager (the USB
 * page, the bus IDs at a VM's start), "vslop start|usb NAME"
 * (src/vmlib_win.h) and the VM window's USB helper (src/usb_helper_win.h).
 * Windows only; one copy of each step:
 *   - usbipd_state(): "usbipd state", read by manager_usb.h;
 *   - usbipd_bind_admin(): "usbipd bind --busid ID" as administrator
 *     (ShellExecuteEx "runas": Windows asks), the one step usbipd-win needs
 *     those rights for; the caller asks the user first;
 *   - usbipd_install(): "winget install --exact --id dorssel.usbipd-win" in
 *     a console window of its own (the user sees winget's questions and
 *     its own elevation prompt); vslop itself never downloads or runs an
 *     installer; without winget the caller opens the releases page
 *     (usbipd_open_url()).
 *
 * Which program runs: usbipd.exe from %ProgramFiles%\usbipd-win\ (where its
 * installer and winget put it), else from the absolute folders on PATH in
 * order - never the current folder, never a relative PATH entry, no shell
 * (CreateProcessW with the full path as the program). winget.exe: the
 * absolute PATH folders, then %LOCALAPPDATA%\Microsoft\WindowsApps (its App
 * Installer alias). usbipd_exe_override / usbipd_winget_override replace
 * the search (vslop-manager's --selftest, tests/test_vmwin_win.c: stand-ins).
 *
 * Bounds: the child inherits only its stdout pipe (a handle list; without
 * one it is not started), gets no window, must finish within
 * USBIPD_TIMEOUT_MS (else it is ended) and may print at most
 * MGR_USBIPD_MAX bytes (more: refused, ended). Its stderr goes to NUL.
 */
#ifndef VSLOP_USBIPD_WIN_H
#define VSLOP_USBIPD_WIN_H
#include <windows.h>
#include <shellapi.h>   /* ShellExecuteEx: bind as administrator, the releases page */
#include "manager_usb.h"

#define USBIPD_TIMEOUT_MS 10000u
#define USBIPD_BIND_WAIT_MS 120000u   /* the elevation prompt waits for the user */
#define USBIPD_WINGET MGR_USBIPD_WINGET

static const wchar_t *usbipd_exe_override;   /* --selftest */
static const wchar_t *usbipd_winget_override;   /* tests: a stand-in winget.exe */
static int usbipd_url_test, usbipd_url_count;   /* tests: count the releases page instead of opening a browser */
static DWORD usbipd_timeout_ms = USBIPD_TIMEOUT_MS;   /* --selftest: shorter */

/* a, b and c one after the other into out[n]; 1 = it fits */
static int usbipd_cat(wchar_t *out, size_t n, const wchar_t *a, const wchar_t *b, const wchar_t *c)
{
    size_t la = wcslen(a), lb = wcslen(b), lc = wcslen(c);
    if (la + lb + lc >= n) return 0;
    memcpy(out, a, la * sizeof *a); memcpy(out + la, b, lb * sizeof *b); memcpy(out + la + lb, c, (lc + 1) * sizeof *c);
    return 1;
}
/* 1 = out names an existing file (not a folder) */
static int usbipd_is_file(const wchar_t *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
/* name ("\\usbipd.exe") in the absolute folders of PATH, in order: 1 = found */
static int usbipd_on_path(const wchar_t *name, wchar_t *out, size_t n)
{
    static wchar_t path[32767];
    DWORD l = GetEnvironmentVariableW(L"PATH", path, 32767);
    if (!l || l >= 32767) return 0;
    for (wchar_t *p = path; *p; ) {
        wchar_t *e = wcschr(p, L';');
        if (e) *e = 0;
        size_t k = wcslen(p);
        while (k && (p[k - 1] == L'\\' || p[k - 1] == L'/')) p[--k] = 0;
        if (p[0] == L'"' && k > 1 && p[k - 1] == L'"') { p[k - 1] = 0; p++; k -= 2; }
        /* absolute only: "C:\..." or "\\server\..."; "." and "bin" would be relative to the current folder */
        int abs = (k >= 3 && iswalpha(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/')) || (k >= 3 && p[0] == L'\\' && p[1] == L'\\');
        if (abs && usbipd_cat(out, n, p, name, L"") && usbipd_is_file(out)) return 1;
        if (!e) break;
        p = e + 1;
    }
    return 0;
}
/* the full path of usbipd.exe into out (MAX_PATH-ish n); 1 = found */
static int usbipd_find(wchar_t *out, size_t n)
{
    if (usbipd_exe_override) {
        if (wcslen(usbipd_exe_override) >= n) return 0;
        wcscpy(out, usbipd_exe_override);
        return GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES;
    }
    wchar_t pf[MAX_PATH];
    DWORD l = GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
    if (l && l < MAX_PATH && usbipd_cat(out, n, pf, L"\\usbipd-win\\usbipd.exe", L"") && usbipd_is_file(out)) return 1;
    return usbipd_on_path(L"\\usbipd.exe", out, n);
}
/* the full path of winget.exe; 1 = found */
static int usbipd_winget_find(wchar_t *out, size_t n)
{
    if (usbipd_winget_override) {
        if (wcslen(usbipd_winget_override) >= n) return 0;
        wcscpy(out, usbipd_winget_override);
        return usbipd_is_file(out);
    }
    if (usbipd_on_path(L"\\winget.exe", out, n)) return 1;
    wchar_t la[MAX_PATH];
    DWORD l = GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH);
    /* the App Installer's alias: a reparse point, not a folder */
    return l && l < MAX_PATH && la[0] && la[1] == L':' && usbipd_cat(out, n, la, L"\\Microsoft\\WindowsApps\\winget.exe", L"") &&
           usbipd_is_file(out);
}

/* "usbipd state" into h[max]: the count, or -1 with why in err (*missing
 * = 1: usbipd-win is not installed). */
static int usbipd_state(MgrUsbHost *h, int max, int *missing, char *err, size_t errn)
{
    wchar_t exe[MAX_PATH + 64], cmd[MAX_PATH + 96];
    *missing = 0;
    if (!usbipd_find(exe, sizeof exe / sizeof exe[0])) {
        *missing = 1;
        snprintf(err, errn, "usbipd-win is not installed (" MGR_USBIPD_HOWTO ")");
        return -1;
    }
    if (!usbipd_cat(cmd, sizeof cmd / sizeof cmd[0], L"\"", exe, L"\" state")) { snprintf(err, errn, "the path of usbipd.exe is too long"); return -1; }
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd, wr, nul;
    if (!CreatePipe(&rd, &wr, &sa, 0)) { snprintf(err, errn, "cannot run usbipd (pipe: error %lu)", GetLastError()); return -1; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    HANDLE list[2] = { wr, nul };
    /* looked up: vslop.c builds for an older _WIN32_WINNT, whose headers lack them (Vista and later have them) */
    typedef BOOL (WINAPI *InitAttr)(void *, DWORD, DWORD, SIZE_T *);
    typedef BOOL (WINAPI *UpdAttr)(void *, DWORD, DWORD_PTR, void *, SIZE_T, void *, SIZE_T *);
    typedef void (WINAPI *DelAttr)(void *);
    struct { STARTUPINFOW si; void *attr; } sx;   /* STARTUPINFOEXW */
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    InitAttr ia = k32 ? (InitAttr)(void (*)(void))GetProcAddress(k32, "InitializeProcThreadAttributeList") : NULL;
    UpdAttr ua = k32 ? (UpdAttr)(void (*)(void))GetProcAddress(k32, "UpdateProcThreadAttribute") : NULL;
    DelAttr da = k32 ? (DelAttr)(void (*)(void))GetProcAddress(k32, "DeleteProcThreadAttributeList") : NULL;
    SIZE_T sz = 0;
    if (ia && ua && da) ia(NULL, 1, 0, &sz);
    void *al = sz ? HeapAlloc(GetProcessHeap(), 0, sz) : NULL;
    BOOL ok = FALSE;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    if (al && nul != INVALID_HANDLE_VALUE && ia(al, 1, 0, &sz)) {   /* no handle list: not started (no fallback to inheriting all) */
        if (ua(al, 0, 0x00020002 /* PROC_THREAD_ATTRIBUTE_HANDLE_LIST */, list, sizeof list, NULL, NULL)) {
            memset(&sx, 0, sizeof sx);
            sx.si.cb = sizeof sx;
            sx.si.dwFlags = STARTF_USESTDHANDLES;
            sx.si.hStdInput = nul;
            sx.si.hStdOutput = wr;
            sx.si.hStdError = nul;
            sx.attr = al;
            ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | 0x00080000 /* EXTENDED_STARTUPINFO_PRESENT */,
                                NULL, NULL, &sx.si, &pi);
        }
        da(al);
    }
    DWORD e = GetLastError();
    if (al) HeapFree(GetProcessHeap(), 0, al);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { CloseHandle(rd); snprintf(err, errn, "cannot run usbipd (error %lu)", e); return -1; }
    CloseHandle(pi.hThread);
    /* read until the pipe ends, within the time limit and the size limit */
    char *buf = (char *)malloc(MGR_USBIPD_MAX + 1);
    size_t n = 0;
    int fail = buf ? 0 : 1;
    DWORD t0 = GetTickCount();   /* GetTickCount() - t0: right across its wrap */
    while (!fail) {
        DWORD avail = 0, got = 0;
        if (!PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL)) break;   /* the child closed its end */
        if (!avail) {
            if (GetTickCount() - t0 > usbipd_timeout_ms) { fail = 2; break; }
            Sleep(10);
            continue;
        }
        if (n + avail > MGR_USBIPD_MAX) { fail = 3; break; }
        if (!ReadFile(rd, buf + n, avail, &got, NULL) || !got) break;
        n += got;
    }
    CloseHandle(rd);
    DWORD code = 1;
    DWORD spent = GetTickCount() - t0;
    if (!fail && WaitForSingleObject(pi.hProcess, spent < usbipd_timeout_ms ? usbipd_timeout_ms - spent : 0) != WAIT_OBJECT_0) fail = 2;
    if (fail) TerminateProcess(pi.hProcess, 1);
    else GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    int r = -1;
    if (fail == 1) snprintf(err, errn, "out of memory");
    else if (fail == 2) snprintf(err, errn, "usbipd did not answer within %lu s", (unsigned long)(usbipd_timeout_ms + 999) / 1000);
    else if (fail == 3) snprintf(err, errn, "usbipd's answer is longer than %u KB", MGR_USBIPD_MAX >> 10);
    else if (code) snprintf(err, errn, "\"usbipd state\" failed (exit code %lu): usbipd-win 2.2.0 or later is needed (winget upgrade --exact --id " MGR_USBIPD_WINGET_ID ")", code);
    else r = mgr_usbipd_state_parse(buf, n, h, max, err, errn);
    free(buf);
    return r;
}

/* "usbipd bind --busid ID" as administrator (ShellExecuteEx "runas":
 * Windows asks; parent: the window it belongs to, or NULL). The caller has
 * asked the user already. 1 = it ran and ended with 0; 0 = failed (err);
 * -1 = the user said no to Windows' prompt. */
static int usbipd_bind_admin(HWND parent, const char *busid, char *err, size_t errn)
{
    wchar_t exe[MAX_PATH + 64], par[64];
    if (!mgr_usb_busid_ok(busid)) { snprintf(err, errn, "not a USB bus ID"); return 0; }
    if (!usbipd_find(exe, sizeof exe / sizeof exe[0])) { snprintf(err, errn, "usbipd-win is not installed (" MGR_USBIPD_HOWTO ")"); return 0; }
    _snwprintf(par, 63, L"bind --busid %hs", busid);   /* checked: letters, digits, - . : */
    par[63] = 0;
    SHELLEXECUTEINFOW se;
    memset(&se, 0, sizeof se);
    se.cbSize = sizeof se;
    se.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    se.hwnd = parent;
    se.lpVerb = L"runas";
    se.lpFile = exe;
    se.lpParameters = par;
    se.nShow = SW_HIDE;
    if (!ShellExecuteExW(&se)) {
        DWORD e = GetLastError();
        if (e == ERROR_CANCELLED) { snprintf(err, errn, "sharing %s was cancelled", busid); return -1; }
        snprintf(err, errn, "could not run usbipd as administrator (error %lu)", e);
        return 0;
    }
    DWORD code = 1;
    if (se.hProcess) {
        if (WaitForSingleObject(se.hProcess, USBIPD_BIND_WAIT_MS) == WAIT_OBJECT_0) GetExitCodeProcess(se.hProcess, &code);
        CloseHandle(se.hProcess);
    }
    if (code) { snprintf(err, errn, "usbipd bind --busid %s did not succeed (exit code %lu)", busid, code); return 0; }
    return 1;
}

/* "winget install --exact --id dorssel.usbipd-win" in a console window of
 * its own, not waited for. 1 = started; 0 = no winget (*no_winget) or it
 * could not start (err). */
static int usbipd_install(int *no_winget, char *err, size_t errn)
{
    wchar_t exe[MAX_PATH + 64], cmd[MAX_PATH + 160];
    *no_winget = 0;
    if (!usbipd_winget_find(exe, sizeof exe / sizeof exe[0])) {
        *no_winget = 1;
        snprintf(err, errn, "winget (the Windows Package Manager) is not on this computer");
        return 0;
    }
    if (!usbipd_cat(cmd, sizeof cmd / sizeof cmd[0], L"\"", exe, L"\" install --exact --id " MGR_USBIPD_WINGET_ID)) {
        snprintf(err, errn, "the path of winget.exe is too long");
        return 0;
    }
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    memset(&pi, 0, sizeof pi);
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NEW_CONSOLE, NULL, NULL, &si, &pi)) {
        snprintf(err, errn, "cannot start winget (error %lu)", GetLastError());
        return 0;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 1;
}

/* usbipd-win's releases page in the browser: 1 = opened */
static int usbipd_open_url(HWND parent)
{
    if (usbipd_url_test) { usbipd_url_count++; return 1; }
    return (INT_PTR)ShellExecuteW(parent, L"open", L"" MGR_USBIPD_URL, NULL, NULL, SW_SHOWNORMAL) > 32;
}

/* the usb-device entries of vm found in usbipd's list (u->at); why the
 * others are not in notes. Count found. */
static int usbipd_resolve(MgrVm *vm, char *notes, size_t notesn)
{
    int want = 0;
    for (int i = 0; i < vm->nusb; i++) { vm->usbd[i].at[0] = 0; want |= vm->usbd[i].vid[0] != 0; }
    if (!want) return 0;
    static MgrUsbHost h[MGR_USBIPD_DEVS];
    char err[300];
    int missing, n = usbipd_state(h, MGR_USBIPD_DEVS, &missing, err, sizeof err);
    if (n < 0) {
        size_t o = strlen(notes);
        if (o < notesn) snprintf(notes + o, notesn - o, "USB devices left out: %s\n", err);
        return 0;
    }
    return mgr_usb_resolve(vm, h, n, -1, notes, notesn);
}

#endif /* VSLOP_USBIPD_WIN_H */
