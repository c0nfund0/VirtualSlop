/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * sandbox_win.c - the Windows side of the process sandbox (core/sandbox.h).
 *
 * What runs in vslop.exe after start-up (files, pipes and listeners open,
 * before the first partition is made, so WHvCreatePartition() itself runs
 * under all of it, as it does again at every reset):
 * 1. A job object holding vslop alone: one active process (no child
 *    processes), kill on close, and UI limits that do not touch the window
 *    or the clipboard: no desktop switching, display settings, ExitWindows
 *    or SystemParametersInfo changes.
 * 2. Process mitigation policies (SetProcessMitigationPolicy, looked up at
 *    run time): no dynamic code (no new executable memory), strict handle
 *    checks (a bad handle raises an exception instead of being used), no
 *    extension points (AppInit DLLs, legacy hooks, Winsock LSPs), no
 *    images from remote shares or with the low integrity label, System32
 *    preferred, no non-system fonts, no child processes.
 * 3. Every privilege of the token removed except SeChangeNotifyPrivilege
 *    (traversal; Windows expects it). An elevated vslop (or the service's
 *    virtual account) loses SeDebug, SeImpersonate, SeBackup... for good.
 * -cpu-limit (core/cpu_prio.h) is a CPU rate hard cap on the job of step 1;
 * without the job there is no cap (a note).
 *    With -mem-pages large or auto, SeLockMemoryPrivilege stays until guest
 *    RAM is allocated, before the guest runs: the large-page allocation
 *    needs it, and vslop.c's ram_alloc_large() then removes it whatever
 *    happened (taken away here, the right could never be used: -mem-pages
 *    failed for every account that had it).
 * Each step fails soft: a note in the status line, never an exit.
 *
 * Not done, and why (SECURITY.md "The process sandbox"):
 * - AppContainer / restricted token / low integrity: these need vslop to
 *   start itself again in the restricted context, and nothing documents
 *   that WHvCreatePartition() works from one (WHP's partition device
 *   carries its own access check); an experiment on the bench comes first
 *   (docs/CODING.md 4.3). Lowering integrity in place would also stop the
 *   -tpm/-bios-vars saves, snapshots, -agent-dir and -share writes, which
 *   go to the owner's medium-integrity folders.
 * - Win32k lockdown (ProcessSystemCallDisablePolicy): the window, the
 *   clipboard and the notification-area icon all need win32k.
 * - Microsoft-signed images only: a MinGW-built vslop.exe and any
 *   antivirus DLL would be refused.
 */
#include "core/sandbox.h"
#include "core/cpu_prio.h"   /* -cpu-limit: a cap on this job */
#include <windows.h>
#ifdef _MSC_VER
#pragma comment(lib, "advapi32.lib")   /* the token calls */
#endif

/* Documented values (winnt.h of the Windows 10 SDK); older MinGW headers
 * lack some of the classes, so they are written out here. Each policy's
 * structure is one DWORD of flags. */
enum {
    MP_DYNAMIC_CODE = 2, MP_STRICT_HANDLE = 3, MP_EXTENSION_POINT = 6,
    MP_FONT = 9, MP_IMAGE_LOAD = 10, MP_CHILD_PROCESS = 13,
};
typedef BOOL (WINAPI *SetPMP)(int policy, PVOID buf, SIZE_T len);

/* -cpu-limit: CpuRate counts hundredths of a percent of all the logical
 * processors together (JOBOBJECT_CPU_RATE_CONTROL_INFORMATION). */
static void sbx_cpu_limit(HANDLE j)
{
    if (!g_cpu_limit) return;
    if (!j) {
        fprintf(stderr, "vslop: -cpu-limit %d: not set (the sandbox's job object could not be made or joined); "
                "running without a limit\n", g_cpu_limit);
        return;
    }
    JOBOBJECT_CPU_RATE_CONTROL_INFORMATION cr;
    memset(&cr, 0, sizeof cr);
    cr.ControlFlags = JOB_OBJECT_CPU_RATE_CONTROL_ENABLE | JOB_OBJECT_CPU_RATE_CONTROL_HARD_CAP;
    cr.CpuRate = (DWORD)g_cpu_limit * 100u;
    if (!SetInformationJobObject(j, JobObjectCpuRateControlInformation, &cr, sizeof cr))
        fprintf(stderr, "vslop: -cpu-limit %d: Windows refused the job's CPU rate cap (error %lu); running without a limit\n",
                g_cpu_limit, GetLastError());
    else
        fprintf(stderr, "vslop: CPU limit: %d%% of this computer's CPU time (all logical processors together; a hard cap)\n",
                g_cpu_limit);
}

static HANDLE sbx_job(void)
{
    HANDLE j = CreateJobObjectW(NULL, NULL);
    if (!j) { sandbox_note("job object: cannot make one (error %lu)", GetLastError()); return NULL; }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    memset(&li, 0, sizeof li);
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    li.BasicLimitInformation.ActiveProcessLimit = 1;
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui;
    ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS |
                             JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS;
    if (!SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof li)) {
        sandbox_note("job object: limits refused (error %lu)", GetLastError());
        CloseHandle(j);
        return NULL;
    }
    int uiok = SetInformationJobObject(j, JobObjectBasicUIRestrictions, &ui, sizeof ui) != 0;
    if (!AssignProcessToJobObject(j, GetCurrentProcess())) {
        sandbox_note("job object: vslop could not join it (error %lu; already in a job that forbids it?)", GetLastError());
        CloseHandle(j);
        return NULL;
    }
    /* the handle stays open for the process's life: closing it would end vslop */
    sandbox_note("job object (one process, no children%s)", uiok ? ", UI limits" : "; UI limits refused");
    return j;
}

