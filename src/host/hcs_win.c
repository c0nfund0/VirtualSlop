/* SPDX-License-Identifier: GPL-3.0-or-later */
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0A00
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00   /* Windows 10 and later: HCS is no older */
#endif
/*
 * hcs_win.c - hcs_run(): one -engine hcs VM from start to off (hcs_win.h,
 * docs/HCS_ENGINE.md).
 *
 *   1. checks, each refusing with what to do: an elevated vslop (HCS takes
 *      only administrators), computecore.dll (Hyper-V or the Virtual
 *      Machine Platform feature), the basic session's certificate (with a
 *      window), no disk snapshots or linked clones in the VM's folder, a
 *      disk that is not a differencing VDI;
 *   2. the disk: a .vhd/.vhdx is used as it is (refused while another
 *      vslop holds it: the native engine runs .vhd files too); any other image is
 *      converted once into <VM folder>\<name>.vhd (core/hcs_doc.h), written
 *      under a temporary name and renamed when whole. Later starts use the
 *      VHD; one older than its image (the image ran on the native engine
 *      since) is refused rather than booted stale;
 *   3. the VM's folder access for the VM (HcsGrantVmAccess on the VHD,
 *      revoked at the end), the compute system made from
 *      hcs_doc_create()'s document (it ends with vslop's process:
 *      ShouldTerminateOnLastHandleClosed), started, and given every host
 *      GPU with -gpu partition (a refusal ends the run: asked for, not
 *      silently dropped);
 *   4. the control port (-control) with ctl/hcs_ctl.c's commands;
 *   5. the window (hcs_view_win.c) on this thread, or with -display none
 *      the console (Ctrl-C asks the guest to shut down, a second Ctrl-C
 *      switches the VM off), until the VM is off.
 *
 * Threads and ownership: hcs_waiter() owns the compute system handle
 * after the start (waits for its exit, terminates it); hcs_asker() makes
 * one shutdown request; requests from the control port, the window and
 * Ctrl-C only set the atomics in HcsState and signal `wake`. The window
 * runs on the main thread (hcs_view_win.c: an STA).
 *
 * Attackers: vm.cfg and the disk image are files the user opens (sizes
 * from the disk layer, the header through hcs_disk_header_ok(), every
 * value into the documents through core/json_w.h); control-port peers
 * through control.c's rules and hcs_ctl.c's strict parsing. Text HCS
 * returns is printed as printable ASCII only. The guest runs under
 * Hyper-V and never reaches this process.
 *
 * HCS's declarations are from Microsoft's public documentation (the
 * Windows SDK's computecore.h is not needed: the DLL is loaded at run
 * time); the order of calls is the one tools/gpup-hcs/gpup_hcs_probe.c
 * ran on the owner's host (research/gpup-hcs, docs/GPUP_PLAN.md 5.8-5.14).
 */
#include "host/hcs_win.h"
#include <objbase.h>
#include <sddl.h>
#include <aclapi.h>   /* the discs' read-only access entries */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <wctype.h>
#include <wincrypt.h>
#include "core/base.h"
#include "core/hcs_doc.h"
#include "core/json_w.h"
#include "bios/bios_disk.h"
#include "disk/disk_copy.h"
#include "disk/disk_snap.h"
#include "disk/disk_chain.h"
#include "disk/linked_clones.h"
#include "disk/vhd_write.h"
#include "ctl/control.h"
#include "ctl/hcs_ctl.h"
#include "core/sign_key.h"
#include "core/uefi_vars.h"
#include "ui_vmwin.h"   /* VMC_*: the window's Machine menu */
#include "host/win_acl.h"
#include "host/vmgs_seal_win.h"
extern const char *host_pipe_owner;   /* -attach-owner's SID, NULL without (host_win.c) */

#ifdef _MSC_VER
#pragma comment(lib, "advapi32.lib")
#endif

/* ---- HCS (computecore.dll), from the public documentation ---- */
typedef void *HCS_SYSTEM;
typedef void *HCS_OPERATION;
typedef HCS_OPERATION (WINAPI *pfnHcsCreateOperation)(void *, void *);
typedef void (WINAPI *pfnHcsCloseOperation)(HCS_OPERATION);
typedef HRESULT (WINAPI *pfnHcsWaitForOperationResult)(HCS_OPERATION, DWORD, PWSTR *);
typedef HRESULT (WINAPI *pfnHcsCreateComputeSystem)(PCWSTR, PCWSTR, HCS_OPERATION, const SECURITY_DESCRIPTOR *, HCS_SYSTEM *);
typedef HRESULT (WINAPI *pfnHcsSystemOp)(HCS_SYSTEM, HCS_OPERATION, PCWSTR);
typedef HRESULT (WINAPI *pfnHcsModifyComputeSystem)(HCS_SYSTEM, HCS_OPERATION, PCWSTR, HANDLE);
typedef void (WINAPI *pfnHcsCloseComputeSystem)(HCS_SYSTEM);
typedef HRESULT (WINAPI *pfnHcsVmAccess)(PCWSTR, PCWSTR);
typedef HRESULT (WINAPI *pfnHcsWaitForComputeSystemExit)(HCS_SYSTEM, DWORD, PWSTR *);

static struct {
    pfnHcsCreateOperation CreateOperation;
    pfnHcsCloseOperation CloseOperation;
    pfnHcsWaitForOperationResult Wait;
    pfnHcsCreateComputeSystem Create;
    pfnHcsSystemOp Start, Terminate, ShutDown;
    pfnHcsModifyComputeSystem Modify;
    pfnHcsCloseComputeSystem Close;
    pfnHcsVmAccess Grant, Revoke;
    pfnHcsWaitForComputeSystemExit WaitExit;
    pfnHcsSystemOp Pause, Resume;              /* optional: Machine > Pause */
    HRESULT (WINAPI *CreateGuestState)(PCWSTR);   /* HcsCreateEmptyGuestStateFile */
    HRESULT (WINAPI *CreateRuntimeState)(PCWSTR); /* HcsCreateEmptyRuntimeStateFile: a vTPM's */
} hcs;

#define HCS_OP_TIMEOUT_MS   120000u     /* one HCS call's operation */
#ifndef HCS_E_ACCESS_DENIED
#define HCS_E_ACCESS_DENIED 0x8037011Bul
#endif

static void hcs_load(void)
{
    HMODULE cc = LoadLibraryExW(L"computecore.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!cc)
        die("-engine hcs: computecore.dll is not on this Windows. The Host Compute Service comes with the\n"
            "\"Virtual Machine Platform\" or \"Hyper-V\" Windows feature: turn one on (Windows Features), reboot,\n"
            "and start again.");
    struct { void **slot; const char *name; } want[] = {
        { (void **)&hcs.CreateOperation, "HcsCreateOperation" }, { (void **)&hcs.CloseOperation, "HcsCloseOperation" },
        { (void **)&hcs.Wait, "HcsWaitForOperationResult" }, { (void **)&hcs.Create, "HcsCreateComputeSystem" },
        { (void **)&hcs.Start, "HcsStartComputeSystem" }, { (void **)&hcs.Terminate, "HcsTerminateComputeSystem" },
        { (void **)&hcs.ShutDown, "HcsShutDownComputeSystem" }, { (void **)&hcs.Modify, "HcsModifyComputeSystem" },
        { (void **)&hcs.Close, "HcsCloseComputeSystem" }, { (void **)&hcs.Grant, "HcsGrantVmAccess" },
        { (void **)&hcs.Revoke, "HcsRevokeVmAccess" }, { (void **)&hcs.WaitExit, "HcsWaitForComputeSystemExit" },
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        *want[i].slot = (void *)GetProcAddress(cc, want[i].name);
        if (!*want[i].slot)
            die("-engine hcs: this Windows's computecore.dll has no %s: it is too old for this mode\n"
                "(Windows 11 or Windows Server 2022 and later)", want[i].name);
    }
    hcs.Pause = (pfnHcsSystemOp)(void (*)(void))GetProcAddress(cc, "HcsPauseComputeSystem");
    hcs.Resume = (pfnHcsSystemOp)(void (*)(void))GetProcAddress(cc, "HcsResumeComputeSystem");
    hcs.CreateGuestState = (HRESULT (WINAPI *)(PCWSTR))(void (*)(void))GetProcAddress(cc, "HcsCreateEmptyGuestStateFile");
    hcs.CreateRuntimeState = (HRESULT (WINAPI *)(PCWSTR))(void (*)(void))GetProcAddress(cc, "HcsCreateEmptyRuntimeStateFile");
}

/* Can this host give an HCS VM a virtual TPM? x64 (this build), Windows
 * 11 24H2 (build 26100) or later, and the full Hyper-V feature (its
 * management service, vmms): the Virtual Machine Platform alone has the
 * compute service but no vTPM (research/hcs-tpm on the owner's host).
 * 1 = yes; else why says why not. */
static int hcs_tpm_capable(char *why, size_t n)
{
    typedef LONG (WINAPI *pRtlGetVersion)(OSVERSIONINFOW *);
    OSVERSIONINFOW v;
    memset(&v, 0, sizeof v);
    v.dwOSVersionInfoSize = sizeof v;
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    pRtlGetVersion gv = nt ? (pRtlGetVersion)(void (*)(void))GetProcAddress(nt, "RtlGetVersion") : NULL;
    if (!gv || gv(&v) != 0 || v.dwBuildNumber < 26100) {
        snprintf(why, n, "Windows 11 24H2 (build 26100) or later is needed for an HCS VM's vTPM (this is build %lu)",
                 (unsigned long)v.dwBuildNumber);
        return 0;
    }
    SC_HANDLE sc = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT), s = sc ? OpenServiceW(sc, L"vmms", SERVICE_QUERY_STATUS) : NULL;
    if (s) CloseServiceHandle(s);
    if (sc) CloseServiceHandle(sc);
    if (!s) {
        snprintf(why, n, "an HCS VM's vTPM needs the full Hyper-V Windows feature (the Virtual Machine Platform alone has none)");
        return 0;
    }
    return 1;
}

/* Member of the local "Hyper-V Administrators" group (S-1-5-32-578)? */
static int hcs_hyperv_admin(void)
{
    BYTE sid[SECURITY_MAX_SID_SIZE];
    DWORD n = sizeof sid;
    BOOL member = FALSE;
    if (!CreateWellKnownSid(WinBuiltinHyperVAdminsSid, NULL, sid, &n)) return 0;
    return CheckTokenMembership(NULL, sid, &member) && member;
}

static int hcs_elevated(void)
{
    HANDLE tok;
    TOKEN_ELEVATION e;
    DWORD n = 0;
    memset(&e, 0, sizeof e);
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return 0;
    int ok = GetTokenInformation(tok, TokenElevation, &e, sizeof e, &n) && e.TokenIsElevated;
    CloseHandle(tok);
    return ok;
}

/* UTF-8 (vm.cfg's text) to UTF-16 for HCS; NULL for text that is not
 * valid UTF-8 (fail closed: never a lossy conversion). malloc'ed. */
static wchar_t *hcs_wide(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof *w);
    if (w && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n) != n) { free(w); w = NULL; }
    return w;
}

