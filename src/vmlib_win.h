/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmlib_win.h - vslop.exe's side of "vslop list|show|start|stop|open|
 * snapshot" (src/ctl/vmlib.h), and what a double-click on vslop.exe does.
 * Included by src/vslop.c; main() calls vlw_main() for a command before
 * anything else, so none of this runs with a VM or under the sandbox.
 *
 * Each piece does what vslop-manager.exe does (src/manager_win.c,
 * manager_service_win.h), so that the two see the same VMs:
 *   library   the manager's settings (%APPDATA%\vslop\manager.cfg), else
 *             %USERPROFILE%\vslop VMs
 *   start     CreateProcess with stdin (NUL) and stdout/stderr
 *             (console.log) inherited, no console window, VSLOP_DEBUG from
 *             manager.cfg, the VM's folder as working folder; running.pid
 *             = "PID CREATION-TIME" (the manager's pidfile_write(), which
 *             its reattach_all() reads). Out of the terminal's job where
 *             Windows allows, so closing the terminal does not end the VM
 *   stop      \\.\pipe\vslop-ID (the manager's ctl_pipe_ask()), else the
 *             power button through the attach pipe (press_power()); the
 *             service, for a VM installed as one (svc_control())
 *   open      the manager's viewer window (src/attach_view_win.h)
 *
 * Double-click: vslop.exe started with no arguments in a console of its
 * own (GetConsoleProcessList() = 1: Explorer made the console for it, no
 * cmd, PowerShell or Terminal shares it) starts vslop-manager.exe from its
 * own folder instead of printing the usage into a window that closes at
 * once; if the manager is not there, a message box says what vslop.exe is.
 */
#ifndef VSLOP_VMLIB_WIN_H
#define VSLOP_VMLIB_WIN_H
#include "ctl/vmlib.h"
#include "attach_view_win.h"   /* the viewer (open) and the power button (stop) */
#include "host/win_acl.h"     /* the VM's folder made private before a start (AUD-07) */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"   /* headers of static functions: part used here */
#endif
#include "usbipd_win.h"       /* usb-device lines: usbipd state */
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#define VLW_PATH 2048
#define VLW_U8   (VLW_PATH * 3)
#define VLW_PIPE 128            /* \\.\pipe\vslop-ID */

static int vlw_u2w(const char *s, wchar_t *w, int n) { return MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) > 0; }
static int vlw_w2u(const wchar_t *w, char *s, int n) { return WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL) > 0; }

