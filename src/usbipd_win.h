/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * usbipd_win.h - running usbipd-win's "usbipd state" (Windows only), for
 * vslop-manager (the USB page, the bus IDs at a VM's start) and for
 * "vslop start NAME" (src/vmlib_win.h). The output is read by
 * manager_usb.h.
 *
 * Which program runs: usbipd.exe from %ProgramFiles%\usbipd-win\ (where its
 * installer and winget put it), else from the absolute folders on PATH in
 * order - never the current folder, never a relative PATH entry, no shell
 * (CreateProcessW with the full path as the program). usbipd_exe_override
 * replaces the search (vslop-manager's --selftest: a stand-in).
 *
 * Bounds: the child inherits only its stdout pipe (a handle list; without
 * one it is not started), gets no window, must finish within
 * USBIPD_TIMEOUT_MS (else it is ended) and may print at most
 * MGR_USBIPD_MAX bytes (more: refused, ended). Its stderr goes to NUL.
 */
#ifndef VSLOP_USBIPD_WIN_H
#define VSLOP_USBIPD_WIN_H
#include <windows.h>
#include "manager_usb.h"

#define USBIPD_TIMEOUT_MS 10000u
#define USBIPD_WINGET "winget install usbipd"

static const wchar_t *usbipd_exe_override;   /* --selftest */
static DWORD usbipd_timeout_ms = USBIPD_TIMEOUT_MS;   /* --selftest: shorter */

/* a, b and c one after the other into out[n]; 1 = it fits */
static int usbipd_cat(wchar_t *out, size_t n, const wchar_t *a, const wchar_t *b, const wchar_t *c)
{
    size_t la = wcslen(a), lb = wcslen(b), lc = wcslen(c);
    if (la + lb + lc >= n) return 0;
    memcpy(out, a, la * sizeof *a); memcpy(out + la, b, lb * sizeof *b); memcpy(out + la + lb, c, (lc + 1) * sizeof *c);
    return 1;
}
/* the full path of usbipd.exe into out (MAX_PATH-ish n); 1 = found */
static int usbipd_find(wchar_t *out, size_t n)
{
    if (usbipd_exe_override) {
        if (wcslen(usbipd_exe_override) >= n) return 0;
        wcscpy(out, usbipd_exe_override);
        return GetFileAttributesW(out) != INVALID_FILE_ATTRIBUTES;
    }
    static wchar_t path[32767];
    wchar_t pf[MAX_PATH];
    DWORD l = GetEnvironmentVariableW(L"ProgramFiles", pf, MAX_PATH);
    if (l && l < MAX_PATH && usbipd_cat(out, n, pf, L"\\usbipd-win\\usbipd.exe", L"")) {
        DWORD a = GetFileAttributesW(out);
        if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) return 1;
    }
    l = GetEnvironmentVariableW(L"PATH", path, 32767);
    if (!l || l >= 32767) return 0;
    for (wchar_t *p = path; *p; ) {
        wchar_t *e = wcschr(p, L';');
        if (e) *e = 0;
        size_t k = wcslen(p);
        while (k && (p[k - 1] == L'\\' || p[k - 1] == L'/')) p[--k] = 0;
        if (p[0] == L'"' && k > 1 && p[k - 1] == L'"') { p[k - 1] = 0; p++; k -= 2; }
        /* absolute only: "C:\..." or "\\server\..."; "." and "bin" would be relative to the current folder */
        int abs = (k >= 3 && iswalpha(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/')) || (k >= 3 && p[0] == L'\\' && p[1] == L'\\');
        if (abs && usbipd_cat(out, n, p, L"\\usbipd.exe", L"")) {
            DWORD a = GetFileAttributesW(out);
            if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY)) return 1;
        }
        if (!e) break;
        p = e + 1;
    }
    return 0;
}

/* "usbipd state" into h[max]: the count, or -1 with why in err (*missing
 * = 1: usbipd-win is not installed). */
static int usbipd_state(MgrUsbHost *h, int max, int *missing, char *err, size_t errn)
{
    wchar_t exe[MAX_PATH + 64], cmd[MAX_PATH + 96];
    *missing = 0;
    if (!usbipd_find(exe, sizeof exe / sizeof exe[0])) {
        *missing = 1;
        snprintf(err, errn, "usbipd-win is not installed (" USBIPD_WINGET ")");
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
    else if (code) snprintf(err, errn, "\"usbipd state\" failed (exit code %lu): usbipd-win 2.2.0 or later is needed (winget upgrade usbipd)", code);
    else r = mgr_usbipd_state_parse(buf, n, h, max, err, errn);
    free(buf);
    return r;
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