/* A result document from HCS, as printable ASCII (it may quote paths). */
static void hcs_print_doc(const char *what, PWSTR doc)
{
    if (!doc || !*doc) return;
    char line[1024];
    size_t j = 0;
    for (const wchar_t *w = doc; *w && j + 1 < sizeof line; w++) line[j++] = *w >= 0x20 && *w < 0x7f ? (char)*w : '.';
    line[j] = 0;
    vlog(LOG_NOTE, "%s: HCS says: %s", what, line);
}

/* One HCS call's operation, waited for; its final HRESULT. */
static HRESULT hcs_finish(const char *what, HCS_OPERATION op, HRESULT hr)
{
    PWSTR doc = NULL;
    if (SUCCEEDED(hr)) hr = hcs.Wait(op, HCS_OP_TIMEOUT_MS, &doc);
    if (FAILED(hr)) {
        vlog(LOG_WARN, "%s: 0x%08lX%s", what, (unsigned long)hr,
             (unsigned long)hr == HCS_E_ACCESS_DENIED ? " (access denied: vslop must run elevated)" : "");
        hcs_print_doc(what, doc);
    } else {
        log_debug("hcs", "%s: done", what);
    }
    if (doc) LocalFree(doc);
    hcs.CloseOperation(op);
    return hr;
}

static HRESULT hcs_call(const char *what, HCS_SYSTEM sys, pfnHcsSystemOp fn, PCWSTR opts)
{
    HCS_OPERATION op = hcs.CreateOperation(NULL, NULL);
    if (!op) return E_OUTOFMEMORY;
    return hcs_finish(what, op, fn(sys, op, opts));
}