static void vlw_sleep_ms(int ms) { Sleep((DWORD)ms); }
static void vlw_exe_dir(wchar_t *d)
{
    DWORD r = GetModuleFileNameW(NULL, d, VLW_PATH);
    if (!r || r >= VLW_PATH) { d[0] = 0; return; }
    wchar_t *s = wcsrchr(d, L'\\');
    if (s) *s = 0;
}
static void vlw_settings_file(char *out, size_t n)
{
    wchar_t ad[MAX_PATH], p[VLW_PATH];
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, ad))) _snwprintf(p, VLW_PATH, L"%ls\\vslop\\manager.cfg", ad);
    else { wchar_t d[VLW_PATH]; vlw_exe_dir(d); _snwprintf(p, VLW_PATH, L"%ls\\vslop-manager.cfg", d); }   /* as the manager */
    p[VLW_PATH - 1] = 0;
    if (!vlw_w2u(p, out, (int)n)) out[0] = 0;
}
static void vlw_default_library(char *out, size_t n)
{
    wchar_t prof[MAX_PATH], p[VLW_PATH];
    out[0] = 0;
    if (!SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_PROFILE, NULL, 0, prof))) return;
    _snwprintf(p, VLW_PATH, L"%ls\\vslop VMs", prof);
    p[VLW_PATH - 1] = 0;
    if (!vlw_w2u(p, out, (int)n)) out[0] = 0;
}
static char *vlw_read_file(const char *path, size_t max, size_t *n)
{
    wchar_t w[VLW_PATH];
    if (!vlw_u2w(path, w, VLW_PATH)) return NULL;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || (unsigned long long)sz.QuadPart > max) { CloseHandle(h); return NULL; }
    char *b = (char *)malloc((size_t)sz.QuadPart + 2);
    DWORD got = 0;
    if (!b || !ReadFile(h, b, (DWORD)sz.QuadPart, &got, NULL) || got != (DWORD)sz.QuadPart) { free(b); CloseHandle(h); return NULL; }
    CloseHandle(h);
    b[got] = 0;
    *n = got;
    return b;
}
static DWORD vlw_attr(const char *p)
{
    wchar_t w[VLW_PATH];
    return vlw_u2w(p, w, VLW_PATH) ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
}
static int vlw_is_dir(const char *p) { DWORD a = vlw_attr(p); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
static int vlw_is_file(const char *p) { DWORD a = vlw_attr(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static int vlw_full_path(const char *p, char *out, size_t n)
{
    wchar_t w[VLW_PATH], f[VLW_PATH];
    if (!vlw_u2w(p, w, VLW_PATH)) return 0;
    DWORD r = GetFullPathNameW(w, VLW_PATH, f, NULL);
    return r && r < VLW_PATH && vlw_w2u(f, out, (int)n);
}
static int vlw_list_dirs(const char *dir, void (*fn)(void *ctx, const char *name), void *ctx)
{
    wchar_t w[VLW_PATH], pat[VLW_PATH];
    if (!vlw_u2w(dir, w, VLW_PATH)) return 0;
    _snwprintf(pat, VLW_PATH, L"%ls\\*", w);
    pat[VLW_PATH - 1] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(pat, &fd);
    if (f == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        char name[VLW_U8];
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (vlw_w2u(fd.cFileName, name, sizeof name)) fn(ctx, name);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return 1;
}
static void vlw_join(wchar_t *out, const char *dir, const wchar_t *name)
{
    wchar_t w[VLW_PATH];
    if (!vlw_u2w(dir, w, VLW_PATH)) w[0] = 0;
    size_t l = wcslen(w);
    _snwprintf(out, VLW_PATH, l && w[l - 1] == L'\\' ? L"%ls%ls" : L"%ls\\%ls", w, name);
    out[VLW_PATH - 1] = 0;
}
static unsigned long long vlw_ft(const FILETIME *f) { return ((unsigned long long)f->dwHighDateTime << 32) | f->dwLowDateTime; }

/* running.pid's process, still the one it names (its creation time): an
 * open handle with `access`, or NULL */
static HANDLE vlw_vm_process(const char *vmdir, DWORD access, long *pid)
{
    char p[VLW_U8];
    size_t n;
    *pid = 0;
    snprintf(p, sizeof p, "%s\\running.pid", vmdir);
    char *b = vlw_read_file(p, 64, &n);
    if (!b) return NULL;
    unsigned long id = 0;
    unsigned long long t = 0;
    int got = sscanf(b, "%lu %llu", &id, &t);
    free(b);
    HANDLE h = got == 2 && id ? OpenProcess(access | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)id) : NULL;
    FILETIME c, e, k, u;
    if (h && GetProcessTimes(h, &c, &e, &k, &u) && vlw_ft(&c) == t && WaitForSingleObject(h, 0) == WAIT_TIMEOUT) { *pid = (long)id; return h; }
    if (h) CloseHandle(h);
    return NULL;
}
static int vlw_running(const char *vmdir, long *pid)
{
    HANDLE h = vlw_vm_process(vmdir, 0, pid);
    if (h) CloseHandle(h);
    return h != NULL;
}
static int vlw_kill(const char *vmdir, long pid)
{
    long p;
    HANDLE h = vlw_vm_process(vmdir, PROCESS_TERMINATE, &p);
    int ok = h && p == pid && TerminateProcess(h, 1);
    if (h) CloseHandle(h);
    return ok;
}

/* this process's environment with VSLOP_DEBUG set to dbg (removed for
 * ""): malloc'ed (the manager's child_env()) */
static wchar_t *vlw_env(const char *dbg)
{
    wchar_t *cur = GetEnvironmentStringsW(), wdbg[200];
    size_t n = 0;
    while (cur[n]) n += wcslen(cur + n) + 1;
    if (!vlw_u2w(dbg ? dbg : "", wdbg, 200)) wdbg[0] = 0;
    size_t add = wdbg[0] ? wcslen(wdbg) + 16 : 0;
    wchar_t *env = (wchar_t *)malloc((n + add + 2) * sizeof *env);
    if (!env) { FreeEnvironmentStringsW(cur); return NULL; }
    size_t o = 0;
    for (size_t i = 0; cur[i]; i += wcslen(cur + i) + 1) {
        if (!_wcsnicmp(cur + i, L"VSLOP_DEBUG=", 12)) continue;
        size_t l = wcslen(cur + i) + 1;
        memcpy(env + o, cur + i, l * sizeof *env);
        o += l;
    }
    if (wdbg[0]) { _snwprintf(env + o, add, L"VSLOP_DEBUG=%ls", wdbg); env[o + add - 1] = 0; o += wcslen(env + o) + 1; }
    env[o++] = 0;
    if (o == 1) env[o++] = 0;
    FreeEnvironmentStringsW(cur);
    return env;
}
static int vlw_spawn(const char *vmdir, const char *const *args, int n, const char *debug, long *pidout, char *err, size_t errn)
{
    static char line[32768];
    static wchar_t cmd[32768];
    wchar_t exe[VLW_PATH], dir[VLW_PATH], logp[VLW_PATH], oldp[VLW_PATH], pidp[VLW_PATH], tmp[VLW_PATH + 8];
    if (!vmlib_cmdline(args, n, line, sizeof line) || !vlw_u2w(line, cmd, 32768)) { snprintf(err, errn, "the command line is too long"); return 0; }
    if (!vlw_u2w(args[0], exe, VLW_PATH) || !vlw_u2w(vmdir, dir, VLW_PATH)) { snprintf(err, errn, "a path is too long"); return 0; }
    {   /* AUD-07: as vslop-manager's start: no other user may read the token or change the settings */
        char why[600];
        if (!wacl_vm_dir_secure(dir, 0, why, sizeof why)) { snprintf(err, errn, "%s", why); return 0; }
    }
    vlw_join(logp, vmdir, L"console.log");
    vlw_join(oldp, vmdir, L"console.old.log");
    vlw_join(pidp, vmdir, L"running.pid");
    MoveFileExW(logp, oldp, MOVEFILE_REPLACE_EXISTING);
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE log = CreateFileW(logp, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (log == INVALID_HANDLE_VALUE) { snprintf(err, errn, "cannot create console.log in the VM's folder (error %lu)", GetLastError()); return 0; }
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = log;
    si.hStdError = log;
    PROCESS_INFORMATION pi;
    wchar_t *env = vlw_env(debug);
    /* Inherited: only nul and log. The manager passes an explicit handle
     * list (it holds many handles); this short-lived process has made no
     * other inheritable handle. */
    DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
    BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, flags | CREATE_BREAKAWAY_FROM_JOB, env, dir, &si, &pi);
    if (!ok && GetLastError() == ERROR_ACCESS_DENIED) ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, flags, env, dir, &si, &pi);   /* a job that allows no breakaway */
    DWORD e = GetLastError();
    free(env);
    CloseHandle(log);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { snprintf(err, errn, "cannot start %s (error %lu)", args[0], e); return 0; }
    CloseHandle(pi.hThread);
    FILETIME c, x, k, u;
    if (GetProcessTimes(pi.hProcess, &c, &x, &k, &u)) {   /* running.pid, as the manager's pidfile_write() */
        char b[64];
        snprintf(b, sizeof b, "%lu %llu\n", (unsigned long)pi.dwProcessId, vlw_ft(&c));
        _snwprintf(tmp, VLW_PATH + 8, L"%ls.new", pidp);
        tmp[VLW_PATH + 7] = 0;
        HANDLE f = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD put = 0;
            BOOL w = WriteFile(f, b, (DWORD)strlen(b), &put, NULL) && put == strlen(b);
            CloseHandle(f);
            if (!w || !MoveFileExW(tmp, pidp, MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp);
        }
    }
    CloseHandle(pi.hProcess);
    *pidout = (long)pi.dwProcessId;
    return 1;
}

/* the control pipe: greeting, the command, its answer (the manager's
 * ctl_pipe_ask()) */
static DWORD vlw_wait_ms = 5000;   /* the answer's wait: VMLIB_CTL_WAIT_MS() (a command runs alone) */
static int vlw_pipe_io(HANDLE h, HANDLE ev, int write, void *p, DWORD n, DWORD *got)
{
    OVERLAPPED o;
    memset(&o, 0, sizeof o);
    o.hEvent = ev;
    ResetEvent(ev);
    BOOL ok = write ? WriteFile(h, p, n, got, &o) : ReadFile(h, p, n, got, &o);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ev, vlw_wait_ms) != WAIT_OBJECT_0) { CancelIo(h); GetOverlappedResult(h, &o, got, TRUE); return 0; }
        ok = GetOverlappedResult(h, &o, got, FALSE);
    }
    return ok && *got;
}
static int vlw_pipe_line(HANDLE h, HANDLE ev, char *b, int n)
{
    int o = 0;
    while (o + 1 < n) {
        char c;
        DWORD got;
        if (!vlw_pipe_io(h, ev, 0, &c, 1, &got)) { b[o] = 0; return 0; }
        if (c == '\n') break;
        if (c != '\r') b[o++] = c;
    }
    b[o] = 0;
    return 1;
}
static int vlw_ctl(const char *id, const char *cmd, char *reply, size_t replyn, char *err, size_t errn)
{
    wchar_t pn[VLW_PIPE];
    _snwprintf(pn, VLW_PIPE - 1, L"\\\\.\\pipe\\vslop-%hs", id);
    pn[VLW_PIPE - 1] = 0;
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 50 && h == INVALID_HANDLE_VALUE; i++) {
        h = CreateFileW(pn, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (h != INVALID_HANDLE_VALUE) break;
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND) return -1;
        if (e != ERROR_PIPE_BUSY) { snprintf(err, errn, "cannot open the VM's control pipe (error %lu)", e); return 0; }
        Sleep(100);   /* another session (the manager, a script): wait a little */
    }
    if (h == INVALID_HANDLE_VALUE) { snprintf(err, errn, "the VM's control pipe is busy"); return 0; }
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    char line[1400] = "", c[4200];
    DWORD got;
    int ok = ev && vlw_pipe_line(h, ev, line, sizeof line) && !strncmp(line, "OK", 2);
    if (!ok) snprintf(err, errn, "the VM's control pipe did not answer (%s)", line);
    int cl = snprintf(c, sizeof c, "%s\n", cmd);
    if (ok && (cl < 0 || (size_t)cl >= sizeof c)) { ok = 0; snprintf(err, errn, "the command is too long"); }
    vlw_wait_ms = VMLIB_CTL_WAIT_MS(cmd);
    if (ok && !(vlw_pipe_io(h, ev, 1, c, (DWORD)strlen(c), &got) && vlw_pipe_line(h, ev, line, sizeof line) && !strncmp(line, "OK", 2))) {
        ok = 0;
        snprintf(err, errn, "%s", line[0] == 'E' && line[1] == 'R' && line[2] == 'R' ? line + (line[3] ? 4 : 3) : line);
    }
    if (ok && reply && replyn) snprintf(reply, replyn, "%s", line + (line[2] ? 3 : 2));
    vlw_wait_ms = 5000;
    if (ok) vlw_pipe_io(h, ev, 1, "quit\n", 5, &got);
    if (ev) CloseHandle(ev);
    CloseHandle(h);
    return ok;
}
/* the ACPI power button through the attach pipe (the manager's press_power()) */
static int vlw_power_button(const char *id, char *err, size_t errn)
{
    AttClient c;
    if (!attc_open(&c, id, err, errn)) return 0;
    AttMsg p = { ATT_POWER, 0, 0, 0, 0, 0 };
    int ok = attc_send(&c, &p);
    attc_close(&c);
    if (!ok) snprintf(err, errn, "the VM did not take the message");
    return ok;
}
static int vlw_service(const char *svc, int op, char *err, size_t errn)
{
    wchar_t sn[64];
    if (!vlw_u2w(svc, sn, 64)) return op ? 0 : -1;
    SC_HANDLE m = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!m) { snprintf(err, errn, "cannot reach the Service Control Manager (error %lu)", GetLastError()); return op ? 0 : -1; }
    SC_HANDLE s = OpenServiceW(m, sn, op == 0 ? SERVICE_QUERY_STATUS : op == 1 ? SERVICE_START : SERVICE_STOP);
    int r = op ? 0 : -1;
    SERVICE_STATUS st;
    if (op == 0) {   /* as the manager's svc_query() */
        if (s && QueryServiceStatus(s, &st))
            r = st.dwCurrentState == SERVICE_RUNNING ? 1 : st.dwCurrentState == SERVICE_START_PENDING ? 2 :
                st.dwCurrentState == SERVICE_STOP_PENDING ? 3 : st.dwCurrentState == SERVICE_STOPPED ? 0 : 1;
        else if (!s && GetLastError() == ERROR_ACCESS_DENIED) r = 0;   /* there, but not ours to ask */
    } else if (!s) snprintf(err, errn, "cannot open the service %s (error %lu)", svc, GetLastError());
    else if (op == 1) { r = StartServiceW(s, 0, NULL) != 0; if (!r) snprintf(err, errn, "the service did not start (error %lu); see service.log in the VM's folder", GetLastError()); }
    else { r = ControlService(s, SERVICE_CONTROL_STOP, &st) != 0; if (!r) snprintf(err, errn, "the service did not take the stop request (error %lu)", GetLastError()); }
    if (s) CloseServiceHandle(s);
    CloseServiceHandle(m);
    return r;
}
static int vlw_open_screen(const char *id, const char *title, char *err, size_t errn)
{
    wchar_t t[VLW_PATH];
    if (!vlw_u2w(title, t, VLW_PATH)) t[0] = 0;
    HWND h = attv_open(GetModuleHandleW(NULL), id, t, err, errn);
    if (!h) return 0;
    MSG m;
    while (IsWindow(h) && GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 1;
}

/* ---- double-click */
/* Started from Explorer (or a shortcut): the console is this process's alone */
static int vlw_own_console(void)
{
    DWORD list[2];
    return GetConsoleWindow() != NULL && GetConsoleProcessList(list, 2) == 1;
}
static int vlw_open_manager(void)
{
    wchar_t d[VLW_PATH], m[VLW_PATH + 32];
    vlw_exe_dir(d);
    _snwprintf(m, VLW_PATH + 32, L"%ls\\vslop-manager.exe", d);
    m[VLW_PATH + 31] = 0;
    FreeConsole();   /* the console Explorer made for vslop.exe goes now, not when the manager is up */
    DWORD a = GetFileAttributesW(m);
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY)) {
        wchar_t msg[VLW_PATH + 600];
        _snwprintf(msg, VLW_PATH + 600,
                   L"vslop.exe runs one virtual machine from a command line: open Command Prompt, PowerShell or "
                   L"Terminal and run vslop (alone, it lists its options; vslop help lists the commands).\n\n"
                   L"The VM manager, vslop-manager.exe, makes and starts VMs in a window. It is not in this folder:\n%ls\n\n"
                   L"Get it from the same release as vslop.exe and keep the two together.", d);
        msg[VLW_PATH + 599] = 0;
        MessageBoxW(NULL, msg, L"vslop", MB_OK | MB_ICONINFORMATION);
        return 1;
    }
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessW(m, NULL, NULL, NULL, FALSE, 0, NULL, d, &si, &pi)) {
        wchar_t msg[VLW_PATH + 100];
        _snwprintf(msg, VLW_PATH + 100, L"Cannot start %ls (error %lu).", m, GetLastError());
        msg[VLW_PATH + 99] = 0;
        MessageBoxW(NULL, msg, L"vslop", MB_OK | MB_ICONERROR);
        return 1;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}

