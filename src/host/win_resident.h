/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * win_resident.h - keep a Windows program running when the drive it was
 * started from goes away (pulled, disconnected), and leave a note when it
 * crashes. Header-only, shared by vslop.exe and vslop-manager.exe.
 *
 * Windows loads a program's code from its .exe file page by page, when a
 * page is first used, and may drop unused pages and read them again
 * later. With the .exe's drive gone, the next such read fails and Windows
 * ends the program at once (an in-page error): no message, no log. The
 * owner's test (2026-12-23): both programs on a BitLocker USB drive; the
 * drive pulled, the VM paused as it should; plugged in again, the VM's
 * resume ran code not read yet and both programs died. The "run from
 * swap" flags (tools/pe_swaprun.py) cover only drives Windows calls
 * removable and network shares; a USB SSD or hard disk is a fixed disk.
 *
 * win_keep_resident(), first thing at start: the whole image is read in
 * and locked in memory (VirtualLock, the working set raised by its size),
 * so it is never read from the drive again. Where locking is refused,
 * each page is at least read in once. It costs the image's size in RAM
 * (vslop.exe with 3D: about 20 MB).
 *
 * win_crash_note_init(NAME): an unhandled crash appends one line to
 * %LOCALAPPDATA%\vslop\crash.log - on the system drive, not beside the
 * VM - with the time, the program, the exception code and where it
 * happened (the module's offset, for the matching build). Nothing else
 * is recorded. Windows' own crash handling goes on afterwards as before.
 */
#ifndef VSLOP_HOST_WIN_RESIDENT_H
#define VSLOP_HOST_WIN_RESIDENT_H
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
#if defined(__GNUC__)
#define WRES_MAYBE_UNUSED __attribute__((unused))
#else
#define WRES_MAYBE_UNUSED
#endif

/* 1 = the image is locked in memory; 0 = only read in once */
static WRES_MAYBE_UNUSED int win_keep_resident(void)
{
    const uint8_t *b = (const uint8_t *)GetModuleHandleW(NULL);
    if (!b) return 0;
    const IMAGE_DOS_HEADER *dh = (const IMAGE_DOS_HEADER *)b;
    if (dh->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(b + dh->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    SIZE_T size = nt->OptionalHeader.SizeOfImage, mn, mx;
    HANDLE p = GetCurrentProcess();
    if (GetProcessWorkingSetSize(p, &mn, &mx))
        SetProcessWorkingSetSize(p, mn + size + (1u << 20), mx + size + (1u << 20));
    if (VirtualLock((LPVOID)b, size)) return 1;
    int all = 1;
    for (const uint8_t *q = b; q < b + size;) {   /* region by region (the image's sections) */
        MEMORY_BASIC_INFORMATION mi;
        if (!VirtualQuery(q, &mi, sizeof mi) || !mi.RegionSize) return 0;
        if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
            !VirtualLock(mi.BaseAddress, mi.RegionSize)) {
            volatile uint8_t sink = 0;
            for (SIZE_T o = 0; o < mi.RegionSize; o += 4096) sink ^= ((volatile const uint8_t *)mi.BaseAddress)[o];
            (void)sink;
            all = 0;
        }
        q = (const uint8_t *)mi.BaseAddress + mi.RegionSize;
    }
    return all;
}

static wchar_t win_crash_path[MAX_PATH];
static char win_crash_prog[32];
static LONG WINAPI win_crash_filter(EXCEPTION_POINTERS *e)
{
    if (!win_crash_path[0] || !e || !e->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD *r = e->ExceptionRecord;
    HMODULE mod = NULL;
    wchar_t mw[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)r->ExceptionAddress, &mod) && mod) {
        GetModuleFileNameW(mod, mw, MAX_PATH);
        mw[MAX_PATH - 1] = 0;
    }
    const wchar_t *base = wcsrchr(mw, L'\\');
    base = base ? base + 1 : mw;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[512];
    int n = snprintf(line, sizeof line, "%04u-%02u-%02u %02u:%02u:%02u %s: exception 0x%08lX at %ls+0x%llX%s\r\n",
                     t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, win_crash_prog,
                     (unsigned long)r->ExceptionCode, base,
                     (unsigned long long)((uintptr_t)r->ExceptionAddress - (uintptr_t)mod),
                     r->ExceptionCode == EXCEPTION_IN_PAGE_ERROR
                         ? " (a file it ran from could not be read: its drive went away?)" : "");
    if (n <= 0) return EXCEPTION_CONTINUE_SEARCH;
    if (n >= (int)sizeof line) n = (int)sizeof line - 1;
    HANDLE f = CreateFileW(win_crash_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD wr;
        WriteFile(f, line, (DWORD)n, &wr, NULL);
        CloseHandle(f);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static WRES_MAYBE_UNUSED void win_crash_note_init(const char *prog)
{
    snprintf(win_crash_prog, sizeof win_crash_prog, "%s", prog);
    wchar_t d[MAX_PATH];
    DWORD k = GetEnvironmentVariableW(L"LOCALAPPDATA", d, MAX_PATH);
    if (!k || k >= MAX_PATH - 32) return;
    wcscat(d, L"\\vslop");
    CreateDirectoryW(d, NULL);   /* may be there already */
    if (_snwprintf(win_crash_path, MAX_PATH, L"%ls\\crash.log", d) < 0) { win_crash_path[0] = 0; return; }
    win_crash_path[MAX_PATH - 1] = 0;
    SetUnhandledExceptionFilter(win_crash_filter);
}

#endif /* VSLOP_HOST_WIN_RESIDENT_H */