/* The compute system's id: a random (version 4) GUID's text. */
static int hcs_new_id(char out[40])
{
    uint8_t g[16];
    if (!host_random(g, sizeof g)) return 0;
    g[6] = (uint8_t)((g[6] & 0x0F) | 0x40);
    g[8] = (uint8_t)((g[8] & 0x3F) | 0x80);
    snprintf(out, 40, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", g[0], g[1], g[2], g[3],
             g[4], g[5], g[6], g[7], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
    return 1;
}

/* This process's user SID as text (the basic-session pipe's AccessSids). */
static int hcs_user_sid(char *out, size_t n)
{
    HANDLE tok;
    union { TOKEN_USER u; BYTE b[256]; } buf;
    DWORD len = 0;
    LPSTR s = NULL;
    int ok = 0;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return 0;
    if (GetTokenInformation(tok, TokenUser, buf.b, sizeof buf, &len) && ConvertSidToStringSidA(buf.u.User.Sid, &s)) {
        ok = strlen(s) < n;
        if (ok) memcpy(out, s, strlen(s) + 1);
        LocalFree(s);
    }
    CloseHandle(tok);
    return ok;
}

/* ------------------------------------------------------------ the disk */
static const char *hcs_base(const char *p)
{
    const char *b = p;
    for (; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') b = p + 1;
    return b;
}

/* path's folder (with no trailing separator) into out; "." without one */
static void hcs_folder(const char *path, char *out, size_t n)
{
    size_t b = (size_t)(hcs_base(path) - path);
    while (b > 1 && (path[b - 1] == '\\' || path[b - 1] == '/') && path[b - 2] != ':') b--;
    if (!b) snprintf(out, n, ".");
    else snprintf(out, n, "%.*s", (int)b, path);
}

typedef struct { Disk *d; } HcsSrc;
static int hcs_src_read(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    Disk *d = ((HcsSrc *)ctx)->d;
    return n % 512 == 0 && off % 512 == 0 && disk_rw(d, off / 512, n / 512, (uint8_t *)buf, 0);
}
static int hcs_dst_write(void *ctx, uint64_t off, const void *buf, uint32_t n)
{
    return host_pwrite(*(HostFile *)ctx, off, buf, n);
}
static void hcs_progress(void *ctx, uint64_t done, uint64_t total)
{
    DcProg *pg = (DcProg *)ctx;
    (void)total;
    dcopy_progress(pg, done - pg->done);
}

/* Converts the image src into a new VHD at vhd (via vhd.part). Dies on a failure. */
static void hcs_convert(const char *src, const char *vhd)
{
    Disk d;
    if (!disk_open(&d, src, 0, 512)) die("-engine hcs: cannot open %s to convert it", src);
    uint64_t size = d.nsec * 512;
    char part[1100];
    if (snprintf(part, sizeof part, "%s.part", vhd) >= (int)sizeof part) die("-engine hcs: the VHD's path is too long");
    uint64_t free_b = host_free_space(vhd, NULL, 0);
    if (free_b != UINT64_MAX && free_b < size / 2)   /* zero blocks are not stored: a rough floor, not a promise */
        vlog(LOG_WARN, "-engine hcs: %llu MB free for a %llu MB disk: the VHD may not fit", (unsigned long long)(free_b >> 20),
             (unsigned long long)(size >> 20));
    HostFile o;
    int ro = 0;
    if (!host_save_file(part, "", 0) || !host_open(&o, part, 1, &ro) || ro)   /* created empty (a stale .part replaced), then written */
        die("-engine hcs: cannot create %s", part);
    VhdWriteJob j;
    memset(&j, 0, sizeof j);
    j.size = size;
    if (!host_random(j.id, sizeof j.id)) { host_close(o); die("-engine hcs: no random bytes for the VHD's id"); }
    j.timestamp = (uint32_t)((uint64_t)time(NULL) - 946684800ull);   /* since 2000-01-01 */
    HcsSrc s = { &d };
    DcProg pg;
    memset(&pg, 0, sizeof pg);
    pg.total = size;
    pg.name = hcs_base(vhd);
    pg.verb = "making";
    pg.pct = -5;
    j.rd = hcs_src_read; j.rd_ctx = &s;
    j.wr = hcs_dst_write; j.wr_ctx = &o;
    j.progress = hcs_progress; j.progress_ctx = &pg;
    char err[300];
    uint64_t stored = 0;
    int ok = vhd_write_dynamic(&j, &stored, err, sizeof err) && host_flush(o);
    host_close(o);
    if (!ok || !host_dsnap.rename_dir(part, vhd)) {
        host_dsnap.remove(part);
        die("-engine hcs: making %s from %s failed: %s", hcs_base(vhd), hcs_base(src), ok ? "cannot rename the finished file" : err);
    }
    vlog(LOG_NOTE, "-engine hcs: %s made from %s (%llu MB disk, %llu MB stored); from now on the VM runs on it and "
                   "%s is not written while the engine is hcs", hcs_base(vhd), hcs_base(src), (unsigned long long)(size >> 20),
         (unsigned long long)(stored * 2), hcs_base(src));
}

/* Steps 1-2 for the disk: vhd (absolute, UTF-16) is what the VM runs on. */
static wchar_t *hcs_prepare_disk(const HcsRun *r)
{
    char folder[1024], vhd[1024], err[400], p[1100];
    hcs_folder(r->cfg ? r->cfg : r->disk, folder, sizeof folder);
    int k = hcs_disk_plan(r->disk, r->cfg ? folder : NULL, vhd, sizeof vhd, err, sizeof err);
    if (!k) die("-engine hcs: %s", err);
    /* a VHD or VHDX VM's snapshots are differencing VHDs or VHDXs (disk_chain.h):
     * r->disk is the current one, which Hyper-V runs with its parents as it is */
    snprintf(p, sizeof p, "%s\\%s", folder, DSNAP_FILE);
    if (r->cfg && host_path_exists(p) && k != HCS_DISK_USE)
        die("-engine hcs: this VM has disk snapshots (%s): the HCS engine does not take them yet.\n"
            "Delete them (vslop -snapshot VM delete NAME) or run the VM on the native engine.", DSNAP_FILE);
    snprintf(p, sizeof p, "%s\\%s", folder, DSNAP_LINKS);
    if (r->cfg && host_path_exists(p) && k != HCS_DISK_USE)
        die("-engine hcs: other VMs are linked clones of this one (%s): the HCS engine does not take them yet", DSNAP_LINKS);
    if (k == HCS_DISK_USE) {   /* the native engine may run on the same VHD (disk_vhd.h): its lock refuses, with what to do */
        HostFile f;
        int ro = 0;
        if (host_open(&f, vhd, 1, &ro)) host_close(f);
        else if (ro == HOST_OPEN_BUSY)
            die("-engine hcs: %s is in use (a vslop running a VM on it with the native engine?): shut that VM down first", hcs_base(vhd));
    }
    if (k == HCS_DISK_CONVERT) {
        HostFile f;
        int ro = 0;
        uint8_t h[512];
        if (!host_open(&f, r->disk, 0, &ro)) die("-engine hcs: cannot open %s%s", r->disk, host_open_why(ro));
        int got = host_pread(f, 0, h, sizeof h);
        host_close(f);
        if (!got) die("-engine hcs: cannot read %s", r->disk);
        if (!hcs_disk_header_ok(h, sizeof h, err, sizeof err)) die("-engine hcs: %s", err);
        uint64_t ts = 0, tv = 0;
        if (!host_path_exists(vhd)) hcs_convert(r->disk, vhd);
        else if (host_dsnap.stamp(r->disk, &ts) && host_dsnap.stamp(vhd, &tv) && ts > tv)
            die("-engine hcs: %s was changed after %s was made from it (the VM ran on the native engine since?).\n"
                "Which one holds your work? To start over from %s, delete %s; to keep %s, set the disk line to it.",
                hcs_base(r->disk), hcs_base(vhd), hcs_base(r->disk), hcs_base(vhd), hcs_base(vhd));
        else vlog(LOG_NOTE, "-engine hcs: the VM runs on %s (made from %s, which is not written)", hcs_base(vhd), hcs_base(r->disk));
    }
    wchar_t *w = hcs_wide(vhd);
    if (!w) die("-engine hcs: the disk's path is not valid UTF-8");
    DWORD n = GetFullPathNameW(w, 0, NULL, NULL);
    wchar_t *full = n ? (wchar_t *)malloc((size_t)n * sizeof *full) : NULL;
    if (!full || GetFullPathNameW(w, n, full, NULL) >= n) die("-engine hcs: cannot make the disk's path absolute");
    free(w);
    return full;
}

/* ------------------------------------------------- the running VM */
typedef struct {
    HCS_SYSTEM sys;                 /* hcs_waiter()'s after the start */
    HANDLE ended;                   /* manual-reset: the VM is off */
    HANDLE wake;                    /* auto-reset: a request came */
    volatile LONG running;          /* 1 from the start until the exit */
    volatile LONG shutdown_asked;   /* 1: a request is wanted; 2: sent */
    volatile LONG poweroff_asked;
    volatile LONG off_failed;       /* the last switching off failed: its HRESULT (stat says so) */
    volatile LONG cleaning;         /* the VM is off, vslop cleans up (stat: "off, cleaning up") */
    int headless;                   /* -display none: no window (the control port's "window" says so) */
    volatile LONGLONG deadline;     /* GetTickCount64() to switch off at, 0 = none */
    volatile LONG ctrl_c;
    int gpu;                        /* GPU_PARTITION: given */
    volatile LONG paused;
    char vhd_name[260];
    uint32_t memory_mb;
    int cpus;
} HcsState;
static HcsState hs;
static SRWLOCK hs_pause_lock = SRWLOCK_INIT;   /* the window's Machine > Pause and the control port's pause/resume */

/* Pause (on) or resume the VM: idempotent, one caller at a time, so the
 * window, its title and `stat` agree. *was: paused before. 1 = done (or
 * already so); 0 with the reason in msg. */
static int hcs_set_paused(int on, int *was, char *msg, size_t n)
{
    AcquireSRWLockExclusive(&hs_pause_lock);
    int ok = 0;
    *was = hs.paused != 0;
    if (!hs.running) snprintf(msg, n, "the VM is off");
    else if (*was == (on != 0)) ok = 1;
    else {
        pfnHcsSystemOp fn = on ? hcs.Pause : hcs.Resume;
        HRESULT hr = fn ? hcs_call(on ? "pausing the VM" : "resuming the VM", hs.sys, fn, NULL) : E_NOTIMPL;
        if (!fn) snprintf(msg, n, "this Windows's compute service cannot pause a VM");
        else if (FAILED(hr)) snprintf(msg, n, "%s failed (0x%08lX)", on ? "pausing" : "resuming", (unsigned long)hr);
        else { InterlockedExchange(&hs.paused, on ? 1 : 0); ok = 1; }
    }
    ReleaseSRWLockExclusive(&hs_pause_lock);
    return ok;
}
static int hcs_ctl_pause(void *ctx, int on, int *was, char *msg, size_t n) { (void)ctx; return hcs_set_paused(on, was, msg, n); }
/* the manager's View: the window to the front, or why there is none */
static int hcs_ctl_window(void *ctx, char *msg, size_t n)
{
    (void)ctx;
    if (hcs_view_front()) return 1;
    if (hs.cleaning) snprintf(msg, n, "the VM is off; vslop is cleaning up");
    else if (hs.headless) snprintf(msg, n, "this VM was started without a window (-display none); it runs on: shut it down to get one at the next start");
    else snprintf(msg, n, "the VM's window could not be opened (vslop's console.log says why); the VM runs on: shut it down, then start it again");
    return 0;
}

static int hcs_ask_shutdown(void *ctx, unsigned seconds)
{
    (void)ctx;
    if (!hs.running) return 0;
    if (seconds) {
        LONGLONG at = (LONGLONG)GetTickCount64() + (LONGLONG)seconds * 1000;
        LONGLONG old = hs.deadline;
        if (!old || at < old) InterlockedExchange64(&hs.deadline, at);   /* the earliest deadline asked wins */
    }
    InterlockedCompareExchange(&hs.shutdown_asked, 1, 0);
    SetEvent(hs.wake);
    return 1;
}
static void hcs_ask_poweroff(void *ctx)
{
    (void)ctx;
    InterlockedExchange(&hs.poweroff_asked, 1);
    SetEvent(hs.wake);
}
static void hcs_stat(void *ctx, char *out, size_t n)
{
    (void)ctx;
    LONGLONG dl = hs.deadline;
    long long left = dl ? (dl - (LONGLONG)GetTickCount64()) / 1000 : -1;
    snprintf(out, n,
             "paused %d, engine hcs\n"
             "engine: hcs (Hyper-V's Host Compute Service)\n"
             "state: %s%s%s\n"
             "disk: %s\n"
             "memory: %u MB\ncpus: %d\n"
             "gpu: %s\n",
             hs.paused != 0, !hs.running ? (hs.cleaning ? "off, cleaning up" : "off") : hs.paused ? "paused" : hs.shutdown_asked ? "running, shutdown asked" : "running",
             left >= 0 && hs.running ? (left > 0 ? ", switching off soon" : ", switching off") : "",
             hs.running && hs.off_failed ? (hs.poweroff_asked ? ", switching off failed: trying again" : ", switching off failed") : "",
             hs.vhd_name, hs.memory_mb, hs.cpus, hs.gpu ? "partition (every host GPU, Mirror)" : "none");
    size_t l = strlen(out);
    hcs_audio_stat(out + l, n - l);
}
/* the control port's mic: on 1/0 sets the switch, -1 only asks; the switch, or -1 = no sound */
static int hcs_ctl_mic(void *ctx, int on)
{
    (void)ctx;
    if (!hcs_audio_on()) return -1;
    if (on >= 0) hcs_audio_mic_set(on);
    return hcs_audio_mic();
}

/* One shutdown request through the guest's integration service. */
static DWORD WINAPI hcs_asker(void *arg)
{
    (void)arg;
    if (hs.paused) {   /* a paused guest cannot take the request: resumed first */
        int was;
        char why[200];
        if (hcs_set_paused(0, &was, why, sizeof why)) vlog(LOG_NOTE, "-engine hcs: the VM was paused: resumed, so the guest can shut down");
        else vlog(LOG_WARN, "-engine hcs: the VM is paused and %s: the shutdown request waits; poweroff switches it off", why);
    }
    /* the integration service's form first: the call without options
     * fails on Windows 11 (0x80070032, "not supported") and is the fallback */
    JsonW w;
    jw_init(&w);
    wchar_t *opts = hcs_doc_shutdown(&w) ? hcs_wide(jw_text(&w)) : NULL;
    jw_free(&w);
    HRESULT hr = opts ? hcs_call("asking the guest to shut down (integration service)", hs.sys, hcs.ShutDown, opts) : E_OUTOFMEMORY;
    free(opts);
    if (FAILED(hr)) hr = hcs_call("asking the guest to shut down", hs.sys, hcs.ShutDown, NULL);
    if (FAILED(hr)) vlog(LOG_WARN, "-engine hcs: the guest did not take the shutdown request; poweroff switches it off");
    return 0;
}

static DWORD WINAPI hcs_waiter(void *arg)
{
    (void)arg;
    int errors = 0;   /* failures in a row that are not a timeout */
    for (;;) {
        PWSTR doc = NULL;
        ULONGLONG t0 = GetTickCount64();
        HRESULT hr = hcs.WaitExit(hs.sys, 500, &doc);
        if (hr == S_OK) {
            hcs_print_doc("the VM ended", doc);
            if (doc) LocalFree(doc);
            break;
        }
        if (doc) LocalFree(doc);
        if (hr == HRESULT_FROM_WIN32(ERROR_TIMEOUT) || hr == HRESULT_FROM_WIN32(WAIT_TIMEOUT)) errors = 0;
        else if (++errors >= 20) {   /* the system is gone in a way HCS does not call an exit: done (closing
                                      * the handle ends it, ShouldTerminateOnLastHandleClosed) */
            vlog(LOG_WARN, "-engine hcs: waiting for the VM fails (0x%08lX): taking it as off", (unsigned long)hr);
            break;
        }
        if (GetTickCount64() - t0 < 100) WaitForSingleObject(hs.wake, 500);   /* an immediate answer: do not spin */
        LONGLONG dl = hs.deadline;
        static ULONGLONG off_next;
        static int off_tries;
        if ((hs.poweroff_asked || (dl && (LONGLONG)GetTickCount64() >= dl)) && GetTickCount64() >= off_next) {
            HRESULT thr = hcs_call("switching the VM off", hs.sys, hcs.Terminate, NULL);
            InterlockedExchange64(&hs.deadline, 0);
            if (SUCCEEDED(thr)) {
                InterlockedExchange(&hs.off_failed, 0);
                InterlockedExchange(&hs.poweroff_asked, 0);
                off_tries = 0;
            } else if (++off_tries < 5) {   /* again in 2 s: the control port said OK, so it is not let go */
                InterlockedExchange(&hs.off_failed, (LONG)thr);
                InterlockedExchange(&hs.poweroff_asked, 1);
                off_next = GetTickCount64() + 2000;
                vlog(LOG_WARN, "-engine hcs: switching the VM off failed (0x%08lX): trying again (%d of 5)", (unsigned long)thr, off_tries + 1);
            } else {
                InterlockedExchange(&hs.off_failed, (LONG)thr);
                InterlockedExchange(&hs.poweroff_asked, 0);
                off_tries = 0;
                vlog(LOG_ERR, "-engine hcs: switching the VM off failed 5 times (0x%08lX): the VM still runs; shut it down from inside, "
                     "or end it in an administrator PowerShell: hcsdiag kill (docs/HCS_ENGINE.md)", (unsigned long)thr);
            }
        }
        if (InterlockedCompareExchange(&hs.shutdown_asked, 2, 1) == 1) {
            HANDLE t = CreateThread(NULL, 0, hcs_asker, NULL, 0, NULL);
            if (t) CloseHandle(t);
            else vlog(LOG_WARN, "-engine hcs: cannot start the shutdown request's thread");
        }
    }
    InterlockedExchange(&hs.running, 0);
    SetEvent(hs.ended);
    return 0;
}

static BOOL WINAPI hcs_ctrl_c(DWORD type)
{
    if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT && type != CTRL_CLOSE_EVENT) return FALSE;
    if (type == CTRL_CLOSE_EVENT || InterlockedIncrement(&hs.ctrl_c) > 1) {
        fprintf(stderr, "vslop: switching the VM off\n");
        hcs_ask_poweroff(NULL);
    } else {
        fprintf(stderr, "vslop: asking the guest to shut down (Ctrl-C again switches it off)\n");
        hcs_ask_shutdown(NULL, 0);
    }
    return TRUE;
}

/* The window's close button (hcs_view_win.c). */
static int hcs_on_close(void *ctx, HWND owner)
{
    (void)ctx;
    if (hs.shutdown_asked) {
        if (MessageBoxW(owner, L"The guest was asked to shut down and has not yet.\n\nSwitch the VM off now? Unsaved work in it is lost.",
                        L"VirtualSlop", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES)
            hcs_ask_poweroff(NULL);
        return 0;
    }
    int a = MessageBoxW(owner, L"Shut the VM down?\n\nYes: ask Windows in the VM to shut down (the window closes when it is off).\n"
                               L"No: switch the VM off now (unsaved work in it is lost).\nCancel: keep it running.",
                        L"VirtualSlop", MB_YESNOCANCEL | MB_ICONQUESTION);
    if (a == IDYES) hcs_ask_shutdown(NULL, 0);
    else if (a == IDNO) hcs_ask_poweroff(NULL);
    return 0;   /* the window closes with the VM */
}

/* The window's Machine menu (hcs_view_win.c) */
static int hcs_machine(void *ctx, int cmd, char *msg, size_t n)
{
    (void)ctx;
    if (!hs.running) { snprintf(msg, n, "the VM is off"); return 0; }
    switch (cmd) {
    case VMC_PAUSE: {   /* the menu toggles */
        int was;
        return hcs_set_paused(hs.paused == 0, &was, msg, n);
    }
    case VMC_POWER_BUTTON: return hcs_ask_shutdown(NULL, 0);
    case VMC_POWEROFF: hcs_ask_poweroff(NULL); return 1;
    }
    return 0;
}
static int hcs_paused(void *ctx) { (void)ctx; return hs.paused != 0; }

/* Before the VM starts, a Linux guest with Secure Boot: this VM's module
 * signing key (core/sign_key.h) into the guest state file's MokList, so
 * shim trusts the modules signed with it (dxgkrnl for the GPU partition,
 * built by the guest's DKMS and signed through the host: ctl/sign_svc.h;
 * docs/HCS_ENGINE.md "Guest state and the module signing key"). The key:
 * the "file" key the VM already has, else one in the host's TPM, else a
 * new "file" key. Returns it open for the signing service (NULL: none).
 * Never fatal: the VM boots without it, the module is refused. */
static SignKey *hcs_mok(const HcsRun *r, const char *vmgs, const char *folder)
{
    char err[600], name[200], path[1100];
    SignKey *k = NULL;
    const uint8_t *der = NULL;
    size_t n = 0;
    snprintf(name, sizeof name, "%s", r->name && *r->name ? r->name : "VM");
    static int registered;
    if (!registered++) {
        sign_key_register(&sign_key_file_provider);
        sign_key_register(&sign_key_tpm_provider);
    }
    const char *prov = "file";
    snprintf(path, sizeof path, "%s\\vslop-mok.der", folder);
    if (!host_path_exists(path)) {
        snprintf(path, sizeof path, "%s\\vslop-mok-tpm.der", folder);
        if (host_path_exists(path) || sign_key_tpm_available()) prov = "tpm";
    }
    if (!sign_key_open(prov, folder, name, 1, &k, err, sizeof err) || !k->ops->cert(k, &der, &n, err, sizeof err)) {
        vlog(LOG_WARN, "-engine hcs: the module signing key (%s): %s", prov, err);
        sign_key_close(k);
        return NULL;
    }
    char what[300];
    k->ops->describe(k, what, sizeof what);
    log_debug("hcs", "hcs: module signing key: %s", what);
    if (!host_path_exists(vmgs)) {
        vlog(LOG_NOTE, "-engine hcs: a new guest state file: the module signing key goes into it after the first boot");
        return k;
    }
    int enc = uefi_vmgs_file_encrypted(vmgs, err, sizeof err);
    if (enc != 0) {
        if (enc > 0) vlog(LOG_NOTE, "-engine hcs: the guest state file is encrypted (vTPM): MokList is not written");
        else vlog(LOG_WARN, "-engine hcs: the guest state file: %s", err);
        return k;
    }
    int rc = uefi_vmgs_mok_file(vmgs, der, n, err, sizeof err);
    if (rc == 1) vlog(LOG_NOTE, "-engine hcs: this VM's module signing key (%s) is now in the guest's MokList", prov);
    else if (rc == 0) vlog(LOG_WARN, "-engine hcs: MokList: %s", err);
    else log_debug("hcs", "hcs: the module signing key is in MokList already");
    return k;
}

/* After the compute system exists: everything torn down (no die() in
 * between: the access entry and the system are cleaned up first). */
/* A vTPM's state where the guest state file cannot be made private (a
 * volume without access lists: FAT, exFAT; the owner's G:, run hcs-t4):
 * there the file is kept only sealed, FILE.vsenc (vmgs_seal_win.c: the key
 * wrapped by the host's TPM); while the VM runs, the plain file lives in
 * an owner-only NTFS folder of this user, %LOCALAPPDATA%\VirtualSlop\
 * state\<id>\ (<id>: 16 hex digits of the SHA-256 of the file's path, so
 * the same path finds it again), with the runtime state file next to it.
 * At the end it is sealed back and the plain copy deleted; a run that did
 * not end leaves it there, and the next start uses it (newer than the
 * sealed one). A plain file found at the path (from before) is copied in,
 * and deleted after the first seal. */
typedef struct {
    int on, migrate;
    wchar_t home[1100], sealed[1100], plain[1100], name[24];
} HcsSeal;
static HcsSeal hseal;

/* a\\b into out[cap]; 0 when it does not fit (nothing usable in out) */
static int hcs_join(wchar_t *out, size_t cap, const wchar_t *a, const wchar_t *b)
{
    size_t la = wcslen(a), lb = wcslen(b);
    out[0] = 0;
    if (la >= cap || lb >= cap || la + 1 + lb >= cap) return 0;
    wmemcpy(out, a, la);
    out[la] = L'\\';
    wmemcpy(out + la + 1, b, lb + 1);
    return 1;
}

static int hcs_seal_prepare(char *vmgs, size_t vmgsn)
{
    wchar_t *h = hcs_wide(vmgs), dir[1100], top[1100], state[1100];
    if (!h) return 0;
    const char *t = getenv("VSLOP_HCS_TEST_SEAL");   /* tests (Wine's volumes keep access lists): as on FAT */
    if (wcslen(h) >= 1090 || (wacl_volume_keeps_acls(h) && !(t && !strcmp(t, "1")))) { free(h); return 0; }
    HcsSeal *z = &hseal;
    memset(z, 0, sizeof *z);
    wcscpy(z->home, h);
    free(h);
    _snwprintf(z->sealed, 1099, L"%ls.vsenc", z->home);
    wchar_t low[1100];
    size_t L = wcslen(z->home);
    for (size_t i = 0; i <= L; i++) low[i] = (wchar_t)towlower(z->home[i]);
    BYTE sum[32];
    DWORD sl = 32;
    if (!CryptHashCertificate(0, CALG_SHA_256, 0, (const BYTE *)low, (DWORD)(L * sizeof(wchar_t)), sum, &sl))
        die("-engine hcs: cannot hash the guest state file's path");
    for (int i = 0; i < 8; i++) _snwprintf(z->name + 2 * i, 3, L"%02x", sum[i]);
    const wchar_t *la = _wgetenv(L"LOCALAPPDATA");
    if (!la || !*la) die("-engine hcs: the vTPM's state on a volume without access lists needs %%LOCALAPPDATA%%");
    const wchar_t *b = z->home + L;
    while (b > z->home && b[-1] != L'\\' && b[-1] != L'/') b--;
    /* every path first: too long a %LOCALAPPDATA% makes no folder at all */
    if (!hcs_join(top, 1100, la, L"VirtualSlop") || !hcs_join(state, 1100, top, L"state") || !hcs_join(dir, 1100, state, z->name) ||
        !hcs_join(z->plain, 1100, dir, b))
        die("-engine hcs: %%LOCALAPPDATA%% is too long a path for the vTPM's private folder");
    CreateDirectoryW(top, NULL);
    CreateDirectoryW(state, NULL);
    CreateDirectoryW(dir, NULL);
    DWORD e = wacl_make_private(dir, NULL, 1);
    int test = t && !strcmp(t, "1");   /* Wine keeps no "protected" bit */
    if (e || !wacl_volume_keeps_acls(dir) || (!wacl_is_private(dir, NULL) && !test))
        die("-engine hcs: the private folder for the vTPM's state, %ls, cannot be made owner-only (error %lu)", dir, (unsigned long)e);
    char err[400];
    if (GetFileAttributesW(z->plain) != INVALID_FILE_ATTRIBUTES) {
        vlog(LOG_WARN, "-engine hcs: the guest state from a run that did not end is in %ls: used (newer than the sealed file)", z->plain);
    } else if (GetFileAttributesW(z->sealed) != INVALID_FILE_ATTRIBUTES) {
        if (!vmgs_unseal(z->sealed, z->plain, err, sizeof err))
            die("-engine hcs: cannot unseal the guest state %ls: %s (the sealed file is untouched)", z->sealed, err);
        log_debug("hcs", "hcs: unsealed %ls into %ls", z->sealed, z->plain);
    } else if (GetFileAttributesW(z->home) != INVALID_FILE_ATTRIBUTES) {
        if (!CopyFileW(z->home, z->plain, TRUE)) die("-engine hcs: cannot copy %ls into the private folder (error %lu)", z->home, GetLastError());
        z->migrate = 1;
        vlog(LOG_NOTE, "-engine hcs: %ls cannot be made private on its volume: from now on it is kept sealed (.vsenc, the key in this\n"
                       "PC's TPM); the plain file goes after this run", z->home);
    }
    if (GetFileAttributesW(z->plain) != INVALID_FILE_ATTRIBUTES) wacl_make_private(z->plain, NULL, 0);
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, z->plain, -1, vmgs, (int)vmgsn, NULL, NULL) <= 0)
        die("-engine hcs: the private folder's path is too long");
    z->on = 1;
    vlog(LOG_NOTE, "-engine hcs: the guest state is kept sealed in %ls; while the VM runs it is in %ls (yours only)", z->sealed, dir);
    return 1;
}