/* usb_list: usbipd-win's own list (one usbipd on this computer, whatever its port) */
static int vlw_usb_list(int port, struct MgrUsbHost *out, int max, char *err, size_t errn)
{
    int missing;
    (void)port;
    int n = usbipd_state(out, max, &missing, err, errn);
    return n < 0 && missing ? -2 : n;
}
static int vlw_usb_share(const char *busid, char *err, size_t errn) { return usbipd_bind_admin(NULL, busid, err, errn); }

static UINT vlw_old_cp;
static void vlw_restore_cp(void) { if (vlw_old_cp) SetConsoleOutputCP(vlw_old_cp); }
/* The host for vmlib_main() and vmlib_disk_owner(); core: what vslop.c
 * gives (snapshot, check_opt, save_file, clone, random), or NULL */
static VmlibHost vlw_host(const VmlibHost *core)
{
    static char self[VLW_U8];
    wchar_t w[VLW_PATH];
    DWORD r = GetModuleFileNameW(NULL, w, VLW_PATH);
    if (!r || r >= VLW_PATH || !vlw_w2u(w, self, sizeof self)) self[0] = 0;
    VmlibHost h;
    memset(&h, 0, sizeof h);
    h.has_attach = 1;
    h.exe = self;
    h.platform = "Windows";
    h.settings_file = vlw_settings_file;
    h.default_library = vlw_default_library;
    h.read_file = vlw_read_file;
    h.is_dir = vlw_is_dir;
    h.is_file = vlw_is_file;
    h.full_path = vlw_full_path;
    h.list_dirs = vlw_list_dirs;
    h.running = vlw_running;
    h.spawn = vlw_spawn;
    h.ctl = vlw_ctl;
    h.power_button = vlw_power_button;
    h.kill = vlw_kill;
    h.service = vlw_service;
    h.open_screen = vlw_open_screen;
    h.sleep_ms = vlw_sleep_ms;
    h.usb_list = vlw_usb_list;
    if (core) {
        h.snapshot = core->snapshot;
        h.check_opt = core->check_opt;
        h.save_file = core->save_file;
        h.clone = core->clone;
        h.random = core->random;
        h.linked_image = core->linked_image;
    }
    return h;
}
static int vlw_main(int argc, char **argv, const VmlibHost *core)
{
    vlw_old_cp = GetConsoleOutputCP();   /* names and paths are UTF-8 */
    if (vlw_old_cp && SetConsoleOutputCP(CP_UTF8)) atexit(vlw_restore_cp);
    else vlw_old_cp = 0;
    VmlibHost h = vlw_host(core);
    h.usb_share = vlw_usb_share;
    return vmlib_main(argc, argv, &h);
}
#endif /* VSLOP_VMLIB_WIN_H */
