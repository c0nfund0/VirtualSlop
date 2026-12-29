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
 * The same line, and a short stack (module+offset per frame, unwound from
 * the faulting context), also go to stderr - written with WriteFile, no
 * C runtime lock - so a log redirected from stderr shows where it died.
 * A vectored handler does the same for a stack overflow and heap
 * corruption, where the unhandled filter may never run (each thread's
 * stack keeps 32 KB for it: SetThreadStackGuarantee on the main thread;
 * other threads get Windows' default). __fastfail (stack cookie, CFG)
 * ends the process with no handler at all: nothing can be printed then.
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
static volatile LONG win_crash_told;   /* the vectored handler and the filter print once */
/* the module holding address a: its file's base name into mw, its load address */
static uintptr_t win_crash_mod(const void *a, wchar_t *mw, const wchar_t **base)
{
    HMODULE mod = NULL;
    wcscpy(mw, L"?");
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCWSTR)a, &mod) && mod) {
        GetModuleFileNameW(mod, mw, MAX_PATH);
        mw[MAX_PATH - 1] = 0;
    }
    const wchar_t *b = wcsrchr(mw, L'\\');
    *base = b ? b + 1 : mw;
    return (uintptr_t)mod;
}
static void win_crash_err(const char *s, int n)
{
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    DWORD wr;
    if (h && h != INVALID_HANDLE_VALUE && n > 0) WriteFile(h, s, (DWORD)n, &wr, NULL);
}
/* stderr: the exception and up to 16 frames, unwound from the context */
static void win_crash_stderr(const char *line, int n, EXCEPTION_POINTERS *e)
{
    win_crash_err(line, n);
#if defined(_M_X64) || defined(__x86_64__)
    CONTEXT c = *e->ContextRecord;
    static wchar_t mw[MAX_PATH];
    char fl[MAX_PATH + 64];
    for (int i = 0; i < 16 && c.Rip; i++) {
        const wchar_t *base;
        uintptr_t m = win_crash_mod((const void *)c.Rip, mw, &base);
        int k = snprintf(fl, sizeof fl, "  #%d %ls+0x%llX\r\n", i, base, (unsigned long long)(c.Rip - m));
        if (k > 0) win_crash_err(fl, k < (int)sizeof fl ? k : (int)sizeof fl - 1);
        DWORD64 ib = 0;
        PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(c.Rip, &ib, NULL);
        if (fe) {
            PVOID hd = NULL;
            DWORD64 est = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, c.Rip, fe, &c, &hd, &est, NULL);
        } else {   /* a leaf: the return address is on top of the stack */
            MEMORY_BASIC_INFORMATION mi;
            if (!c.Rsp || !VirtualQuery((LPCVOID)c.Rsp, &mi, sizeof mi) || mi.State != MEM_COMMIT ||
                (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) break;
            c.Rip = *(DWORD64 *)c.Rsp;
            c.Rsp += 8;
        }
    }
#else
    (void)e;
#endif
}
static LONG WINAPI win_crash_filter(EXCEPTION_POINTERS *e)
{
    if (!e || !e->ExceptionRecord || InterlockedExchange(&win_crash_told, 1)) return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD *r = e->ExceptionRecord;
    static wchar_t mw[MAX_PATH];
    const wchar_t *base;
    uintptr_t mod = win_crash_mod(r->ExceptionAddress, mw, &base);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[512];
    int n = snprintf(line, sizeof line, "%04u-%02u-%02u %02u:%02u:%02u %s: exception 0x%08lX at %ls+0x%llX%s\r\n",
                     t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, win_crash_prog,
                     (unsigned long)r->ExceptionCode, base,
                     (unsigned long long)((uintptr_t)r->ExceptionAddress - mod),
                     r->ExceptionCode == EXCEPTION_IN_PAGE_ERROR
                         ? " (a file it ran from could not be read: its drive went away?)" : "");
    if (n <= 0) return EXCEPTION_CONTINUE_SEARCH;
    if (n >= (int)sizeof line) n = (int)sizeof line - 1;
    win_crash_stderr(line, n, e);
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) {
        char a[96];
        int k = snprintf(a, sizeof a, "  (%s address 0x%llX)\r\n", r->ExceptionInformation[0] == 8 ? "executing" :
                         r->ExceptionInformation[0] ? "writing" : "reading", (unsigned long long)r->ExceptionInformation[1]);
        if (k > 0) win_crash_err(a, k);
    }
    if (!win_crash_path[0]) return EXCEPTION_CONTINUE_SEARCH;
    HANDLE f = CreateFileW(win_crash_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD wr;
        WriteFile(f, line, (DWORD)n, &wr, NULL);
        CloseHandle(f);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
/* first chance: only what the unhandled filter may never see */
static LONG WINAPI win_crash_vectored(EXCEPTION_POINTERS *e)
{
    if (e && e->ExceptionRecord &&
        (e->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW || e->ExceptionRecord->ExceptionCode == 0xC0000374u))
        win_crash_filter(e);   /* 0xC0000374: heap corruption */
    return EXCEPTION_CONTINUE_SEARCH;
}
static WRES_MAYBE_UNUSED void win_crash_note_init(const char *prog)
{
    snprintf(win_crash_prog, sizeof win_crash_prog, "%s", prog);
    SetUnhandledExceptionFilter(win_crash_filter);   /* stderr even when crash.log has no place */
    AddVectoredExceptionHandler(1, win_crash_vectored);
    ULONG g = 32768;
    SetThreadStackGuarantee(&g);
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