/* after the VM: sealed back, the plain copy deleted */
static void hcs_seal_finish(void)
{
    HcsSeal *z = &hseal;
    char how[400];
    if (!z->on) return;
    z->on = 0;
    if (GetFileAttributesW(z->plain) == INVALID_FILE_ATTRIBUTES) return;
    if (!vmgs_seal(z->plain, z->sealed, z->name, how, sizeof how)) {
        vlog(LOG_WARN, "-engine hcs: sealing the guest state failed: %s; it stays in %ls (yours only) and is used at the next start", how,
             z->plain);
        return;
    }
    if (!DeleteFileW(z->plain)) vlog(LOG_WARN, "-engine hcs: cannot delete %ls (error %lu)", z->plain, GetLastError());
    if (z->migrate && GetFileAttributesW(z->home) != INVALID_FILE_ATTRIBUTES) {
        if (DeleteFileW(z->home))
            vlog(LOG_NOTE, "-engine hcs: deleted the plain %ls (its old clusters stay on the volume until reused)", z->home);
        else vlog(LOG_WARN, "-engine hcs: cannot delete the plain %ls (error %lu): delete it by hand", z->home, GetLastError());
    }
    vlog(LOG_NOTE, "-engine hcs: the guest state is sealed in %ls (the key wrapped by %s)", z->sealed, how);
}

/* An elevated vslop (a GPU partition, or a user not in "Hyper-V
 * Administrators"; the manager's prompt) after the VM has started and
 * before any guest-facing service takes data (the agent 50126, the
 * signing service 50127, the fast view 50125, the window's view): every
 * privilege but SeChangeNotify removed from the token for good
 * (SE_PRIVILEGE_REMOVED: none can be enabled again), so code of vslop's
 * that a guest manages to subvert has no SeDebug, SeBackup, SeRestore,
 * SeTakeOwnership, SeLoadDriver, SeImpersonate, ... What stays needs none:
 * HCS calls (pause, resume, shut down, terminate, close: vmcompute checks
 * the caller's groups), revoking the VM's file access (the files' owner
 * may change their access lists), sealing the guest state (the user's TPM
 * key, files of the user's), the control pipe. The Administrators group
 * itself cannot be taken out of a running process's token; the integrity
 * level stays High (Medium is untried with HCS and the VM worker's pipe:
 * VSLOP_HCS_IL=medium tries it). The full answer, a small elevated HCS
 * broker and an unelevated vslop for everything guest-facing, is planned
 * after 0.7.0 (docs/HCS_ENGINE.md "Rights"). Returns 0 when nothing had to
 * go or all of it went (looked at again afterwards), else the error: also
 * when Windows does not say whether the token is elevated. The caller then
 * ends the VM: nothing guest-facing runs with the rights (owner,
 * 2027-01-02). VSLOP_HCS_TEST_DROP (tests): "1" drops when not elevated
 * too, "fail" acts as if the drop failed, "query" as if the question did. */
