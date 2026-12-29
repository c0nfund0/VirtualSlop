/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_hcs_win.h - the HCS engine (vslop.exe -engine hcs) from
 * vslop-manager, the Windows half (docs/HCS_ENGINE.md "From
 * vslop-manager"); the decisions are manager_engine.h's, tested on Linux.
 * Included once by manager_win.c, after manager_job_win.h.
 *
 *  - Elevation only where it is needed: a VM with a GPU partition is
 *    started through one elevation prompt (ShellExecuteEx "runas",
 *    hcs_runas()); the manager itself stays a normal process. A declined
 *    prompt ends that start with one message; nothing asks again.
 *  - The disk: an image that is not a VHD is converted once into the
 *    VHD the VM then runs on, here, before the start, with a progress bar
 *    and Cancel (hcs_convert_job()). Why here and not in vslop.exe at its
 *    first start: the conversion needs neither Hyper-V nor administrator
 *    rights, and an elevated vslop.exe cannot inherit console.log (handles
 *    do not pass through an elevation; it appends to it itself through
 *    -console-log, but a progress bar needs more than a log);
 *    the pieces are the same (hcs_disk_plan(), vhd_write_dynamic()).
 *  - The window's certificate: `vslop -hcs-cert check` shown on request;
 *    `create` only on the user's click, through one elevation prompt.
 *  - After a failed start, what vslop's log asks for: joining "Hyper-V
 *    Administrators" (shown once, with the command; the manager never
 *    changes a group), or the certificate.
 *
 * Untrusted: the disk image (img_read.c bounds it) and console.log (only
 * searched for phrases).
 */
#ifndef VSLOP_MANAGER_HCS_WIN_H
#define VSLOP_MANAGER_HCS_WIN_H
#include <time.h>

#define WM_APP_CONVPROG (WM_APP + 13)   /* wParam: percent */
#define WM_APP_CONVDONE (WM_APP + 14)

/* --selftest: what mgr_is_admin() answers (-1: ask Windows); the last
 * command an elevated start ran, and the error to answer instead of
 * running it (MGR_RUNAS_DECLINED: the prompt declined). Under --selftest
 * "runas" is "open": Wine has no elevation prompt. */
static int g_st_admin = -1;
static wchar_t g_st_runas[4096];
static DWORD g_st_runas_err;
static int g_st_conv_cancel;   /* --selftest: press Cancel in the conversion's window */
static int g_hvadmins_shown;   /* the "Hyper-V Administrators" message: once per manager run */

static int mgr_is_admin(void)
{
    if (g_st_admin >= 0) return g_st_admin;
    HANDLE t;
    TOKEN_ELEVATION e;
    DWORD n = 0;
    int r = 0;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) {
        r = GetTokenInformation(t, TokenElevation, &e, sizeof e, &n) && e.TokenIsElevated;
        CloseHandle(t);
    }
    return r;
}

/* exe with params through one elevation prompt. 1 = started (*proc its
 * handle: wait and exit code only); 0 with *e (MGR_RUNAS_DECLINED: the
 * user said no). Never retried. */
static int hcs_runas(HWND owner, const wchar_t *exe, const wchar_t *params, const wchar_t *dir, int show, HANDLE *proc, DWORD *e)
{
    SHELLEXECUTEINFOW x;
    memset(&x, 0, sizeof x);
    x.cbSize = sizeof x;
    x.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    x.hwnd = owner;
    x.lpVerb = g_selftest ? L"open" : L"runas";
    x.lpFile = exe;
    x.lpParameters = params;
    x.lpDirectory = dir;
    x.nShow = show;
    *proc = NULL;
    if (g_selftest) {
        _snwprintf(g_st_runas, sizeof g_st_runas / sizeof g_st_runas[0] - 1, L"%ls", params);
        if (g_st_runas_err) { *e = g_st_runas_err; return 0; }
    }
    if (!ShellExecuteExW(&x) || !x.hProcess) { *e = GetLastError(); return 0; }
    *proc = x.hProcess;
    return 1;
}