static void sbx_mitigations(void)
{
    HMODULE k = GetModuleHandleA("kernel32.dll");
    SetPMP set = k ? (SetPMP)(void (*)(void))GetProcAddress(k, "SetProcessMitigationPolicy") : NULL;
    if (!set) { sandbox_note("mitigation policies: not in this Windows"); return; }
    static const struct { int policy; DWORD flags; const char *name; } m[] = {
        { MP_DYNAMIC_CODE, 0x1, "no dynamic code" },
        { MP_STRICT_HANDLE, 0x3, "strict handles" },
        { MP_EXTENSION_POINT, 0x1, "no extension points" },
        { MP_IMAGE_LOAD, 0x7, "no remote/low-label images" },
        { MP_FONT, 0x1, "system fonts only" },
        { MP_CHILD_PROCESS, 0x1, "no child processes" },
    };
    char ok[256] = "", bad[256] = "";
    for (size_t i = 0; i < sizeof m / sizeof m[0]; i++) {
        /* -gpu3d (g_sandbox_lite, host/host_gpu3d.c): the GPU driver's
         * shader compilers make executable memory; the rest stays */
        if (g_sandbox_lite && m[i].policy == MP_DYNAMIC_CODE) {
            sandbox_note("%s: dynamic code allowed", g_sandbox_lite);
            continue;
        }
        DWORD f = m[i].flags;
        char *o = set(m[i].policy, &f, sizeof f) ? ok : bad;
        size_t n = strlen(o);
        if (o == bad) snprintf(o + n, 256 - n, "%s%s (error %lu)", n ? ", " : "", m[i].name, GetLastError());
        else snprintf(o + n, 256 - n, "%s%s", n ? ", " : "", m[i].name);
    }
    if (ok[0]) sandbox_note("mitigations: %s", ok);
    if (bad[0]) sandbox_note("mitigations refused: %s", bad);
}

static void sbx_privileges(void)
{
    HANDLE t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) {
        sandbox_note("privileges: cannot open the token (error %lu)", GetLastError());
        return;
    }
    DWORD n = 0;
    GetTokenInformation(t, TokenPrivileges, NULL, 0, &n);
    TOKEN_PRIVILEGES *tp = n ? (TOKEN_PRIVILEGES *)malloc(n) : NULL;
    if (!tp || !GetTokenInformation(t, TokenPrivileges, tp, n, &n)) {
        sandbox_note("privileges: cannot list them (error %lu)", GetLastError());
        free(tp); CloseHandle(t);
        return;
    }
    LUID keep, lock;
    int have_keep = LookupPrivilegeValueA(NULL, "SeChangeNotifyPrivilege", &keep) != 0;
    /* -mem-pages: ram_alloc_large() (vslop.c) removes it once guest RAM is allocated */
    int keep_lock = g_sandbox_keep_lockmem && LookupPrivilegeValueA(NULL, "SeLockMemoryPrivilege", &lock) != 0;
    DWORD removed = 0, failed = 0, kept_lock = 0;
    for (DWORD i = 0; i < tp->PrivilegeCount; i++) {
        LUID l = tp->Privileges[i].Luid;
        if (have_keep && l.LowPart == keep.LowPart && l.HighPart == keep.HighPart) continue;
        if (keep_lock && l.LowPart == lock.LowPart && l.HighPart == lock.HighPart) { kept_lock = 1; continue; }
        TOKEN_PRIVILEGES one;
        one.PrivilegeCount = 1;
        one.Privileges[0].Luid = l;
        one.Privileges[0].Attributes = SE_PRIVILEGE_REMOVED;
        if (AdjustTokenPrivileges(t, FALSE, &one, sizeof one, NULL, NULL) && GetLastError() == ERROR_SUCCESS) removed++;
        else failed++;
    }
    free(tp);
    CloseHandle(t);
    if (failed) sandbox_note("privileges: %lu removed, %lu could not be", removed, failed);
    else sandbox_note("privileges: %lu removed (SeChangeNotify kept%s)", removed,
                      kept_lock ? "; SeLockMemory until guest RAM is allocated" : "");
}

void host_sandbox_prepare(void) { }

void host_sandbox_apply(void)
{
    sbx_cpu_limit(sbx_job());
    sbx_mitigations();
    sbx_privileges();
    sandbox_report();
}

/* VSLOP_DEBUG=escapetest: what an escaped guest would try first. */
void host_sandbox_probe(void)
{
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    wchar_t cmd[] = L"cmd.exe /c exit 0";
    if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        fprintf(stderr, "vslop: escapetest: start a program (cmd.exe): allowed\n");
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    } else fprintf(stderr, "vslop: escapetest: start a program (cmd.exe): refused (error %lu)\n", GetLastError());
    void *x = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    fprintf(stderr, "vslop: escapetest: executable memory: %s", x ? "allowed\n" : "refused");
    if (x) VirtualFree(x, 0, MEM_RELEASE);
    else fprintf(stderr, " (error %lu)\n", GetLastError());
}