static DWORD hcs_drop_rights(void)
{
    const char *tst = getenv("VSLOP_HCS_TEST_DROP");
    HANDLE t = NULL;
    TOKEN_PRIVILEGES *have = NULL, *drop = NULL;
    DWORD n = 0, e = 0, kept = 0, removed = 0;
    LUID notify;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_ADJUST_DEFAULT | TOKEN_QUERY, &t)) {
        e = GetLastError();
        goto out;
    }
    TOKEN_ELEVATION el = { 0 };
    DWORD en = 0;
    if (!GetTokenInformation(t, TokenElevation, &el, sizeof el, &en)) { e = GetLastError(); if (!e) e = ERROR_ACCESS_DENIED; goto out; }
    if (tst && !strcmp(tst, "query")) { e = ERROR_INVALID_FUNCTION; goto out; }
    if (!el.TokenIsElevated && !tst) goto out;   /* not elevated: nothing to drop */
    if (tst && !strcmp(tst, "fail")) { e = ERROR_ACCESS_DENIED; goto out; }
    if (!LookupPrivilegeValueA(NULL, "SeChangeNotifyPrivilege", &notify)) { e = GetLastError(); goto out; }
    GetTokenInformation(t, TokenPrivileges, NULL, 0, &n);
    if (!n || !(have = malloc(n)) || !GetTokenInformation(t, TokenPrivileges, have, n, &n)) { e = have ? GetLastError() : ERROR_OUTOFMEMORY; goto out; }
    drop = malloc(sizeof *drop + (size_t)have->PrivilegeCount * sizeof drop->Privileges[0]);
    if (!drop) { e = ERROR_OUTOFMEMORY; goto out; }
    drop->PrivilegeCount = 0;
    for (DWORD i = 0; i < have->PrivilegeCount; i++) {
        LUID l = have->Privileges[i].Luid;
        if (l.LowPart == notify.LowPart && l.HighPart == notify.HighPart) { kept++; continue; }
        drop->Privileges[drop->PrivilegeCount].Luid = l;
        drop->Privileges[drop->PrivilegeCount++].Attributes = SE_PRIVILEGE_REMOVED;
    }
    if (drop->PrivilegeCount) {
        SetLastError(ERROR_SUCCESS);
        if (!AdjustTokenPrivileges(t, FALSE, drop, 0, NULL, NULL) || GetLastError() != ERROR_SUCCESS) { e = GetLastError(); goto out; }
        removed = drop->PrivilegeCount;
        /* what is left, asked again: only SeChangeNotify */
        if (!GetTokenInformation(t, TokenPrivileges, have, n, &n)) { e = GetLastError(); goto out; }
        for (DWORD i = 0; i < have->PrivilegeCount; i++) {
            LUID l = have->Privileges[i].Luid;
            if (l.LowPart == notify.LowPart && l.HighPart == notify.HighPart) continue;
            if (have->Privileges[i].Attributes & SE_PRIVILEGE_REMOVED) continue;
            e = ERROR_NOT_ALL_ASSIGNED;
            goto out;
        }
    }
    const char *il = getenv("VSLOP_HCS_IL");
    if (il && !strcmp(il, "medium")) {   /* untried: see above */
        PSID m = NULL;
        if (ConvertStringSidToSidW(L"S-1-16-8192", &m)) {
            TOKEN_MANDATORY_LABEL ml = { { m, SE_GROUP_INTEGRITY } };
            if (!SetTokenInformation(t, TokenIntegrityLevel, &ml, sizeof ml + GetLengthSid(m)))
                vlog(LOG_WARN, "-engine hcs: VSLOP_HCS_IL=medium: the integrity level stays High (error %lu)", GetLastError());
            else vlog(LOG_NOTE, "-engine hcs: VSLOP_HCS_IL=medium: the integrity level is Medium now");
            LocalFree(m);
        }
    }
    vlog(LOG_NOTE, "-engine hcs: running as administrator: %lu privileges removed for good (%lu kept: SeChangeNotify)",
         (unsigned long)removed, (unsigned long)kept);
out:
    free(have);
    free(drop);
    if (t) CloseHandle(t);
    return e;
}

/* ---- read-only discs (-guest-tools, -cdrom) on SCSI
 * The VM gets read access to the ISO and nothing else: an entry for the
 * VM's own SID (NT VIRTUAL MACHINE\{id}: S-1-5-83-1 and the id's four
 * 32-bit words), GENERIC_READ, not HcsGrantVmAccess (whose rights are not
 * documented as read-only), taken out again when the VM ends. A volume
 * without access lists (FAT, exFAT) needs none. */
typedef struct { wchar_t *path; char path8[1100]; int granted; } HcsIso;
static HcsIso hcs_iso[2];   /* 0 the guest tools disc, 1 -cdrom */
static int hcs_vm_sid(const wchar_t *wid, PSID *sid)
{
    wchar_t br[48];
    GUID g;
    _snwprintf(br, 47, L"{%ls}", wid);
    br[47] = 0;
    if (FAILED(CLSIDFromString(br, &g))) return 0;
    DWORD a[4];
    memcpy(a, &g, sizeof a);
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    return AllocateAndInitializeSid(&nt, 6, 83, 1, a[0], a[1], a[2], a[3], 0, 0, sid) != 0;
}
/* grant (1) or take back (0) the VM's read access to one ISO; 1 = done or
 * not needed, 0 = refused (error in *e) */
static int hcs_read_access(const wchar_t *wid, const wchar_t *path, int grant, DWORD *e);
static int hcs_iso_access(const wchar_t *wid, HcsIso *iso, int grant, DWORD *e) { return hcs_read_access(wid, iso->path, grant, e); }
/* grant (1) or take back (0) this VM's own SID's read access to a file
 * (the discs, a differencing disk's parents); 1 = done or not needed (no
 * access list), 0 = refused (error in *e) */
static int hcs_read_access(const wchar_t *wid, const wchar_t *path, int grant, DWORD *e)
{
    *e = 0;
    PSID vm = NULL;
    if (!hcs_vm_sid(wid, &vm)) { *e = ERROR_INVALID_SID; return 0; }
    PACL old = NULL, acl = NULL;
    PSECURITY_DESCRIPTOR sd = NULL;
    DWORD r = GetNamedSecurityInfoW(path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &old, NULL, &sd);
    int ok = 0;
    if (r == ERROR_SUCCESS && !old) ok = 1;   /* no access list: everyone reads it already */
    else if (r == ERROR_SUCCESS) {
        EXPLICIT_ACCESSW ea;
        memset(&ea, 0, sizeof ea);
        ea.grfAccessPermissions = GENERIC_READ;
        ea.grfAccessMode = grant ? GRANT_ACCESS : REVOKE_ACCESS;
        ea.grfInheritance = NO_INHERITANCE;
        ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea.Trustee.TrusteeType = TRUSTEE_IS_UNKNOWN;
        ea.Trustee.ptstrName = (LPWSTR)vm;
        r = SetEntriesInAclW(1, &ea, old, &acl);
        if (r == ERROR_SUCCESS) r = SetNamedSecurityInfoW((LPWSTR)path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, acl, NULL);
        ok = r == ERROR_SUCCESS;
    }
    if (!ok) *e = r;
    if (acl) LocalFree(acl);
    if (sd) LocalFree(sd);
    FreeSid(vm);
    return ok;
}
/* A guest tools disc of another build than vslop's own (vslop-tools.iso
 * next to vslop.exe): said, as its agent may lack the Hyper-V socket this
 * engine's guest channel needs (core/hcs_doc.h hcs_tools_disc()). */
static int hcs_file_rd(void *ctx, uint64_t off, void *buf, size_t n)
{
    OVERLAPPED o;
    memset(&o, 0, sizeof o);
    o.Offset = (DWORD)off;
    o.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    return n <= 0x7FFFFFFF && ReadFile((HANDLE)ctx, buf, (DWORD)n, &got, &o) && got == n;
}
static HANDLE hcs_file_ro(const wchar_t *p, uint64_t *size)
{
    HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER s;
    if (h != INVALID_HANDLE_VALUE && !GetFileSizeEx(h, &s)) { CloseHandle(h); h = INVALID_HANDLE_VALUE; }
    *size = h != INVALID_HANDLE_VALUE ? (uint64_t)s.QuadPart : 0;
    return h;
}
static void hcs_tools_check(const wchar_t *iso, const char *iso8)
{
    wchar_t own[MAX_PATH + 32];
    DWORD n = GetModuleFileNameW(NULL, own, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    wchar_t *slash = wcsrchr(own, L'\\');
    if (!slash) return;
    wcscpy(slash + 1, L"vslop-tools.iso");
    uint64_t as = 0, bs = 0;
    HANDLE a = hcs_file_ro(iso, &as);
    if (a == INVALID_HANDLE_VALUE) return;
    HANDLE b = _wcsicmp(own, iso) ? hcs_file_ro(own, &bs) : INVALID_HANDLE_VALUE;
    int r = _wcsicmp(own, iso) ? hcs_tools_disc(hcs_file_rd, a, as, b != INVALID_HANDLE_VALUE ? hcs_file_rd : NULL, b, bs) : HCS_TOOLS_SAME;
    CloseHandle(a);
    if (b != INVALID_HANDLE_VALUE) CloseHandle(b);
    if (r == HCS_TOOLS_OTHER)
        vlog(LOG_WARN, "-engine hcs: %s is a VirtualSlop guest tools disc of another build than this vslop's%s: an older agent may not "
             "connect on this engine (Hyper-V socket). Use the disc that came with this vslop (vslop-manager offers to switch).",
             iso8, bs ? "" : " (no vslop-tools.iso next to vslop.exe to compare with)");
}

/* The discs asked for, before the document: each one that exists and the
 * VM may read goes into it; one that does not is left out with a note (a
 * missing tools disc does not stop the VM). */
static void hcs_iso_prepare(const HcsRun *r, const wchar_t *wid, HcsVmDoc *d)
{
    const char *want[2] = { r->tools_iso, r->cdrom };
    static const char *const what[2] = { "the guest tools disc", "the CD (-cdrom)" };
    for (int k = 0; k < 2; k++) {
        HcsIso *iso = &hcs_iso[k];
        if (!want[k] || !*want[k]) continue;
        wchar_t *w = hcs_wide(want[k]), full[1024];
        DWORD n = w ? GetFullPathNameW(w, 1024, full, NULL) : 0;
        free(w);
        DWORD at = n && n < 1024 ? GetFileAttributesW(full) : INVALID_FILE_ATTRIBUTES;
        if (at == INVALID_FILE_ATTRIBUTES || (at & FILE_ATTRIBUTE_DIRECTORY)) {
            vlog(LOG_WARN, "-engine hcs: %s %s is not there: the VM starts without it%s", what[k], want[k],
                 k ? "" : " (build it: tools/make_guest_tools.py; it is vslop-tools.iso next to vslop.exe)");
            continue;
        }
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, full, -1, iso->path8, sizeof iso->path8, NULL, NULL) <= 0 ||
            !(iso->path = _wcsdup(full)))
            continue;
        DWORD e;
        if (!hcs_iso_access(wid, iso, 1, &e)) {
            vlog(LOG_WARN, "-engine hcs: cannot let the VM read %s %s (error %lu): the VM starts without it", what[k], iso->path8,
                 (unsigned long)e);
            free(iso->path);
            iso->path = NULL;
            continue;
        }
        iso->granted = 1;
        if (k) d->cdrom = iso->path8; else d->tools_iso = iso->path8;
        hcs_tools_check(iso->path, iso->path8);
        vlog(LOG_NOTE, "-engine hcs: %s: %s, read-only (SCSI LUN %d)", what[k], iso->path8, k + 1);
    }
}
static void hcs_iso_release(const wchar_t *wid)
{
    for (int k = 0; k < 2; k++) {
        HcsIso *iso = &hcs_iso[k];
        DWORD e;
        if (iso->granted && !hcs_iso_access(wid, iso, 0, &e))
            vlog(LOG_WARN, "-engine hcs: cannot take back the VM's read access to %s (error %lu)", iso->path8, (unsigned long)e);
        iso->granted = 0;
        free(iso->path);
        iso->path = NULL;
    }
}