/* the start's refusal after a declined prompt: once, and what to do */
static void hcs_runas_why(DWORD e, const char *what, char *err, size_t errn)
{
    if (e == MGR_RUNAS_DECLINED)
        snprintf(err, errn, "The administrator prompt was declined, so %s. Nothing else was changed.", what);
    else snprintf(err, errn, "Windows could not start vslop.exe as administrator (error %lu), so %s.", (unsigned long)e, what);
}

/* ------------------------------------------------------- conversion */
typedef struct {
    HANDLE in, out;
    uint64_t size;
    volatile int cancel;
    HWND win;
    int ok, done, pct;
    uint64_t stored;
    char err[400];
} HcsConv;

static int hcs_conv_io(HANDLE h, int write, uint64_t off, void *buf, uint32_t n)
{
    while (n) {
        OVERLAPPED o;
        memset(&o, 0, sizeof o);
        o.Offset = (DWORD)off;
        o.OffsetHigh = (DWORD)(off >> 32);
        DWORD got = 0;
        BOOL ok = write ? WriteFile(h, buf, n, &got, &o) : ReadFile(h, buf, n, &got, &o);
        if (!ok || !got) return 0;
        off += got;
        buf = (uint8_t *)buf + got;
        n -= got;
    }
    return 1;
}
static int hcs_conv_rd(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    HcsConv *c = (HcsConv *)ctx;
    return off <= c->size && n <= c->size - off && hcs_conv_io(c->in, 0, off, buf, n);
}
static int hcs_conv_wr(void *ctx, uint64_t off, const void *buf, uint32_t n)
{
    return hcs_conv_io(((HcsConv *)ctx)->out, 1, off, (void *)buf, n);
}
static void hcs_conv_prog(void *ctx, uint64_t done, uint64_t total)
{
    HcsConv *c = (HcsConv *)ctx;
    int pct = total ? (int)(done * 100 / total) : 0;
    if (pct != c->pct) { c->pct = pct; PostMessageW(c->win, WM_APP_CONVPROG, (WPARAM)pct, 0); }
}
static DWORD WINAPI hcs_conv_worker(LPVOID p)
{
    HcsConv *c = (HcsConv *)p;
    ImgSrc s = { hcs_conv_rd, c, c->size };
    uint8_t id[16];
    if (BCryptGenRandom(NULL, id, sizeof id, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) snprintf(c->err, sizeof c->err, "no random bytes for the VHD's id");
    else c->ok = mgr_hcs_convert(&s, hcs_conv_wr, c, hcs_conv_prog, c, &c->cancel, id, (uint32_t)((uint64_t)time(NULL) - 946684800ull),
                                 &c->stored, c->err, sizeof c->err) && FlushFileBuffers(c->out);
    if (!c->ok && !c->err[0]) snprintf(c->err, sizeof c->err, "writing the VHD failed (error %lu)", GetLastError());
    PostMessageW(c->win, WM_APP_CONVDONE, 0, 0);
    return 0;
}
static INT_PTR CALLBACK hcs_conv_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    HcsConv *c = (HcsConv *)GetWindowLongPtrW(d, DWLP_USER);
    switch (m) {
    case WM_INITDIALOG: {   /* IDD_JOB, with a bar that counts instead of the marquee */
        SetWindowLongPtrW(d, DWLP_USER, l);
        HWND bar = GetDlgItem(d, IDC_JOB_BAR);
        SetWindowLongPtrW(bar, GWL_STYLE, GetWindowLongPtrW(bar, GWL_STYLE) & ~(LONG_PTR)PBS_MARQUEE);
        SendMessageW(bar, PBM_SETRANGE32, 0, 100);
        return TRUE;
    }
    case WM_APP_CONVPROG:
        SendDlgItemMessageW(d, IDC_JOB_BAR, PBM_SETPOS, w, 0);
        if (g_st_conv_cancel && c) { g_st_conv_cancel = 0; PostMessageW(d, WM_COMMAND, IDCANCEL, 0); }
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(w) == IDCANCEL && c && !c->done) {
            c->cancel = 1;
            EnableWindow(GetDlgItem(d, IDCANCEL), FALSE);
            SetDlgItemTextW(d, IDC_JOB_TEXT, L"Stopping...");
        }
        return TRUE;
    case WM_CLOSE: PostMessageW(d, WM_COMMAND, IDCANCEL, 0); return TRUE;
    case WM_APP_CONVDONE: if (c) c->done = 1; return TRUE;
    }
    return FALSE;
}

