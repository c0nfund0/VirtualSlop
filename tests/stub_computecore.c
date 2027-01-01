/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * stub_computecore.c - a stand-in for Windows' computecore.dll (the Host
 * Compute Service's client library), for tests/test_hcs_wine.sh: built as
 * computecore.dll into a test-only Wine prefix's system32, it lets
 * vslop.exe -engine hcs run end to end under Wine with no Hyper-V.
 *
 * Every call is written as one line to the file %VSLOP_STUB_HCS_LOG%
 * (UTF-8): "grant PATH", "create ID DOC", "start", "modify DOC", "guest-state
 * PATH", ... The compute system "runs" until it is terminated or shut down,
 * or for VSLOP_STUB_HCS_RUN_MS (default 1500 ms) after its start, then
 * HcsWaitForComputeSystemExit reports its exit. VSLOP_STUB_HCS_FAIL=create:
 * HcsCreateComputeSystem fails. Test code only: it is
 * never part of a vslop build.
 */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <io.h>
#include <fcntl.h>
/* a file for writing through CreateFile (no CRT creation mode; this user's
 * default access), as a stdio stream; append: at its end, kept */
static FILE *s_open(const char *path, int append)
{
    HANDLE h = CreateFileA(path, append ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ, NULL, append ? OPEN_ALWAYS : CREATE_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    int fd = _open_osfhandle((intptr_t)h, append ? _O_APPEND : 0);
    if (fd < 0) { CloseHandle(h); return NULL; }
    FILE *f = _fdopen(fd, append ? "ab" : "wb");
    if (!f) _close(fd);
    return f;
}

typedef void *HCS_SYSTEM;
typedef void *HCS_OPERATION;

static CRITICAL_SECTION lock;
static int lock_ok;
static volatile LONG started, ended;
static ULONGLONG start_ms;
static int sys_obj, op_obj;

static void out(const char *what, PCWSTR w)
{
    char path[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("VSLOP_STUB_HCS_LOG", path, sizeof path);
    if (!n || n >= sizeof path) return;
    if (!lock_ok) { InitializeCriticalSection(&lock); lock_ok = 1; }
    EnterCriticalSection(&lock);
    FILE *f = s_open(path, 1);
    if (f) {
        fputs(what, f);
        if (w) {
            int k = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
            char *u = k > 0 ? (char *)malloc((size_t)k) : NULL;
            if (u && WideCharToMultiByte(CP_UTF8, 0, w, -1, u, k, NULL, NULL) == k) {
                fputc(' ', f);
                fputs(u, f);
            }
            free(u);
        }
        fputc('\n', f);
        fclose(f);
    }
    LeaveCriticalSection(&lock);
}

__declspec(dllexport) HCS_OPERATION WINAPI HcsCreateOperation(void *ctx, void *cb) { (void)ctx; (void)cb; return &op_obj; }
__declspec(dllexport) void WINAPI HcsCloseOperation(HCS_OPERATION op) { (void)op; }
__declspec(dllexport) HRESULT WINAPI HcsWaitForOperationResult(HCS_OPERATION op, DWORD ms, PWSTR *doc)
{
    (void)op; (void)ms;
    if (doc) *doc = NULL;
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcsCreateComputeSystem(PCWSTR id, PCWSTR doc, HCS_OPERATION op, const void *sd, HCS_SYSTEM *sys)
{
    (void)op; (void)sd;
    out("create-id", id);
    out("create", doc);
    char v[16];
    DWORD n = GetEnvironmentVariableA("VSLOP_STUB_HCS_FAIL", v, sizeof v);
    if (n && n < sizeof v && !strcmp(v, "create")) { *sys = NULL; return E_FAIL; }   /* an error path after the network */
    *sys = &sys_obj;
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcsStartComputeSystem(HCS_SYSTEM s, HCS_OPERATION op, PCWSTR o)
{
    (void)s; (void)op; (void)o;
    start_ms = GetTickCount64();
    InterlockedExchange(&started, 1);
    out("start", NULL);
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcsTerminateComputeSystem(HCS_SYSTEM s, HCS_OPERATION op, PCWSTR o)
{
    (void)s; (void)op; (void)o;
    out("terminate", NULL);
    char v[16];   /* "terminate": refused twice, then done; "terminate-never": always refused */
    DWORD n = GetEnvironmentVariableA("VSLOP_STUB_HCS_FAIL", v, sizeof v);
    static int refused;
    if (n && n < sizeof v && (!strcmp(v, "terminate-never") || (!strcmp(v, "terminate") && refused++ < 2))) return E_ACCESSDENIED;
    InterlockedExchange(&ended, 1);
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcsShutDownComputeSystem(HCS_SYSTEM s, HCS_OPERATION op, PCWSTR o)
{
    (void)s; (void)op;
    InterlockedExchange(&ended, 1);
    out("shutdown", o);
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcsPauseComputeSystem(HCS_SYSTEM s, HCS_OPERATION op, PCWSTR o) { (void)s; (void)op; (void)o; out("pause", NULL); return S_OK; }
__declspec(dllexport) HRESULT WINAPI HcsResumeComputeSystem(HCS_SYSTEM s, HCS_OPERATION op, PCWSTR o) { (void)s; (void)op; (void)o; out("resume", NULL); return S_OK; }
__declspec(dllexport) HRESULT WINAPI HcsModifyComputeSystem(HCS_SYSTEM s, HCS_OPERATION op, PCWSTR doc, HANDLE h)
{
    (void)s; (void)op; (void)h;
    out("modify", doc);
    return S_OK;
}
__declspec(dllexport) void WINAPI HcsCloseComputeSystem(HCS_SYSTEM s) { (void)s; out("close", NULL); }
__declspec(dllexport) HRESULT WINAPI HcsGrantVmAccess(PCWSTR id, PCWSTR path) { (void)id; out("grant", path); return S_OK; }
__declspec(dllexport) HRESULT WINAPI HcsRevokeVmAccess(PCWSTR id, PCWSTR path) { (void)id; out("revoke", path); return S_OK; }
__declspec(dllexport) HRESULT WINAPI HcsWaitForComputeSystemExit(HCS_SYSTEM s, DWORD ms, PWSTR *doc)
{
    (void)s;
    if (doc) *doc = NULL;
    char v[32];
    DWORD n = GetEnvironmentVariableA("VSLOP_STUB_HCS_RUN_MS", v, sizeof v);
    ULONGLONG run = n && n < sizeof v ? strtoull(v, NULL, 10) : 1500;
    for (DWORD waited = 0;; waited += 50) {
        if (ended || (started && GetTickCount64() - start_ms >= run)) { out("exit", NULL); return S_OK; }
        if (waited >= ms) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        Sleep(50);
    }
}
static HRESULT make_file(const char *what, PCWSTR path)
{
    out(what, path);
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    CloseHandle(h);
    return S_OK;
}
__declspec(dllexport) HRESULT WINAPI HcsCreateEmptyGuestStateFile(PCWSTR path) { return make_file("guest-state", path); }
__declspec(dllexport) HRESULT WINAPI HcsCreateEmptyRuntimeStateFile(PCWSTR path) { return make_file("runtime-state", path); }