/* hcn_exit() with a limit: the Host Network Service may not answer (a
 * delete that hangs); after ms the run goes on to the sealing, said, and
 * the endpoint or network is removed by the next start or a restart */
static DWORD WINAPI hcn_exit_thread(void *arg) { (void)arg; hcn_exit(); return 0; }
static void hcn_exit_bounded(DWORD ms)
{
    HANDLE t = CreateThread(NULL, 0, hcn_exit_thread, NULL, 0, NULL);
    if (!t) { hcn_exit(); return; }
    if (WaitForSingleObject(t, ms) != WAIT_OBJECT_0)
        vlog(LOG_WARN, "-engine hcs: cleaning up: the Host Network Service did not answer in %lu s: going on; the next start removes "
             "what is left (or: hnsdiag delete networks " HCS_OWN_NET_ID ", or a restart)", (unsigned long)(ms / 1000));
    CloseHandle(t);
}
/* A differencing VHD or VHDX disk (disk_chain.h): the VM needs access to
 * each parent too. top: grant it to the parents of top (found, confined
 * and checked as the native engine finds them), remembered; 0 = refused
 * (err; nothing left granted). top NULL: revoke what was granted. The top
 * itself is the caller's grant (HcsGrantVmAccess: full control).
 * A parent is only read (Hyper-V writes the top alone), so it gets READ
 * for this VM's own SID (NT VIRTUAL MACHINE\{id}, hcs_read_access()), not
 * HcsGrantVmAccess's full control: a guest that broke out into its worker
 * cannot change a parent another VM (a linked clone) runs on. The SID is
 * this run's (a new id each start), so taking it back never touches a
 * second VM's entry on a shared parent. */
static wchar_t *hcs_chain_w[VXC_MAX_DEPTH];
static int hcs_chain_n;
static int hcs_chain_access(const wchar_t *wid, const char *top, char *err, size_t errn)
{
    if (!top) {
        DWORD e;
        while (hcs_chain_n) {
            hcs_chain_n--;
            if (!hcs_read_access(wid, hcs_chain_w[hcs_chain_n], 0, &e))
                vlog(LOG_WARN, "-engine hcs: taking back the VM's read access to a parent of its disk: error %lu", (unsigned long)e);
            free(hcs_chain_w[hcs_chain_n]);
        }
        return 1;
    }
    char *paths[VXC_MAX_DEPTH];
    int n = vxc_chain_paths(top, paths, VXC_MAX_DEPTH, err, errn), ok = n > 0;
    for (int i = 1; ok && i < n; i++) {
        wchar_t *w = hcs_wide(paths[i]);
        DWORD e = ERROR_OUTOFMEMORY;
        if (!w || !hcs_read_access(wid, w, 1, &e)) {
            snprintf(err, errn, "cannot give the VM read access to %s, a parent of its disk (error %lu)", hcs_base(paths[i]), (unsigned long)e);
            free(w);
            ok = 0;
        } else hcs_chain_w[hcs_chain_n++] = w;
    }
    for (int i = 0; i < n; i++) free(paths[i]);
    if (!ok) hcs_chain_access(wid, NULL, NULL, 0);
    else if (hcs_chain_n)
        vlog(LOG_NOTE, "-engine hcs: the disk is a differencing image: the VM may read its %d parent image%s, not change them", hcs_chain_n,
             hcs_chain_n == 1 ? "" : "s");
    return ok;
}
static const wchar_t *hcs_fail_vmgs, *hcs_fail_vmrs;   /* the state files' access, revoked too */
static NORETURN void hcs_fail(HCS_SYSTEM sys, const wchar_t *id, const wchar_t *vhd, const char *msg)
{
    if (sys) {
        hcs_call("switching the VM off", sys, hcs.Terminate, NULL);
        hcs.Close(sys);
    }
    hcs.Revoke(id, vhd);
    hcs_chain_access(id, NULL, NULL, 0);
    if (hcs_fail_vmgs) hcs.Revoke(id, hcs_fail_vmgs);
    if (hcs_fail_vmrs) hcs.Revoke(id, hcs_fail_vmrs);
    hcs_iso_release(id);
    die("%s", msg);
}

/* A problem the user must see, not only in console.log (the manager's
 * elevated start writes nothing on screen): a message box of its own
 * thread, so the VM and its window go on meanwhile. Without a window
 * (-display none) the log line is all; VSLOP_TEST_NOBOX=1: on stderr
 * (tests). */