/* src8 into a new VHD at vhd8 (through vhd8.part, renamed when complete;
 * never over an existing file). 1 = made; 0 with err ("" after Cancel). */
static int hcs_convert_job(HWND owner, const char *src8, const char *vhd8, char *err, size_t errn)
{
    wchar_t src[WPATH], vhd[WPATH], part[WPATH];
    HcsConv c;
    memset(&c, 0, sizeof c);
    c.pct = -1;
    if (!u2w(src8, src, WPATH) || !u2w(vhd8, vhd, WPATH) || _snwprintf(part, WPATH, L"%ls.part", vhd) < 0) { snprintf(err, errn, "The disk's path is too long."); return 0; }
    part[WPATH - 1] = 0;
    LARGE_INTEGER sz;
    c.in = CreateFileW(src, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (c.in == INVALID_HANDLE_VALUE) { snprintf(err, errn, "Cannot open %s (error %lu): is the VM running, or the disk open elsewhere?", src8, GetLastError()); return 0; }
    if (!GetFileSizeEx(c.in, &sz) || sz.QuadPart <= 0) { CloseHandle(c.in); snprintf(err, errn, "Cannot read the size of %s.", src8); return 0; }
    c.size = (uint64_t)sz.QuadPart;
    c.out = CreateFileW(part, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);   /* a stale .part replaced */
    if (c.out == INVALID_HANDLE_VALUE) { CloseHandle(c.in); snprintf(err, errn, "Cannot create %s.part (error %lu).", vhd8, GetLastError()); return 0; }
    HWND top = owner ? owner : g_main;
    c.win = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_JOB), top, hcs_conv_proc, (LPARAM)&c);
    HANDLE t = NULL;
    if (c.win) {
        char text[MGR_PATH + 80];
        snprintf(text, sizeof text, "Converting the disk for the HCS engine: %s", imp_base(vhd8));
        set_text8(c.win, IDC_JOB_TEXT, text);
        SetWindowTextW(c.win, L"Converting the disk");
        t = CreateThread(NULL, 0, hcs_conv_worker, &c, 0, NULL);
    }
    if (!t) {
        if (c.win) DestroyWindow(c.win);
        CloseHandle(c.in); CloseHandle(c.out); DeleteFileW(part);
        snprintf(err, errn, "Cannot start the conversion.");
        return 0;
    }
    int enabled = top && IsWindowEnabled(top);
    if (enabled) EnableWindow(top, FALSE);
    ShowWindow(c.win, SW_SHOW);
    int quit = 0;
    WPARAM quit_code = 0;
    while (!c.done) {
        MSG msg;
        BOOL r = GetMessageW(&msg, NULL, 0, 0);
        if (r <= 0) { quit = 1; quit_code = r == 0 ? msg.wParam : 0; c.cancel = 1; break; }
        if (!IsDialogMessageW(c.win, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    if (enabled) EnableWindow(top, TRUE);
    DestroyWindow(c.win);
    CloseHandle(c.in);
    CloseHandle(c.out);
    if (quit) PostQuitMessage((int)quit_code);
    if (!c.ok || !MoveFileExW(part, vhd, MOVEFILE_WRITE_THROUGH)) {   /* no replace: a VHD made meanwhile is kept */
        DeleteFileW(part);
        if (c.cancel) err[0] = 0;
        else snprintf(err, errn, "Converting %s into %s failed: %s.", imp_base(src8), imp_base(vhd8), c.ok ? "cannot rename the finished file" : c.err);
        return 0;
    }
    if (g_selftest) say("hcs: converted %s -> %s, %llu blocks stored", src8, vhd8, (unsigned long long)c.stored);
    return 1;
}

/* Before an HCS VM starts: what vslop.exe would refuse, said before a
 * conversion is spent on it, then the conversion if one is due (asked
 * first). 1 = go on; 0 with err ("" when the user said no). */
static int hcs_prepare_start(VmItem *it, char *err, size_t errn)
{
    static const wchar_t *const refused[] = { L"snapshots.cfg", L"linked-clones.cfg" };   /* DSNAP_FILE, DSNAP_LINKS */
    for (int i = 0; i < 2; i++) {
        wchar_t p[WPATH];
        join_w(p, it->dir, refused[i]);
        if (file_exists_w(p)) {
            snprintf(err, errn, i ? "Other VMs are linked clones of this one, and the HCS engine does not take linked clones yet. "
                                    "Run it on the engine %s, or delete its clones."
                                  : "This VM has snapshots or a saved state, and the HCS engine does not take them yet. Run it on the engine %s, "
                                    "or delete them (Snapshots).", engine_desc(ENGINE_NATIVE));
            return 0;
        }
    }
    char src[MGR_PATH], vhd[MGR_PATH];
    int k = mgr_hcs_disk(&it->vm, it->dir8, src, sizeof src, vhd, sizeof vhd, err, errn);
    if (!k) return 0;
    wchar_t wv[WPATH], ws[WPATH];
    if (k != HCS_DISK_CONVERT || !u2w(vhd, wv, WPATH) || file_exists_w(wv)) return 1;   /* vslop checks a VHD older than its image */
    if (!u2w(src, ws, WPATH) || !file_exists_w(ws)) { snprintf(err, errn, "The disk %s does not exist.", src); return 0; }
    {   /* a differencing VDI: refused, as vslop.exe refuses it */
        uint8_t h[512];
        DWORD n = 0;
        char why[300];
        HANDLE f = CreateFileW(ws, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        int ok = f == INVALID_HANDLE_VALUE || !ReadFile(f, h, sizeof h, &n, NULL) || hcs_disk_header_ok(h, n, why, sizeof why);
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        if (!ok) { snprintf(err, errn, "%s.", why); return 0; }
    }
    ULARGE_INTEGER fr;
    char room[80] = "";
    if (GetDiskFreeSpaceExW(it->dir, &fr, NULL, NULL)) snprintf(room, sizeof room, " (%llu GB free there)", (unsigned long long)(fr.QuadPart >> 30));
    if (ask(g_main, MB_YESNO | MB_ICONQUESTION,
            "The HCS engine runs a VM from a VHD file. This VM's disk, %s, is converted once into %s in the VM's folder%s; "
            "empty areas are not stored.\n\nFrom then on the VM runs on the VHD while its engine is HCS, and %s is not written. "
            "Back on the engine %s, the VM runs on %s again.\n\nConvert now?",
            imp_base(src), imp_base(vhd), room, imp_base(src), engine_desc(ENGINE_NATIVE), imp_base(src)) != IDYES) {
        err[0] = 0;
        return 0;
    }
    return hcs_convert_job(g_main, src, vhd, err, errn);
}

/* ------------------------------------------------------- certificate */
/* Settings > Engine > Check: `vslop -hcs-cert check`, its answer shown */
static void hcs_cert_check(HWND d)
{
    char exe8[WPATH];
    w2u(g_vslop, exe8, sizeof exe8);
    const char *args[] = { exe8, "-hcs-cert", "check" };
    static wchar_t cmd[WPATH + 64];
    static char out[4096];
    long code = build_cmdline(args, 3, cmd, WPATH + 64) ? mgr_job_run(d, g_vslop, cmd, "Looking for the certificate...", out, sizeof out) : -1;
    if (code == MGR_JOB_CANCELLED) return;
    ask(d, MB_OK | (code == 0 ? MB_ICONINFORMATION : MB_ICONWARNING), "%s%s", out[0] ? out : "vslop -hcs-cert check gave no answer.",
        code == 0 ? "" : "\n\nAdd... creates one (an administrator prompt).");
}
/* Settings > Engine > Add...: `vslop -hcs-cert create` through one
 * elevation prompt, on this click only; then the check again */
static void hcs_cert_create(HWND d)
{
    if (ask(d, MB_OKCANCEL | MB_ICONINFORMATION,
            "The VM's window (Hyper-V's basic session) needs a TLS certificate in this computer's certificate store. vslop "
            "adds a self-signed one named \"VirtualSlop HCS basic session\" (docs/HCS_ENGINE.md says what it holds; "
            "`vslop -hcs-cert remove` takes it away).\n\nWindows asks for administrator rights for this once. Add it now?") != IDOK) return;
    HANDLE p;
    DWORD e = 0;
    if (!hcs_runas(d, g_vslop, L"-hcs-cert create", NULL, SW_HIDE, &p, &e)) {
        char why[300];
        hcs_runas_why(e, "no certificate was added", why, sizeof why);
        ask(d, MB_OK | MB_ICONWARNING, "%s", why);
        return;
    }
    HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
    DWORD w = WaitForSingleObject(p, 60000), code = 1;
    SetCursor(old);
    if (w == WAIT_OBJECT_0) GetExitCodeProcess(p, &code);
    CloseHandle(p);
    if (w != WAIT_OBJECT_0) { ask(d, MB_OK | MB_ICONWARNING, "vslop -hcs-cert create did not finish within a minute."); return; }
    if (code) ask(d, MB_OK | MB_ICONWARNING, "vslop -hcs-cert create failed (exit code %lu).", (unsigned long)code);
    hcs_cert_check(d);
}

/* --------------------------------------------- after a failed start */
/* console.log's last 64 KB as text (NULL: none) */
static char *hcs_log_tail(const wchar_t *dir)
{
    wchar_t p[WPATH];
    join_w(p, dir, L"console.log");
    HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER sz;
    char *b = NULL;
    if (GetFileSizeEx(h, &sz)) {
        DWORD n = sz.QuadPart > 65536 ? 65536 : (DWORD)sz.QuadPart, got = 0;
        LARGE_INTEGER at;
        at.QuadPart = sz.QuadPart - n;
        b = (char *)malloc(n + 1);
        if (b && SetFilePointerEx(h, at, NULL, FILE_BEGIN) && ReadFile(h, b, n, &got, NULL)) b[got] = 0;
        else { free(b); b = NULL; }
    }
    CloseHandle(h);
    return b;
}
/* 1 = the log asked for something and it was shown (instead of "Show its log?") */
static int hcs_exit_hint(const wchar_t *dir)
{
    char *log = hcs_log_tail(dir);
    int k = mgr_hcs_hint(log);
    free(log);
    if (k == MGR_HINT_HVADMINS) {
        if (g_hvadmins_shown) return 0;
        g_hvadmins_shown = 1;
        ask(g_main, MB_OK | MB_ICONINFORMATION,
            "Windows lets only administrators and members of the \"Hyper-V Administrators\" group run Hyper-V's VMs. "
            "Add yourself once: open a Command Prompt as administrator and run\n\n    " MGR_HVADMINS_CMD "\n\n"
            "then sign out of Windows and in again. vslop-manager does not change groups itself.");
        return 1;
    }
    if (k == MGR_HINT_CERT) {
        if (ask(g_main, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2,
                "The VM's window needs Hyper-V's TLS certificate, and this computer has none.\n\nAdd it now (an administrator prompt)?") == IDYES)
            hcs_cert_create(g_main);
        return 1;
    }
    return 0;
}

#endif /* VSLOP_MANAGER_HCS_WIN_H */