static DWORD WINAPI hcs_tell_box(LPVOID p)
{
    MessageBoxW(NULL, (const wchar_t *)p, L"vslop: Hyper-V (HCS)", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
    free(p);
    return 0;
}
static void hcs_tell(int view, const char *utf8)
{
    const char *t = getenv("VSLOP_TEST_NOBOX");
    if (t && *t == '1') {   /* one line */
        fputs("vslop: (message box) ", stderr);
        for (const char *c = utf8; *c; c++) fputc(*c == '\n' ? ' ' : *c, stderr);
        fputc('\n', stderr);
        return;
    }
    if (!view) return;
    wchar_t *w = hcs_wide(utf8);
    HANDLE th = w ? CreateThread(NULL, 0, hcs_tell_box, w, 0, NULL) : NULL;
    if (th) CloseHandle(th); else free(w);
}

/* ---- the end: the VM's cleanup, independent of the window's thread.
 * The main thread runs it when the window returns; if the window's
 * thread has not returned HCS_VIEW_GRACE_MS after the VM ended (a
 * teardown hanging in RDP, Direct3D or OLE), the watchdog hides the
 * window and runs it. Whoever runs it ends the process: sealing is never
 * cut short, but the process's own exit (DLL detach) is bounded. */
#define HCS_VIEW_GRACE_MS 5000
#define HCS_EXIT_GRACE_MS 5000
static struct {
    HCS_SYSTEM sys;
    wchar_t *wid, *vhd, *wvmgs, *wvmrs;
    SignKey *mok;
    HANDLE waiter;
    HANDLE view_done;        /* the main thread is past the window */
    volatile LONG claimed;   /* 1 = someone runs the cleanup */
} hcs_cl;
static int hcs_test_env(const char *name)
{
    const char *e = getenv(name);
    return e && *e && strcmp(e, "0");
}
static void hcs_cleanup(void)
{
    /* each step said before it starts, so a hang shows where it is; the
     * network's are bounded, the sealing never is (cut short, the plain
     * copy would be lost) */
    InterlockedExchange(&hs.cleaning, 1);
    vlog(LOG_NOTE, "-engine hcs: the VM has ended; cleaning up: the guest agent, sound and signing listeners");
    agent_hvsock_stop();
    hcs_audio_stop();
    sign_hvsock_stop();
    if (!sign_hvsock_running()) sign_key_close(hcs_cl.mok);
    if (WaitForSingleObject(hcs_cl.waiter, 10000) != WAIT_OBJECT_0) vlog(LOG_WARN, "-engine hcs: cleaning up: the VM's waiter did not end in 10 s");
    CloseHandle(hcs_cl.waiter);
    vlog(LOG_NOTE, "-engine hcs: cleaning up: closing the compute system");
    hcs.Close(hcs_cl.sys);
    vlog(LOG_NOTE, "-engine hcs: cleaning up: taking back the VM's access to its files");
    HRESULT hr = hcs.Revoke(hcs_cl.wid, hcs_cl.vhd);
    if (FAILED(hr)) vlog(LOG_WARN, "-engine hcs: removing the VM's access to %s: 0x%08lX", hs.vhd_name, (unsigned long)hr);
    hcs_chain_access(hcs_cl.wid, NULL, NULL, 0);
    hcs.Revoke(hcs_cl.wid, hcs_cl.wvmgs);
    if (hcs_cl.wvmrs) hcs.Revoke(hcs_cl.wid, hcs_cl.wvmrs);
    hcs_iso_release(hcs_cl.wid);
    /* the strings are not freed: the process ends next, and the window's thread may still run */
    vlog(LOG_NOTE, "-engine hcs: cleaning up: the network endpoint");
    const char *nm = getenv("VSLOP_HCS_TEST_NET_MS");   /* tests: a shorter limit */
    hcn_exit_bounded(nm && atoi(nm) > 0 ? (DWORD)atoi(nm) : 30000);
    vlog(LOG_NOTE, "-engine hcs: cleaning up: the guest state");
    hcs_seal_finish();
    vlog(LOG_NOTE, "-engine hcs: the VM is off");
}
static DWORD WINAPI hcs_exit_guard(void *arg)
{
    (void)arg;
    Sleep(HCS_EXIT_GRACE_MS);
    vlog(LOG_WARN, "-engine hcs: the process did not end %d s after the cleanup (a library's unloading hangs): ended now",
         HCS_EXIT_GRACE_MS / 1000);
    fflush(NULL);
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
/* The cleanup once, then the process's end, bounded: exit runs the C
 * runtime's and the DLLs' detach code, which can hang (RDP, D3D, COM). */
static void hcs_end(int from_watchdog)
{
    if (InterlockedCompareExchange(&hcs_cl.claimed, 1, 0) != 0)
        for (;;) Sleep(INFINITE);   /* the other thread runs it and ends the process */
    hcs_cleanup();
    fflush(NULL);
    if (from_watchdog || hcs_view_left() || hcs_test_env("VSLOP_HCS_TEST_EXIT_HANG")) {
        /* the main thread is stuck in the window, or the window's parts
         * were left as they are: no orderly exit (tests:
         * the bound below, as if a library's detach hung) */
        if (!from_watchdog && !hcs_view_left()) {
            HANDLE g = CreateThread(NULL, 0, hcs_exit_guard, NULL, 0, NULL);
            if (g) { vlog(LOG_NOTE, "-engine hcs: test: the process's exit hangs"); for (;;) Sleep(INFINITE); }
        }
        TerminateProcess(GetCurrentProcess(), 0);
    }
    HANDLE g = CreateThread(NULL, 0, hcs_exit_guard, NULL, 0, NULL);
    if (!g) TerminateProcess(GetCurrentProcess(), 0);
    exit(0);   /* the C runtime's own exit (atexit, streams), then the DLLs' detach: bounded by the guard */
}
static DWORD WINAPI hcs_watchdog(void *arg)
{
    (void)arg;
    WaitForSingleObject(hs.ended, INFINITE);
    if (WaitForSingleObject(hcs_cl.view_done, HCS_VIEW_GRACE_MS) == WAIT_OBJECT_0 || hcs_cl.claimed) return 0;
    vlog(LOG_WARN, "-engine hcs: the VM's window has not closed %d s after the VM ended (its last step is above): cleaning up without it",
         HCS_VIEW_GRACE_MS / 1000);
    HWND w = hcs_view_hwnd();
    if (w) ShowWindowAsync(w, SW_HIDE);   /* asynchronous: the window's thread is stuck */
    hcs_end(1);
    return 0;
}
static void hcs_end_and_exit(void)
{
    SetEvent(hcs_cl.view_done);
    WaitForSingleObject(hs.ended, INFINITE);
    hcs_end(0);
}

/* A state file of another user's making: its owner could read or change it
 * whatever its list says. The VM folder's owner is no stranger: vslop may
 * run with an administrator's account on that user's VM; nor is the user
 * -attach-owner names. */
static void hcs_state_owner(const wchar_t *path)
{
    char who[256];
    wchar_t dir[1100];
    const wchar_t *e = NULL;
    for (const wchar_t *p = path; *p; p++) if (*p == L'\\' || *p == L'/') e = p + 1;   /* with the separator: C:\ stays a root */
    size_t n = e ? (size_t)(e - path) : 0;
    if (n >= 1100) die("-engine hcs: the VM folder's path is too long");
    if (n) { memcpy(dir, path, n * sizeof *dir); dir[n] = 0; } else wcscpy(dir, L".");
    DWORD he = wacl_state_owner(path, dir, host_pipe_owner, who, sizeof who);
    if (!he) return;
    if (he == ERROR_ACCESS_DENIED)   /* hidden for this look, perhaps: wacl_child_private() leaves it to us */
        die("-engine hcs: a state file of this VM (.vmgs or .vmrs, next to the disk) does not let this user see whose it is. If an\n"
            "administrator's account started the VM before, start it as administrator again, or let that account give you the\n"
            "file. Do not delete it: the vTPM's keys are in it, and a guest with BitLocker would then open only with its\n"
            "recovery key.");
    if (he != ERROR_INVALID_OWNER)
        die("-engine hcs: cannot read whose a state file of this VM (.vmgs or .vmrs, next to the disk) is (error %lu)", (unsigned long)he);
    die("-engine hcs: a state file of this VM (.vmgs or .vmrs, next to the disk) belongs to another user (%s), who could read or\n"
        "change it. If the VM is that user's: give them the VM's folder too, or add -attach-owner SID (theirs: whoami /user).\n"
        "Else take ownership of the file (its Properties > Security > Advanced). Do not delete it: the vTPM's keys are in it,\n"
        "and a guest with BitLocker would then open only with its recovery key.", who);
}

int hcs_run(const HcsRun *r)
{
    /* elevation only for what needs it (owner, 2026-12-29): a GPU
     * partition; else a member of Hyper-V Administrators is enough */
    int elevated = hcs_elevated();
    if (r->gpu == GPU_PARTITION && !elevated)
        die("-engine hcs: -gpu partition needs vslop run as administrator (the manager asks once when it starts such a VM;\n"
            "from a prompt: an elevated one). Without -gpu the VM runs without administrator rights.");
    if (!elevated && !hcs_hyperv_admin())
        die("-engine hcs: Windows lets only administrators and members of the \"Hyper-V Administrators\" group use its\n"
            "Host Compute Service. Add yourself once, from an elevated prompt, then sign out and in again:\n"
            "    net localgroup \"Hyper-V Administrators\" %%USERNAME%% /add\n"
            "(or run vslop as administrator).");
    hcs_load();
    int certs = r->headless ? 1 : hcs_cert_usable(1);
    if (certs == 0)
        die("-engine hcs: the VM's window needs the VM worker's TLS certificate, and this computer has none.\n"
            "Add it once (elevated): vslop -hcs-cert create   (docs/HCS_ENGINE.md says what it is; -hcs-cert remove takes it away)");
    if (certs < 0) log_debug("hcs", "hcs: the certificate store is not readable without administrator rights: not checked");
    memset(&hs, 0, sizeof hs);
    hs.memory_mb = r->memory_mb;
    hs.cpus = r->cpus;
    wchar_t *vhd = hcs_prepare_disk(r);
    {
        char b[1024];
        int n = WideCharToMultiByte(CP_UTF8, 0, vhd, -1, b, sizeof b, NULL, NULL);
        snprintf(hs.vhd_name, sizeof hs.vhd_name, "%s", n > 0 ? hcs_base(b) : "?");
    }
    /* the guest state file next to the disk: UEFI variables (Secure
     * Boot's keys, boot entries, MokList), kept between starts */
    char vmgs[1100], vhd_u8[1024], folder[1024];
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, vhd, -1, vhd_u8, sizeof vhd_u8, NULL, NULL) <= 0 ||
        !hcs_guest_state_path(vhd_u8, vmgs, sizeof vmgs))
        die("-engine hcs: the disk's path is too long for its guest state file");
    if (r->guest_state) {   /* -guest-state: absolute, as HCS wants every path */
        wchar_t *g = hcs_wide(r->guest_state), full[1024];
        DWORD fn = g ? GetFullPathNameW(g, 1024, full, NULL) : 0;
        free(g);
        if (!fn || fn >= 1024 || WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, full, -1, vmgs, sizeof vmgs, NULL, NULL) <= 0)
            die("-engine hcs: -guest-state: the path is not usable");
    }
    if (r->tpm) hcs_seal_prepare(vmgs, sizeof vmgs);   /* a volume without access lists: sealed at rest */
    hcs_folder(vhd_u8, folder, sizeof folder);
    SignKey *mok = r->guest_os == GUEST_OS_LINUX && r->secure_boot ? hcs_mok(r, vmgs, folder) : NULL;
    wchar_t *wvmgs = hcs_wide(vmgs);
    if (!wvmgs) die("-engine hcs: out of memory");
    if (!host_path_exists(vmgs)) {
        HRESULT gh = hcs.CreateGuestState ? hcs.CreateGuestState(wvmgs) : E_NOTIMPL;
        if (FAILED(gh)) die("-engine hcs: cannot make the guest state file %s (0x%08lX)", vmgs, (unsigned long)gh);
        vlog(LOG_NOTE, "-engine hcs: made the guest state file %s", hcs_base(vmgs));
    }
    /* the vTPM (owner, 2026-12-29: on for Windows, opt-in for Linux): its
     * state in the guest state file, plus a runtime state file */
    int tpm = r->tpm;
    char vmrs[1100], why[200];
    wchar_t *wvmrs = NULL;
    if (tpm && !hcs_tpm_capable(why, sizeof why)) {
        if (r->tpm_asked) die("-engine hcs: -tpm: %s; without it: -tpm none", why);
        vlog(LOG_NOTE, "-engine hcs: no vTPM: %s", why);
        tpm = 0;
    }
    if (tpm) {
        if (!hcs_runtime_state_path(vmgs, vmrs, sizeof vmrs) || !(wvmrs = hcs_wide(vmrs)))   /* next to the guest state */
            die("-engine hcs: the disk's path is too long for its runtime state file");
        if (!host_path_exists(vmrs)) {
            HRESULT rh = hcs.CreateRuntimeState ? hcs.CreateRuntimeState(wvmrs) : E_NOTIMPL;
            if (FAILED(rh)) die("-engine hcs: cannot make the runtime state file %s (0x%08lX); without a vTPM: -tpm none", vmrs,
                                (unsigned long)rh);
        }
        if (r->guest_os == GUEST_OS_WINDOWS)
            vlog(LOG_NOTE, "-engine hcs: the VM has a vTPM. Windows may turn on BitLocker (device encryption) by itself: the\n"
                           "disk can then be read only with %s, so keep it with the VM (move and back up both); the\n"
                           "recovery key is in the Microsoft account, or `manage-bde -protectors -get C:` in the guest.",
                 hcs_base(vmgs));
    }
    /* the guest state holds UEFI variables and the vTPM's state: this user
     * only (the VM's own grant below is kept) */
    hcs_state_owner(wvmgs);
    if (wvmrs) hcs_state_owner(wvmrs);
    DWORD ae = wacl_make_private(wvmgs, host_pipe_owner, 0);
    if (!ae && wvmrs) ae = wacl_make_private(wvmrs, host_pipe_owner, 0);
    hcs_state_owner(wvmgs);   /* looked at again: no other user's now (it does not prove they are the same files) */
    if (wvmrs) hcs_state_owner(wvmrs);
    if (tpm && (ae || !wacl_volume_keeps_acls(wvmgs) || !wacl_is_private(wvmgs, host_pipe_owner) ||
                (wvmrs && !wacl_is_private(wvmrs, host_pipe_owner))))
        /* the vTPM's state lies unencrypted in the guest state file: whoever
         * reads it has what the guest sealed (BitLocker's key) */
        die("-engine hcs: the vTPM's state cannot be kept private to this user in %s (error %lu, or a volume without access\n"
            "lists such as FAT/exFAT): other users could read what the guest keeps in its TPM. Move the VM to an NTFS folder,\n"
            "or start it without a vTPM: -tpm none", hcs_base(vmgs), (unsigned long)ae);
    if (ae) vlog(LOG_WARN, "-engine hcs: cannot make the VM's state files private to this user (error %lu)", (unsigned long)ae);
    char id[40], pipe[200], sid[192];
    if (!hcs_new_id(id)) die("-engine hcs: no random bytes for the VM's id");
    int view = !r->headless;
    hs.headless = !view;
    if (view && (!hcs_user_sid(sid, sizeof sid) || !hcs_view_pipe_name(id, pipe, sizeof pipe)))
        die("-engine hcs: cannot read this user's SID for the window's pipe");
    HcsVmDoc d;
    memset(&d, 0, sizeof d);
    char vhd8[1024];
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, vhd, -1, vhd8, sizeof vhd8, NULL, NULL) <= 0)
        die("-engine hcs: the disk's path cannot be written as UTF-8");
    d.vhd = vhd8;
    d.memory_mb = r->memory_mb;
    d.cpus = r->cpus;
    d.width = HCS_RES_W;
    d.height = HCS_RES_H;
    d.view_pipe = view ? pipe : NULL;
    d.user_sid = view ? sid : NULL;
    d.guest_os = r->guest_os;
    d.secure_boot = r->secure_boot;
    d.guest_state = vmgs;
    d.guest_ports = 1;   /* the guest tools' Hyper-V sockets: the agent, the fast view */
    d.tpm = tpm;
    d.runtime_state = tpm ? vmrs : NULL;
    char err[400];
    /* the network adapter: an endpoint on Hyper-V's Default Switch (host/hcn_win.c); without one the VM runs on */
    HcsNet net;
    char nnotes[300], ep[40];
    if (!hcs_net_plan(r->argc, r->argv, r->hcs_mac, vhd8, r->profile_secure, &net, nnotes, sizeof nnotes, err, sizeof err))
        die("-engine hcs: %s", err);
    if (nnotes[0]) vlog(LOG_NOTE, "-engine hcs: the network is Hyper-V's NAT (its Default Switch, or vslop's own network without one); "
                        "the native engine's network settings are ignored: %s", nnotes);
    char netwarn[700] = "";   /* why the VM has no network, for the user too (hcs_tell()) */
    if (net.on) {
        char why[400];
        if (hcn_endpoint_make(vhd8, net.mac, ep, why, sizeof why)) {
            d.nic_endpoint = ep;
            d.nic_mac = net.mac;
            vlog(LOG_NOTE, "-engine hcs: network: %s, MAC %s%s",
                 hcn_endpoint_own() ? "vslop's own network \"" HCS_OWN_NET_NAME "\" (Hyper-V's NAT with its DHCP server; this PC has no Default Switch)"
                                    : "Hyper-V's Default Switch (NAT)",
                 net.mac, net.mac_from == HCS_MAC_DERIVED ? " (made from the disk's path)" : "");
        } else {
            vlog(LOG_WARN, "-engine hcs: no network for this run: %s. The VM starts without one.", why);
            snprintf(netwarn, sizeof netwarn, "The VM starts without a network: %s.", why);
        }
    } else if (net.blocked[0]) {
        vlog(LOG_WARN, "-engine hcs: no network adapter: this VM's network card %s. The VM starts without a network "
             "(a card without those settings gets Hyper-V's Default Switch).", net.blocked);
        snprintf(netwarn, sizeof netwarn, "The VM starts without a network: its network card %s.\n\nA card without those "
                 "settings gets Hyper-V's Default Switch (Settings > Network).", net.blocked);
    } else vlog(LOG_NOTE, "-engine hcs: no network card in this VM's settings: no network adapter");
    wchar_t *wid = hcs_wide(id);
    if (!wid) die("-engine hcs: out of memory");
    hcs_iso_prepare(r, wid, &d);
    JsonW w;
    jw_init(&w);
    if (!hcs_doc_create(&d, &w, err, sizeof err)) { hcs_iso_release(wid); die("-engine hcs: %s", err); }
    wchar_t *doc = hcs_wide(jw_text(&w));
    jw_free(&w);
    if (!doc) { hcs_iso_release(wid); die("-engine hcs: out of memory"); }
    log_debug("hcs", "hcs: compute system %s", id);

    HRESULT hr = hcs.Grant(wid, vhd);
    if (FAILED(hr)) { hcs_iso_release(wid); die("-engine hcs: cannot give the VM access to %s: 0x%08lX", hs.vhd_name, (unsigned long)hr); }
    hr = hcs.Grant(wid, wvmgs);
    if (FAILED(hr)) {
        hcs.Revoke(wid, vhd);
        hcs_iso_release(wid);
        die("-engine hcs: cannot give the VM access to its guest state file %s: 0x%08lX", hcs_base(vmgs), (unsigned long)hr);
    }
    if (wvmrs && FAILED(hr = hcs.Grant(wid, wvmrs))) {
        hcs.Revoke(wid, vhd);
        hcs.Revoke(wid, wvmgs);
        hcs_iso_release(wid);
        die("-engine hcs: cannot give the VM access to its runtime state file %s: 0x%08lX", hcs_base(vmrs), (unsigned long)hr);
    }
    if (!hcs_chain_access(wid, vhd8, err, sizeof err)) {
        hcs.Revoke(wid, vhd);
        hcs.Revoke(wid, wvmgs);
        if (wvmrs) hcs.Revoke(wid, wvmrs);
        die("-engine hcs: %s", err);
    }
    hcs_fail_vmgs = wvmgs;
    hcs_fail_vmrs = wvmrs;
    HCS_SYSTEM sys = NULL;
    HCS_OPERATION op = hcs.CreateOperation(NULL, NULL);
    hr = op ? hcs_finish("creating the VM", op, hcs.Create(wid, doc, op, NULL, &sys)) : E_OUTOFMEMORY;
    free(doc);
    if (FAILED(hr) || !sys) {
        snprintf(err, sizeof err, "-engine hcs: HCS refused to create the VM (0x%08lX; the line above has its reason)", (unsigned long)hr);
        hcs_fail(sys, wid, vhd, err);
    }
    hs.ended = CreateEventW(NULL, TRUE, FALSE, NULL);
    hcs_cl.view_done = CreateEventW(NULL, TRUE, FALSE, NULL);
    hs.wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!hs.ended || !hs.wake) hcs_fail(sys, wid, vhd, "-engine hcs: cannot create an event");
    hr = hcs_call("starting the VM", sys, hcs.Start, NULL);
    if (FAILED(hr)) {
        snprintf(err, sizeof err, "-engine hcs: the VM did not start (0x%08lX; the line above has its reason)", (unsigned long)hr);
        hcs_fail(sys, wid, vhd, err);
    }
    if (r->gpu == GPU_PARTITION) {
        jw_init(&w);
        wchar_t *m = hcs_doc_gpu(&w) ? hcs_wide(jw_text(&w)) : NULL;
        jw_free(&w);
        op = m ? hcs.CreateOperation(NULL, NULL) : NULL;
        hr = op ? hcs_finish("giving the VM a GPU partition", op, hcs.Modify(sys, op, m, NULL)) : E_OUTOFMEMORY;
        free(m);
        if (FAILED(hr)) {
            snprintf(err, sizeof err, "-engine hcs: -gpu partition: HCS refused the GPU partition (0x%08lX). The host GPU's driver "
                     "must support GPU partitioning (GPU-PV, as WSL2 uses); without -gpu the VM runs with no GPU.", (unsigned long)hr);
            hcs_fail(sys, wid, vhd, err);
        }
        hs.gpu = 1;
    }
    DWORD de = hcs_drop_rights();   /* elevated: before anything the guest can reach takes data */
    if (de) {
        snprintf(err, sizeof err, "-engine hcs: vslop's administrator rights could not be given up, or Windows did not say whether it "
                                  "has them (error %lu): the VM was stopped", (unsigned long)de);
        hcs_fail(sys, wid, vhd, err);
    }
    hs.sys = sys;
    InterlockedExchange(&hs.running, 1);
    hcs_ctl_ops.shutdown = hcs_ask_shutdown;
    hcs_ctl_ops.poweroff = hcs_ask_poweroff;
    hcs_ctl_ops.stat = hcs_stat;
    hcs_ctl_ops.pause = hcs_ctl_pause;
    hcs_ctl_ops.window = hcs_ctl_window;
    hcs_ctl_ops.mic = hcs_ctl_mic;
    ctl_engine_cmd = hcs_ctl_command;
    int agent = agent_hvsock_start(wid);   /* the guest agent's channel (docs/GUEST_AGENT.md "Transports") */
    if (r->audio && r->guest_os != GUEST_OS_WINDOWS)
        vlog(LOG_NOTE, "-engine hcs: sound and the microphone need the Windows guest tools: none for a Linux guest yet");
    else if (r->audio && strcmp(r->audio, "host"))
        vlog(LOG_NOTE, "-engine hcs: -audio %s: only \"host\" with the HCS engine: no sound", r->audio);
    else if (r->audio) hcs_audio_start(wid, r->mic);   /* the guest's sound (docs/HCS_ENGINE.md "Sound and microphone") */
    if (mok) sign_hvsock_start(wid, mok);   /* the guest's DKMS signs through the host (ctl/sign_svc.h) */
    ctl_start();   /* -control: listens now (dies on failure: the system ends with this process) */
    HANDLE waiter = CreateThread(NULL, 0, hcs_waiter, NULL, 0, NULL);
    if (!waiter) hcs_fail(sys, wid, vhd, "-engine hcs: cannot start the thread that waits for the VM");
    SetConsoleCtrlHandler(hcs_ctrl_c, TRUE);
    vlog(LOG_NOTE, "-engine hcs: the VM runs (Hyper-V, %u MB, %d CPUs%s)%s", r->memory_mb, r->cpus,
         hs.gpu ? ", GPU partition" : "", view ? "" : "; Ctrl-C asks the guest to shut down");

    hcs_cl.sys = sys, hcs_cl.wid = wid, hcs_cl.vhd = vhd, hcs_cl.wvmgs = wvmgs, hcs_cl.wvmrs = wvmrs, hcs_cl.mok = mok;
    hcs_cl.waiter = waiter;
    {
        HANDLE wd = CreateThread(NULL, 0, hcs_watchdog, NULL, 0, NULL);   /* the cleanup even if the window's thread hangs */
        if (wd) CloseHandle(wd);
        else vlog(LOG_WARN, "-engine hcs: no watchdog thread (error %lu): the cleanup waits for the window", GetLastError());
    }
    if (netwarn[0]) hcs_tell(view, netwarn);
    int shown = 0;
    if (view) {
        wchar_t title[400], *name = hcs_wide(r->name && *r->name ? r->name : "VM");
        _snwprintf(title, 399, L"VirtualSlop \x2014 %ls (engine: Hyper-V (HCS)%ls)", name ? name : L"VM",
                   hs.gpu ? L", GPU partition" : L"");
        title[399] = 0;
        free(name);
        wchar_t *wpipe = hcs_wide(pipe);
        HcsView v;
        memset(&v, 0, sizeof v);
        v.pipe = wpipe;
        v.title = title;
        v.width = HCS_RES_W;
        v.height = HCS_RES_H;
        v.ended = hs.ended;
        v.on_close = hcs_on_close;
        GUID vm_guid;
        wchar_t braced[48];
        _snwprintf(braced, 47, L"{%ls}", wid);
        braced[47] = 0;
        int have_guid = SUCCEEDED(CLSIDFromString(braced, &vm_guid));
        v.vm = have_guid && r->guest_os == GUEST_OS_WINDOWS ? &vm_guid : NULL;   /* the fast view: Windows guests' capture service */
        EngineCfg ec = { ENGINE_HCS, hs.gpu ? GPU_PARTITION : GPU_NONE, r->guest_os };
        static EngineCaps caps;
        engine_caps(&ec, &caps);
        v.caps = &caps;
        v.host_key = r->host_key;
        v.menu = r->menu;
        v.machine = hcs_machine;
        v.paused = hcs_paused;
        v.agent = agent;
        v.tools = r->tools_iso != NULL;
        if (hcs_test_env("VSLOP_HCS_TEST_VIEW_HANG")) {   /* tests: a window whose thread never returns */
            vlog(LOG_NOTE, "-engine hcs: test: the window's thread hangs");
            for (;;) Sleep(INFINITE);
        }
        shown = wpipe && hcs_view_run(&v) == 0;
        free(wpipe);
        if (!shown) vlog(LOG_WARN, "-engine hcs: no window: the VM runs on; Ctrl-C (or the control port's shutdown) ends it");
    } else if (hcs_test_env("VSLOP_HCS_TEST_VIEW_HANG")) {   /* tests (-display none): the main thread hangs as a window's would */
        vlog(LOG_NOTE, "-engine hcs: test: the window's thread hangs");
        for (;;) Sleep(INFINITE);
    }
    hcs_end_and_exit();   /* the cleanup (unless the watchdog took it), then the bounded exit */
    return 0;
}
