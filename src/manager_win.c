/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * manager_win.c - vslop-manager.exe: a window to create, configure, start and
 * stop vslop VMs on Windows, so nobody has to type command lines.
 *
 * Each VM is a folder in the library (default "%USERPROFILE%\vslop VMs")
 * holding vm.cfg (vslop's -config file), manager.cfg (debug traces and extra
 * options: not vslop options), its disk, TPM state and console.log. The list
 * is the library's folders. Starting a VM runs vslop.exe from the manager's
 * own folder as "vslop.exe -config <folder>\vm.cfg [extra options]" with
 * CreateProcessW (no shell), the VM's folder as working directory, stdout
 * and stderr into console.log, VSLOP_DEBUG in its environment. A running
 * VM's process id and start time are kept in running.pid so a restarted
 * manager finds it again.
 *
 * The logic without the window - vm.cfg, names, quoting, the disk check,
 * .vbox import - is in manager_core.h, tested by tests/test_manager.c.
 * "--selftest LIBRARY [--vslop EXE]" runs the whole manager without a user
 * (tests/test_manager.sh, under Wine); see selftest() at the end.
 *
 * Plain Win32 and common controls; dialogs in manager.rc; manifest for
 * common controls 6 and per-monitor DPI awareness. Strings are UTF-16 at
 * the Windows API and UTF-8 inside (files, manager_core.h).
 */
#define _CRT_SECURE_NO_WARNINGS
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600   /* PROC_THREAD_ATTRIBUTE_HANDLE_LIST */
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdarg.h>
#include "manager_core.h"
#include "host/win_acl.h"   /* owner-only VM folders (review S9, D24) */
#include "manager_res.h"
#include "version.h"

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")
#endif

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif
#define WPATH 2048
#define WM_APP_EXITED (WM_APP + 1)
#define MAX_RUN 64
#define STOP_WAIT_MS 10000
#define LOG_TAIL (256 * 1024)

typedef struct {
    wchar_t dir[WPATH];           /* the VM's folder */
    char dir8[MGR_PATH];
    MgrVm vm;
    int ok;                       /* vm.cfg read */
    char err[300];
} VmItem;

typedef struct {
    int used;
    wchar_t dir[WPATH];
    HANDLE proc, wait;
    DWORD pid;
    char disk[MGR_PATH];          /* absolute path of its hard disk, "" if none */
    int stopping;
    int wait_s;                   /* how long a stop or shutdown is given before the manager asks */
    int recording;                /* "record start" answered OK, no stop yet (as far as the manager knows) */
} Run;

static int svc_query(const VmItem *it);              /* manager_service_win.h */
static const wchar_t *svc_state_text(int st);
static int svc_control(const VmItem *it, int start, char *err, size_t errn);

static HINSTANCE g_inst;
static HWND g_main, g_list, g_logdlg;
static MgrSettings g_set;
static wchar_t g_set_path[WPATH], g_exe_dir[WPATH], g_vslop[WPATH];
static VmItem *g_vms;
static int g_nvms;
static Run g_run[MAX_RUN];
static wchar_t g_logdir[WPATH];
static int g_selftest;
static int g_st_fail, g_st_checks;

/* ------------------------------------------------------------ strings */
static int u2w(const char *s, wchar_t *w, int n)
{
    int r = MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    if (!r && n) w[0] = 0;
    return r != 0;
}
static int w2u(const wchar_t *w, char *s, int n)
{
    int r = WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    if (!r && n) s[0] = 0;
    return r != 0;
}
static void say(const char *fmt, ...);

/* a message box (UTF-8 text); in --selftest the default answer, logged */
static int ask(HWND owner, UINT flags, const char *fmt, ...)
{
    char b[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (g_selftest) {
        say("message: %s", b);
        UINT t = flags & 0xF;
        if (t == MB_YESNO || t == MB_YESNOCANCEL) return (flags & MB_DEFBUTTON2) ? IDNO : IDYES;
        if (t == MB_OKCANCEL) return (flags & MB_DEFBUTTON2) ? IDCANCEL : IDOK;
        return IDOK;
    }
    static wchar_t w[2048];
    u2w(b, w, 2048);
    return MessageBoxW(owner, w, L"vslop VM manager", flags);
}
static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static void get_text8(HWND dlg, int id, char *out, int n)
{
    wchar_t w[WPATH];
    GetDlgItemTextW(dlg, id, w, WPATH);
    w2u(w, out, n);
    /* trim spaces at both ends: they are never meant in a field */
    char *p = out;
    while (*p == ' ') p++;
    memmove(out, p, strlen(p) + 1);
    size_t l = strlen(out);
    while (l && out[l - 1] == ' ') out[--l] = 0;
}
static void set_text8(HWND dlg, int id, const char *s)
{
    wchar_t w[WPATH];
    u2w(s, w, WPATH);
    SetDlgItemTextW(dlg, id, w);
}

/* ------------------------------------------------------------ files */
static char *read_file_w(const wchar_t *path, size_t max, size_t *n)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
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
static int write_file_w(const wchar_t *path, const char *data, size_t n)
{
    wchar_t tmp[WPATH + 8];
    _snwprintf(tmp, WPATH + 8, L"%ls.new", path);
    tmp[WPATH + 7] = 0;
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE | WRITE_DAC, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    wacl_copy_protected(path, h);   /* a file with an access list of its own keeps it */
    DWORD put = 0;
    BOOL ok = WriteFile(h, data, (DWORD)n, &put, NULL) && put == n;
    if (!CloseHandle(h)) ok = FALSE;
    if (ok && MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING)) return 1;
    DeleteFileW(tmp);
    return 0;
}
static int file_exists_w(const wchar_t *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static int dir_exists_w(const wchar_t *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static void join_w(wchar_t *out, const wchar_t *dir, const wchar_t *name)
{
    size_t l = wcslen(dir);
    _snwprintf(out, WPATH, l && dir[l - 1] == L'\\' ? L"%ls%ls" : L"%ls\\%ls", dir, name);
    out[WPATH - 1] = 0;
}
/* a VM path (relative to its folder, or absolute) as a full Windows path */
static int full_path8(const char *vmdir8, const char *p, char *out, size_t outn)
{
    char j[MGR_PATH];
    wchar_t w[WPATH], f[WPATH];
    if (!*p || !mgr_join(vmdir8, p, j, sizeof j) || !u2w(j, w, WPATH)) return 0;
    DWORD r = GetFullPathNameW(w, WPATH, f, NULL);
    if (!r || r >= WPATH) return 0;
    return w2u(f, out, (int)outn);
}
static int mkdirs_w(const wchar_t *p)
{
    if (dir_exists_w(p)) return 1;
    int r = SHCreateDirectoryExW(NULL, p, NULL);
    return r == ERROR_SUCCESS || r == ERROR_ALREADY_EXISTS || r == ERROR_FILE_EXISTS;
}

/* ------------------------------------------------------------ settings */
static void settings_load(void)
{
    size_t n;
    char *b = read_file_w(g_set_path, CFG_MAX_FILE, &n);
    if (b) {
        char err[300];
        MgrSettings s = g_set;
        if (mgr_settings_parse(b, n, &s, err, sizeof err)) g_set = s;
        free(b);
    }
    if (!g_set.library[0]) {
        wchar_t prof[MAX_PATH], lib[WPATH];
        if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_PROFILE, NULL, 0, prof))) {
            join_w(lib, prof, L"vslop VMs");
            w2u(lib, g_set.library, sizeof g_set.library);
        }
    }
    if (!g_set.ovmf[0]) {                 /* OVMF.fd next to the manager */
        wchar_t f[WPATH];
        join_w(f, g_exe_dir, L"OVMF.fd");
        if (file_exists_w(f)) w2u(f, g_set.ovmf, sizeof g_set.ovmf);
    }
}
static int settings_save(void)
{
    char b[8192];
    if (!mgr_settings_write(&g_set, b, sizeof b)) return 0;
    wchar_t dir[WPATH];
    wcscpy(dir, g_set_path);
    wchar_t *s = wcsrchr(dir, L'\\');
    if (s) { *s = 0; mkdirs_w(dir); }
    return write_file_w(g_set_path, b, strlen(b));
}

/* ------------------------------------------------------------ VMs */
static int vm_load(VmItem *it)
{
    wchar_t p[WPATH];
    size_t n;
    char err[300];
    it->ok = 0;
    memset(&it->vm, 0, sizeof it->vm);
    join_w(p, it->dir, L"manager.cfg");
    char *b = read_file_w(p, CFG_MAX_FILE, &n);
    if (b) {
        if (!mgr_vmside_parse(b, n, &it->vm, err, sizeof err)) it->vm.debug[0] = it->vm.extra[0] = 0;
        free(b);
    }
    join_w(p, it->dir, L"vm.cfg");
    b = read_file_w(p, CFG_MAX_FILE, &n);
    if (!b) { snprintf(it->err, sizeof it->err, "vm.cfg cannot be read (or is larger than 64 KB)"); return 0; }
    it->ok = mgr_vm_parse(b, n, &it->vm, err, sizeof err);
    free(b);
    if (!it->ok) snprintf(it->err, sizeof it->err, "vm.cfg: %s", err);
    return it->ok;
}
/* A VM's folder holds vm.cfg (a control token, paths), the TPM state,
 * the disk and console.log: SYSTEM, Administrators and this user only,
 * whatever the library folder allows (review S9, D24; win_acl.h). Done
 * when the folder is made, and once for a folder from an older manager.
 * What it holds inherits that; grants set on the folder itself (a
 * service's) stay. 0 = done or already so; else a Win32 error. */
static DWORD vm_dir_private(const wchar_t *dir)
{
    return wacl_is_protected(dir) ? 0 : wacl_make_private(dir, NULL, 1);
}
static int vm_save(const wchar_t *dir, const MgrVm *vm, char *err, size_t errn)
{
    static char b[CFG_MAX_FILE];
    wchar_t p[WPATH];
    if (!mgr_vm_write(vm, b, sizeof b, err, errn)) return 0;
    vm_dir_private(dir);   /* before vm.cfg is written; a file system without access lists (FAT) cannot */
    join_w(p, dir, L"vm.cfg");
    if (!write_file_w(p, b, strlen(b))) { snprintf(err, errn, "cannot write vm.cfg (error %lu)", GetLastError()); return 0; }
    if (!mgr_vmside_write(vm, b, sizeof b)) { snprintf(err, errn, "manager.cfg: a value is too long"); return 0; }
    join_w(p, dir, L"manager.cfg");
    if (!write_file_w(p, b, strlen(b))) { snprintf(err, errn, "cannot write manager.cfg (error %lu)", GetLastError()); return 0; }
    return 1;
}

static int run_find(const wchar_t *dir)
{
    for (int i = 0; i < MAX_RUN; i++) if (g_run[i].used && !_wcsicmp(g_run[i].dir, dir)) return i;
    return -1;
}

static int cmp_items(const void *a, const void *b)
{
    return _wcsicmp(wcsrchr(((const VmItem *)a)->dir, L'\\'), wcsrchr(((const VmItem *)b)->dir, L'\\'));
}
static void scan_library(void)
{
    wchar_t lib[WPATH], pat[WPATH];
    free(g_vms);
    g_vms = NULL;
    g_nvms = 0;
    if (!u2w(g_set.library, lib, WPATH) || !lib[0]) return;
    join_w(pat, lib, L"*");
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(pat, &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    int cap = 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        wchar_t dir[WPATH], cfg[WPATH];
        join_w(dir, lib, fd.cFileName);
        join_w(cfg, dir, L"vm.cfg");
        if (!file_exists_w(cfg)) continue;
        if (g_nvms == cap) {
            cap = cap ? cap * 2 : 16;
            VmItem *n = (VmItem *)realloc(g_vms, (size_t)cap * sizeof *n);
            if (!n) break;
            g_vms = n;
        }
        VmItem *it = &g_vms[g_nvms++];
        memset(it, 0, sizeof *it);
        wcscpy(it->dir, dir);
        w2u(dir, it->dir8, sizeof it->dir8);
        vm_load(it);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    if (g_nvms > 1) qsort(g_vms, (size_t)g_nvms, sizeof *g_vms, cmp_items);
}
static const wchar_t *vm_folder_name(const VmItem *it)
{
    const wchar_t *s = wcsrchr(it->dir, L'\\');
    return s ? s + 1 : it->dir;
}

/* ------------------------------------------------------------ list */
static int selected(void)
{
    int i = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
    return i >= 0 && i < g_nvms ? i : -1;
}
static void update_buttons(void)
{
    int i = selected();
    int run = i >= 0 && run_find(g_vms[i].dir) >= 0;
    int ok = i >= 0 && g_vms[i].ok;
    int svc = i >= 0 ? svc_query(&g_vms[i]) : -1, svc_run = svc >= 0 && svc != SERVICE_STOPPED;
    EnableWindow(GetDlgItem(g_main, IDC_SETTINGS), ok);
    EnableWindow(GetDlgItem(g_main, IDC_START), ok && !run && !svc_run);
    EnableWindow(GetDlgItem(g_main, IDC_STOP), run || svc == SERVICE_RUNNING);
    EnableWindow(GetDlgItem(g_main, IDC_SHUTDOWN), run || svc == SERVICE_RUNNING);
    EnableWindow(GetDlgItem(g_main, IDC_VIEW), run || svc_run);
    EnableWindow(GetDlgItem(g_main, IDC_SERVICE), ok && !run && !svc_run);
    SetDlgItemTextW(g_main, IDC_SERVICE, svc >= 0 ? L"Remove ser&vice..." : L"Install as ser&vice...");
    EnableWindow(GetDlgItem(g_main, IDC_RESET), run);   /* through the control pipe the manager gives every VM */
    EnableWindow(GetDlgItem(g_main, IDC_SHOT), run);
    EnableWindow(GetDlgItem(g_main, IDC_REC), run);
    int rr = i >= 0 ? run_find(g_vms[i].dir) : -1;
    SetDlgItemTextW(g_main, IDC_REC, rr >= 0 && g_run[rr].recording ? L"Stop re&cording" : L"Re&cord");
    EnableWindow(GetDlgItem(g_main, IDC_DELETE), i >= 0 && !run && svc < 0);
    EnableWindow(GetDlgItem(g_main, IDC_FOLDER), i >= 0);
    EnableWindow(GetDlgItem(g_main, IDC_LOG), i >= 0);
    wchar_t st[600] = L"";
    if (i >= 0 && !g_vms[i].ok) { u2w(g_vms[i].err, st, 600); }
    else if (i >= 0) {
        wchar_t hd[400];
        u2w(g_vms[i].vm.hda[0] ? g_vms[i].vm.hda : "(no disk)", hd, 400);
        _snwprintf(st, 600, L"%ls   disk: %ls", g_vms[i].dir, hd);
        st[599] = 0;
    } else {
        wchar_t lib[WPATH];
        u2w(g_set.library, lib, WPATH);
        _snwprintf(st, 600, L"Library: %ls  (%d VMs)", lib, g_nvms);
        st[599] = 0;
    }
    SetDlgItemTextW(g_main, IDC_STATUS, st);
}
static void list_refresh(const wchar_t *keep)
{
    wchar_t sel[WPATH] = L"";
    int s = selected();
    if (keep) wcscpy(sel, keep);
    else if (s >= 0) wcscpy(sel, g_vms[s].dir);
    scan_library();
    ListView_DeleteAllItems(g_list);
    int pick = -1;
    for (int i = 0; i < g_nvms; i++) {
        VmItem *it = &g_vms[i];
        wchar_t name[MGR_NAME], os[64], mem[32], cpus[16], state[64];
        if (it->vm.name[0]) u2w(it->vm.name, name, MGR_NAME);
        else wcsncpy(name, vm_folder_name(it), MGR_NAME - 1), name[MGR_NAME - 1] = 0;
        int k = mgr_os_index(it->vm.os);
        u2w(it->vm.os[0] ? mgr_os_names[k] : "", os, 64);
        if (it->vm.ram_mb) _snwprintf(mem, 32, L"%u MB", it->vm.ram_mb); else wcscpy(mem, L"default");
        _snwprintf(cpus, 16, L"%d", it->vm.cpus ? it->vm.cpus : 1);
        int r = run_find(it->dir);
        if (!it->ok) wcscpy(state, L"error in vm.cfg");
        else if (r >= 0) wcscpy(state, g_run[r].stopping ? L"stopping" : g_run[r].recording ? L"running, recording" : L"running");
        else { int sv = svc_query(it); wcscpy(state, sv >= 0 ? svc_state_text(sv) : L"stopped"); }
        LVITEMW lv;
        memset(&lv, 0, sizeof lv);
        lv.mask = LVIF_TEXT;
        lv.iItem = i;
        lv.pszText = name;
        ListView_InsertItem(g_list, &lv);
        ListView_SetItemText(g_list, i, 1, os);
        ListView_SetItemText(g_list, i, 2, mem);
        ListView_SetItemText(g_list, i, 3, cpus);
        ListView_SetItemText(g_list, i, 4, state);
        if (sel[0] && !_wcsicmp(sel, it->dir)) pick = i;
    }
    if (pick < 0 && g_nvms) pick = 0;
    if (pick >= 0) {
        ListView_SetItemState(g_list, pick, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(g_list, pick, FALSE);
    }
    update_buttons();
}
static void set_state_text(const wchar_t *dir, const wchar_t *text)
{
    for (int i = 0; i < g_nvms; i++)
        if (!_wcsicmp(g_vms[i].dir, dir)) ListView_SetItemText(g_list, i, 4, (wchar_t *)text);
    update_buttons();
}

/* ------------------------------------------------------- processes */
static VOID CALLBACK on_exit(PVOID ctx, BOOLEAN timeout)
{
    (void)timeout;
    PostMessageW(g_main, WM_APP_EXITED, (WPARAM)(INT_PTR)ctx, 0);
}
static int run_add(const wchar_t *dir, HANDLE proc, DWORD pid, const char *disk)
{
    for (int i = 0; i < MAX_RUN; i++) {
        if (g_run[i].used) continue;
        Run *r = &g_run[i];
        memset(r, 0, sizeof *r);
        r->used = 1;
        wcscpy(r->dir, dir);
        r->proc = proc;
        r->pid = pid;
        snprintf(r->disk, sizeof r->disk, "%s", disk);
        if (!RegisterWaitForSingleObject(&r->wait, proc, on_exit, (PVOID)(INT_PTR)i, INFINITE, WT_EXECUTEONLYONCE)) r->wait = NULL;
        return i;
    }
    return -1;
}

/* running.pid: "pid creation-time" so a restarted manager finds its VMs */
static void pidfile_write(const wchar_t *dir, HANDLE proc, DWORD pid)
{
    FILETIME c, e, k, u;
    char b[64];
    wchar_t p[WPATH];
    if (!GetProcessTimes(proc, &c, &e, &k, &u)) return;
    snprintf(b, sizeof b, "%lu %llu\n", (unsigned long)pid, ((unsigned long long)c.dwHighDateTime << 32) | c.dwLowDateTime);
    join_w(p, dir, L"running.pid");
    write_file_w(p, b, strlen(b));
}
static void pidfile_remove(const wchar_t *dir)
{
    wchar_t p[WPATH];
    join_w(p, dir, L"running.pid");
    DeleteFileW(p);
}
static void reattach_all(void)
{
    for (int i = 0; i < g_nvms; i++) {
        VmItem *it = &g_vms[i];
        wchar_t p[WPATH];
        size_t n;
        if (run_find(it->dir) >= 0) continue;
        join_w(p, it->dir, L"running.pid");
        char *b = read_file_w(p, 64, &n);
        if (!b) continue;
        unsigned long pid = 0;
        unsigned long long t = 0;
        int got = sscanf(b, "%lu %llu", &pid, &t);
        free(b);
        HANDLE h = got == 2 ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, pid) : NULL;
        FILETIME c, e, k, u;
        if (h && GetProcessTimes(h, &c, &e, &k, &u) && (((unsigned long long)c.dwHighDateTime << 32) | c.dwLowDateTime) == t &&
            WaitForSingleObject(h, 0) == WAIT_TIMEOUT) {
            char disk[MGR_PATH] = "";
            full_path8(it->dir8, it->vm.hda, disk, sizeof disk);
            if (run_add(it->dir, h, pid, disk) >= 0) continue;
        }
        if (h) CloseHandle(h);
        pidfile_remove(it->dir);
    }
}

/* the environment block of this process with VSLOP_DEBUG set to dbg (or
 * removed); malloc'ed */
static wchar_t *child_env(const char *dbg)
{
    wchar_t *cur = GetEnvironmentStringsW();
    size_t n = 0;
    while (cur[n]) n += wcslen(cur + n) + 1;
    wchar_t wdbg[200];
    u2w(dbg, wdbg, 200);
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

/* command line for vslop: the exe, then args (UTF-8), quoted */
static int build_cmdline(const char *const *args, int n, wchar_t *out, int outn)
{
    static char line[32768];
    if (!mgr_cmdline(args, n, line, sizeof line)) return 0;
    return u2w(line, out, outn);
}

/* CreateProcessW with only the handles in `inherit` passed on (stdin,
 * stdout, stderr: the review's "inherited handles" item - without the list
 * every inheritable handle the manager holds at that moment would go to
 * the child). Falls back to plain inheritance where the attribute list is
 * missing. */
static BOOL spawn_with(const wchar_t *exe, wchar_t *cmd, DWORD flags, void *env, const wchar_t *dir, STARTUPINFOW *si,
                       HANDLE *inherit, int ninherit, PROCESS_INFORMATION *pi)
{
    HANDLE list[4];
    int n = 0;
    for (int i = 0; i < ninherit && n < 4; i++) {
        if (!inherit[i] || inherit[i] == INVALID_HANDLE_VALUE) continue;
        int dup = 0;
        for (int j = 0; j < n; j++) dup |= list[j] == inherit[i];
        if (!dup) list[n++] = inherit[i];
    }
    SIZE_T sz = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &sz);
    LPPROC_THREAD_ATTRIBUTE_LIST al = sz ? (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, sz) : NULL;
    if (al && InitializeProcThreadAttributeList(al, 1, 0, &sz)) {
        if (UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, (SIZE_T)n * sizeof list[0], NULL, NULL)) {
            STARTUPINFOEXW sx;
            memset(&sx, 0, sizeof sx);
            sx.StartupInfo = *si;
            sx.StartupInfo.cb = sizeof sx;
            sx.lpAttributeList = al;
            BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, n > 0, flags | EXTENDED_STARTUPINFO_PRESENT, env, dir, &sx.StartupInfo, pi);
            DWORD e = GetLastError();
            DeleteProcThreadAttributeList(al);
            HeapFree(GetProcessHeap(), 0, al);
            SetLastError(e);
            return ok;
        }
        DeleteProcThreadAttributeList(al);
    }
    if (al) HeapFree(GetProcessHeap(), 0, al);
    return CreateProcessW(exe, cmd, NULL, NULL, TRUE, flags, env, dir, si, pi);
}

static int vm_start(int idx, char *err, size_t errn)
{
    VmItem *it = &g_vms[idx];
    if (!vm_load(it)) { snprintf(err, errn, "%s", it->err); return 0; }
    if (run_find(it->dir) >= 0) { snprintf(err, errn, "It is running already."); return 0; }
    MgrVm *vm = &it->vm;
    if (!vm->hda[0] && !vm->cdrom[0] && !vm->bios[0]) {
        for (int i = 0; i < vm->nother; i++) if (!strcmp(vm->other[i].key, "fda") || !strcmp(vm->other[i].key, "kernel")) goto has_boot;
        snprintf(err, errn, "This VM has no disk, CD or firmware to start from: choose them in Settings.");
        return 0;
    }
has_boot:;
    char disk[MGR_PATH] = "";
    if (vm->hda[0] && !full_path8(it->dir8, vm->hda, disk, sizeof disk)) { snprintf(err, errn, "The disk path is too long."); return 0; }
    const char *used[MAX_RUN];
    int nu = 0;
    for (int i = 0; i < MAX_RUN; i++) used[nu++] = g_run[i].used ? g_run[i].disk : NULL;
    int other = mgr_disk_in_use(disk, used, nu);
    if (other >= 0) {
        char od[WPATH];
        w2u(g_run[other].dir, od, sizeof od);
        snprintf(err, errn, "The disk %s is in use by the running VM in %s. Two VMs on one disk would corrupt it.", disk, od);
        return 0;
    }
    if (vm->bios[0]) {
        char fw[MGR_PATH];
        wchar_t wfw[WPATH];
        if (!full_path8(it->dir8, vm->bios, fw, sizeof fw) || !u2w(fw, wfw, WPATH) || !file_exists_w(wfw)) {
            snprintf(err, errn, "The firmware file %s does not exist. Get OVMF.fd (see Preferences) and choose it in Settings.", vm->bios);
            return 0;
        }
    }
    if (!file_exists_w(g_vslop)) {
        char v[WPATH];
        w2u(g_vslop, v, sizeof v);
        snprintf(err, errn, "%s is missing: vslop.exe must be in the same folder as vslop-manager.exe.", v);
        return 0;
    }
    /* the command line */
    static char extra[64][MGR_PATH];
    const char *args[80];
    char exe8[WPATH], cfg8[WPATH];
    wchar_t cfg[WPATH];
    join_w(cfg, it->dir, L"vm.cfg");
    w2u(g_vslop, exe8, sizeof exe8);
    w2u(cfg, cfg8, sizeof cfg8);
    int na = 0;
    args[na++] = exe8;
    args[na++] = "-config";
    args[na++] = cfg8;
    char why[300];
    if (vm->extra[0] && !mgr_extra_ok(vm->extra, why, sizeof why)) { snprintf(err, errn, "%s", why); return 0; }
    char att_id[MGR_ID_MAX + 1], fname[MGR_NAME * 3];
    w2u(vm_folder_name(it), fname, sizeof fname);
    mgr_attach_id(vm->name[0] ? vm->name : fname, att_id, sizeof att_id);   /* as manager_service_win.h's vm_ids() */
    args[na++] = "-attach";          /* Open screen, and Shut down without a control port */
    args[na++] = att_id;
    char ctl_pipe[MGR_ID_MAX + 8];
    snprintf(ctl_pipe, sizeof ctl_pipe, "pipe:%s", att_id);
    args[na++] = "-control";         /* the manager's own: Reset, Shut down (this user only, no token) */
    args[na++] = ctl_pipe;
    int ne = mgr_split_args(vm->extra, extra, 64);
    for (int i = 0; i < ne; i++) args[na++] = extra[i];
    static wchar_t cmd[32768];
    if (!build_cmdline(args, na, cmd, 32768)) { snprintf(err, errn, "The command line is too long."); return 0; }

    /* console.log (the last one kept as console.old.log), stdin from NUL */
    wchar_t logp[WPATH], oldp[WPATH];
    join_w(logp, it->dir, L"console.log");
    join_w(oldp, it->dir, L"console.old.log");
    MoveFileExW(logp, oldp, MOVEFILE_REPLACE_EXISTING);
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE log = CreateFileW(logp, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (log == INVALID_HANDLE_VALUE) { snprintf(err, errn, "Cannot create console.log in the VM's folder (error %lu).", GetLastError()); return 0; }
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = log;
    si.hStdError = log;
    PROCESS_INFORMATION pi;
    wchar_t *env = child_env(vm->debug);
    HANDLE pass[2] = { nul, log };
    BOOL ok = spawn_with(g_vslop, cmd, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env, it->dir, &si, pass, 2, &pi);
    DWORD e = GetLastError();
    free(env);
    CloseHandle(log);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { snprintf(err, errn, "Cannot start vslop.exe (error %lu).", e); return 0; }
    CloseHandle(pi.hThread);
    if (run_add(it->dir, pi.hProcess, pi.dwProcessId, disk) < 0) {
        snprintf(err, errn, "Too many VMs running in this manager.");
        return 1;
    }
    pidfile_write(it->dir, pi.hProcess, pi.dwProcessId);
    return 1;
}

typedef struct { DWORD pid; int n; } CloseCtx;
static BOOL CALLBACK close_enum(HWND h, LPARAM l)
{
    CloseCtx *c = (CloseCtx *)l;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == c->pid && (GetWindowLongPtrW(h, GWL_STYLE) & WS_CAPTION) == WS_CAPTION && !GetWindow(h, GW_OWNER)) {
        PostMessageW(h, WM_CLOSE, 0, 0);
        c->n++;
    }
    return TRUE;
}
/* close the VM's window with a plain WM_CLOSE: vslop then exits at once,
 * like pulling the plug - the guest is not asked to shut down, and no
 * dialog comes up (only the user's X, SC_CLOSE, asks: src/close_win.h). A
 * window the user sent to the background is hidden, not gone, so it is
 * still found here. Terminate if it is still there after a while. */
static void vm_stop(int slot)
{
    Run *r = &g_run[slot];
    CloseCtx c = { r->pid, 0 };
    EnumWindows(close_enum, (LPARAM)&c);
    r->stopping = 1;
    set_state_text(r->dir, L"stopping");
    if (!c.n) {
        if (ask(g_main, MB_YESNO | MB_ICONWARNING, "This VM has no window to close (it may run with -kernel). Terminate vslop now?") == IDYES)
            TerminateProcess(r->proc, 1);
        else { r->stopping = 0; set_state_text(r->dir, L"running"); }
        return;
    }
    r->wait_s = STOP_WAIT_MS / 1000;
    SetTimer(g_main, 100 + slot, STOP_WAIT_MS, NULL);
}

static void on_stop_timeout(int slot)
{
    KillTimer(g_main, 100 + slot);
    if (slot < 0 || slot >= MAX_RUN || !g_run[slot].used || WaitForSingleObject(g_run[slot].proc, 0) != WAIT_TIMEOUT) return;
    if (ask(g_main, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2,
            "The VM did not stop within %d seconds. Terminate vslop?\n\nAnything the guest has not written to its disk yet is lost.",
            g_run[slot].wait_s) == IDYES)
        TerminateProcess(g_run[slot].proc, 1);
    else { g_run[slot].stopping = 0; set_state_text(g_run[slot].dir, L"running"); }
}

static void show_log(const wchar_t *dir);
static void on_exited(int slot)
{
    if (slot < 0 || slot >= MAX_RUN || !g_run[slot].used) return;
    Run *r = &g_run[slot];
    DWORD code = 0;
    GetExitCodeProcess(r->proc, &code);
    if (r->wait) UnregisterWaitEx(r->wait, NULL);
    CloseHandle(r->proc);
    KillTimer(g_main, 100 + slot);
    pidfile_remove(r->dir);
    wchar_t dir[WPATH];
    wcscpy(dir, r->dir);
    int stopping = r->stopping;
    r->used = 0;
    wchar_t st[64];
    if (code) _snwprintf(st, 64, L"stopped (exit code %lu)", (unsigned long)code); else wcscpy(st, L"stopped");
    set_state_text(dir, st);
    if (g_selftest) say("exited: code %lu", (unsigned long)code);
    if (code && !(stopping && code == 1)) {
        char d8[WPATH];
        w2u(dir, d8, sizeof d8);
        if (ask(g_main, MB_YESNO | MB_ICONWARNING, "The VM in %s stopped with exit code %lu. Show its log?", d8, (unsigned long)code) == IDYES)
            show_log(dir);
    }
}

static int ctl_send(SOCKET s, const char *line) { return send(s, line, (int)strlen(line), 0) == (int)strlen(line); }
static int ctl_line(SOCKET s, char *b, int n)
{
    int o = 0;
    while (o + 1 < n) {
        char c;
        if (recv(s, &c, 1, 0) != 1) return 0;
        if (c == '\n') break;
        b[o++] = c;
    }
    b[o] = 0;
    return 1;
}
/* One command over the VM's control pipe (-control pipe:ID, which the
 * manager always gives; this user only, so no token): greeting, the
 * command, its OK. 1 = done; 0 with the reason in err; -1 no such pipe. */
static DWORD g_pipe_wait = 5000;   /* ms an answer may take (longer for "record") */
static int pipe_io(HANDLE h, HANDLE ev, int write, void *p, DWORD n, DWORD *got)
{
    OVERLAPPED o;
    memset(&o, 0, sizeof o);
    o.hEvent = ev;
    ResetEvent(ev);
    BOOL ok = write ? WriteFile(h, p, n, got, &o) : ReadFile(h, p, n, got, &o);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ev, g_pipe_wait) != WAIT_OBJECT_0) { CancelIoEx(h, &o); GetOverlappedResult(h, &o, got, TRUE); return 0; }
        ok = GetOverlappedResult(h, &o, got, FALSE);
    }
    return ok && *got;
}
static int pipe_line(HANDLE h, HANDLE ev, char *b, int n)
{
    int o = 0;
    while (o + 1 < n) {
        char c;
        DWORD got;
        if (!pipe_io(h, ev, 0, &c, 1, &got)) { b[o] = 0; return 0; }
        if (c == '\n') break;
        if (c != '\r') b[o++] = c;
    }
    b[o] = 0;
    return 1;
}
/* ctl_pipe_cmd() that also gives the answer's text (after "OK ") in reply */
static int ctl_pipe_ask(const char *id, const char *cmd, char *reply, size_t replyn, char *err, size_t errn)
{
    wchar_t pn[MGR_ID_MAX + 40];
    _snwprintf(pn, MGR_ID_MAX + 39, L"\\\\.\\pipe\\vslop-%hs", id);
    pn[MGR_ID_MAX + 39] = 0;
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 50 && h == INVALID_HANDLE_VALUE; i++) {
        h = CreateFileW(pn, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (h != INVALID_HANDLE_VALUE) break;
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND) return -1;
        if (e != ERROR_PIPE_BUSY) { snprintf(err, errn, "Cannot open the VM's control pipe (error %lu).", e); return 0; }
        Sleep(100);   /* another session (a script): wait a little */
    }
    if (h == INVALID_HANDLE_VALUE) { snprintf(err, errn, "The VM's control pipe is busy."); return 0; }
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    char line[1400] = "", c[200];
    DWORD got;
    int ok = ev && pipe_line(h, ev, line, sizeof line) && !strncmp(line, "OK", 2);
    if (!ok) snprintf(err, errn, "The VM's control pipe did not answer (%s).", line);
    snprintf(c, sizeof c, "%s\n", cmd);
    if (ok && !(pipe_io(h, ev, 1, c, (DWORD)strlen(c), &got) && pipe_line(h, ev, line, sizeof line) && !strncmp(line, "OK", 2))) {
        ok = 0;
        snprintf(err, errn, "%s", line[0] == 'E' && line[1] == 'R' && line[2] == 'R' ? line + (line[3] ? 4 : 3) : line);
    }
    if (ok && reply && replyn) snprintf(reply, replyn, "%s", line + (line[2] ? 3 : 2));
    if (ok) pipe_io(h, ev, 1, "quit\n", 5, &got);
    if (ev) CloseHandle(ev);
    CloseHandle(h);
    return ok;
}
static int ctl_pipe_cmd(const char *id, const char *cmd, char *err, size_t errn)
{
    return ctl_pipe_ask(id, cmd, NULL, 0, err, errn);
}

/* Screenshot and recording: through the VM's control pipe (the VM saves
 * into its folder's "screenshots", vslop's default with -config). 1 done,
 * the VM's answer in msg; 0 with the reason in msg. */
static int vm_media(const VmItem *it, const char *cmd, char *msg, size_t msgn)
{
    char id[MGR_ID_MAX + 1], fname[MGR_NAME * 3];
    w2u(vm_folder_name(it), fname, sizeof fname);
    mgr_attach_id(it->vm.name[0] ? it->vm.name : fname, id, sizeof id);
    g_pipe_wait = 35000;   /* finishing a recording, opening an encoder */
    int r = ctl_pipe_ask(id, cmd, msg, msgn, msg, msgn);
    g_pipe_wait = 5000;
    if (r < 0) snprintf(msg, msgn, "The VM has no control pipe (started by an older vslop-manager?): restart it.");
    return r > 0;
}

/* Reset: through the VM's control pipe; a VM started by an older manager
 * (no pipe) through its control port, if it has one: token, then "reset" */
static int vm_reset(const VmItem *it, char *err, size_t errn)
{
    const MgrVm *vm = &it->vm;
    char id[MGR_ID_MAX + 1], fname[MGR_NAME * 3];
    w2u(vm_folder_name(it), fname, sizeof fname);
    mgr_attach_id(vm->name[0] ? vm->name : fname, id, sizeof id);
    int r = ctl_pipe_cmd(id, "reset", err, errn);
    if (r >= 0) return r;
    if (!vm->control_port) { snprintf(err, errn, "The VM has no control pipe (started by an older vslop-manager?): restart it."); return 0; }
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { snprintf(err, errn, "no socket"); return 0; }
    DWORD tmo = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)vm->control_port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    char line[300], tok[MGR_TOKEN + 2];
    int ok = connect(s, (struct sockaddr *)&a, sizeof a) == 0;
    if (!ok) snprintf(err, errn, "Cannot connect to the control port 127.0.0.1:%d.", vm->control_port);
    snprintf(tok, sizeof tok, "%s\n", vm->control_token);
    if (ok && !(ctl_send(s, tok) && ctl_line(s, line, sizeof line) && !strncmp(line, "OK", 2))) { ok = 0; snprintf(err, errn, "The control port refused the token."); }
    if (ok && !(ctl_send(s, "reset\n") && ctl_line(s, line, sizeof line) && !strncmp(line, "OK", 2))) { ok = 0; snprintf(err, errn, "Reset failed: %s", line); }
    if (ok) ctl_send(s, "quit\n");
    closesocket(s);
    return ok;
}

/* run a short command (vslop -create), its output into out. Exit code, or -1. */
static long run_capture(wchar_t *cmd, char *out, size_t outn)
{
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE rd, wr;
    out[0] = 0;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    si.hStdInput = NULL;
    PROCESS_INFORMATION pi;
    if (!spawn_with(g_vslop, cmd, CREATE_NO_WINDOW, NULL, NULL, &si, &wr, 1, &pi)) {
        snprintf(out, outn, "cannot run vslop.exe (error %lu)", GetLastError());
        CloseHandle(rd); CloseHandle(wr);
        return -1;
    }
    CloseHandle(wr);
    size_t o = 0;
    for (;;) {
        char b[512];
        DWORD n = 0;
        if (!ReadFile(rd, b, sizeof b, &n, NULL) || !n) break;
        for (DWORD i = 0; i < n && o + 1 < outn; i++) if (b[i] != '\r') out[o++] = b[i];
        out[o] = 0;
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (long)code;
}

/* ------------------------------------------------------- new VM */
typedef struct {
    char name[MGR_NAME];
    int os;
    int disk;                /* 0 new, 1 existing, 2 none */
    unsigned disk_gb;
    char disk_path[MGR_PATH], iso[MGR_PATH], ovmf[MGR_PATH];
} NewVm;

/* make the folder, the disk and vm.cfg. 1 = ok; *dirout = the folder */
static int create_vm(const NewVm *nv, wchar_t *dirout, char *err, size_t errn)
{
    char why[200];
    if (!mgr_name_ok(nv->name, why, sizeof why)) { snprintf(err, errn, "%s", why); return 0; }
    wchar_t lib[WPATH], name[MGR_NAME], dir[WPATH];
    u2w(g_set.library, lib, WPATH);
    u2w(nv->name, name, MGR_NAME);
    if (!mkdirs_w(lib)) { snprintf(err, errn, "Cannot create the library folder %s.", g_set.library); return 0; }
    join_w(dir, lib, name);
    if (dir_exists_w(dir) || file_exists_w(dir)) { snprintf(err, errn, "A VM or file named \"%s\" exists already in the library.", nv->name); return 0; }
    if (!CreateDirectoryW(dir, NULL)) { snprintf(err, errn, "Cannot create the folder (error %lu).", GetLastError()); return 0; }
    vm_dir_private(dir);   /* before the disk is made */
    MgrVm vm;
    memset(&vm, 0, sizeof vm);
    snprintf(vm.name, sizeof vm.name, "%s", nv->name);
    mgr_preset(&vm, nv->os, nv->ovmf);
    if (nv->os != MGR_OS_OTHER && !nv->ovmf[0]) vm.bios[0] = 0;
    snprintf(vm.cdrom, sizeof vm.cdrom, "%s", nv->iso);
    if (nv->iso[0]) snprintf(vm.boot, sizeof vm.boot, "dc");
    wchar_t diskp[WPATH];
    join_w(diskp, dir, L"disk.img");
    if (nv->disk == 0) {
        char d8[WPATH], mb[32];
        w2u(diskp, d8, sizeof d8);
        snprintf(mb, sizeof mb, "%u", nv->disk_gb * 1024u);
        char exe8[WPATH];
        w2u(g_vslop, exe8, sizeof exe8);
        const char *args[] = { exe8, "-create", d8, mb };
        static wchar_t cmd[8192];
        static char out[4096];
        HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
        long code = build_cmdline(args, 4, cmd, 8192) ? run_capture(cmd, out, sizeof out) : -1;
        SetCursor(old);
        if (code != 0 || !file_exists_w(diskp)) {
            snprintf(err, errn, "Creating the disk failed (vslop -create, exit code %ld):\n%s", code, out);
            DeleteFileW(diskp);
            RemoveDirectoryW(dir);
            return 0;
        }
        snprintf(vm.hda, sizeof vm.hda, "disk.img");
    } else if (nv->disk == 1) {
        snprintf(vm.hda, sizeof vm.hda, "%s", nv->disk_path);
    }
    if (!vm_save(dir, &vm, err, errn)) {
        if (nv->disk == 0) DeleteFileW(diskp);
        RemoveDirectoryW(dir);
        return 0;
    }
    wcscpy(dirout, dir);
    return 1;
}

static int browse_file(HWND owner, int id, const wchar_t *filter, int save)
{
    wchar_t f[WPATH];
    GetDlgItemTextW(owner, id, f, WPATH);
    OPENFILENAMEW o;
    memset(&o, 0, sizeof o);
    o.lStructSize = sizeof o;
    o.hwndOwner = owner;
    o.lpstrFilter = filter;
    o.lpstrFile = f;
    o.nMaxFile = WPATH;
    o.Flags = OFN_EXPLORER | OFN_HIDEREADONLY | OFN_NOCHANGEDIR | (save ? 0 : OFN_FILEMUSTEXIST);
    if (!GetOpenFileNameW(&o)) return 0;
    SetDlgItemTextW(owner, id, f);
    return 1;
}
static const char *const ovmf_help =
    "Windows 11 and Linux VMs start with UEFI firmware, OVMF.fd. Take Ubuntu's: package \"ovmf\", "
    "file /usr/share/ovmf/OVMF.fd (2 MB; the guide, docs/guide.html, says how). Put it next to "
    "vslop.exe and it is found by itself; the manager remembers where it is.";

static INT_PTR CALLBACK new_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    static NewVm *nv;
    switch (m) {
    case WM_INITDIALOG: {
        nv = (NewVm *)l;
        HWND os = GetDlgItem(d, IDC_OS);
        for (int i = 0; i < MGR_OS_N; i++) { wchar_t t[64]; u2w(mgr_os_names[i], t, 64); SendMessageW(os, CB_ADDSTRING, 0, (LPARAM)t); }
        SendMessageW(os, CB_SETCURSEL, 0, 0);
        CheckRadioButton(d, IDC_DISK_NEW, IDC_DISK_NONE, IDC_DISK_NEW);
        SetDlgItemInt(d, IDC_DISK_GB, 64, FALSE);
        set_text8(d, IDC_OVMF, g_set.ovmf);
        set_text8(d, IDC_OVMF_HELP, ovmf_help);
        SendDlgItemMessageW(d, IDC_NAME, EM_LIMITTEXT, MGR_NAME / 2, 0);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_OS:
            if (HIWORD(w) == CBN_SELCHANGE) {
                int k = (int)SendDlgItemMessageW(d, IDC_OS, CB_GETCURSEL, 0, 0);
                SetDlgItemInt(d, IDC_DISK_GB, k == MGR_OS_WIN11 ? 64 : k == MGR_OS_LINUX || k == MGR_OS_SECURE ? 32 : 2, FALSE);
            }
            return TRUE;
        case IDC_DISK_BROWSE:
            if (browse_file(d, IDC_DISK_PATH, L"Disk images (*.img;*.vdi;*.raw)\0*.img;*.vdi;*.raw\0All files\0*.*\0", 0))
                CheckRadioButton(d, IDC_DISK_NEW, IDC_DISK_NONE, IDC_DISK_OLD);
            return TRUE;
        case IDC_ISO_BROWSE: browse_file(d, IDC_ISO, L"CD/DVD images (*.iso)\0*.iso\0All files\0*.*\0", 0); return TRUE;
        case IDC_OVMF_BROWSE: browse_file(d, IDC_OVMF, L"Firmware (*.fd)\0*.fd\0All files\0*.*\0", 0); return TRUE;
        case IDOK: {
            char why[300];
            memset(nv, 0, sizeof *nv);
            get_text8(d, IDC_NAME, nv->name, sizeof nv->name);
            nv->os = (int)SendDlgItemMessageW(d, IDC_OS, CB_GETCURSEL, 0, 0);
            nv->disk = IsDlgButtonChecked(d, IDC_DISK_NEW) ? 0 : IsDlgButtonChecked(d, IDC_DISK_OLD) ? 1 : 2;
            BOOL okn;
            nv->disk_gb = GetDlgItemInt(d, IDC_DISK_GB, &okn, FALSE);
            get_text8(d, IDC_DISK_PATH, nv->disk_path, sizeof nv->disk_path);
            get_text8(d, IDC_ISO, nv->iso, sizeof nv->iso);
            get_text8(d, IDC_OVMF, nv->ovmf, sizeof nv->ovmf);
            if (!mgr_name_ok(nv->name, why, sizeof why)) { ask(d, MB_OK | MB_ICONWARNING, "%s", why); SetFocus(GetDlgItem(d, IDC_NAME)); return TRUE; }
            if (nv->disk == 0 && (!okn || nv->disk_gb < 1 || nv->disk_gb > 65536)) { ask(d, MB_OK | MB_ICONWARNING, "The disk size must be 1 to 65536 GB."); SetFocus(GetDlgItem(d, IDC_DISK_GB)); return TRUE; }
            if (nv->disk == 1 && !nv->disk_path[0]) { ask(d, MB_OK | MB_ICONWARNING, "Choose the disk file."); SetFocus(GetDlgItem(d, IDC_DISK_PATH)); return TRUE; }
            if (!mgr_value_ok(nv->disk_path) || !mgr_value_ok(nv->iso) || !mgr_value_ok(nv->ovmf)) { ask(d, MB_OK | MB_ICONWARNING, "A path holds characters vslop cannot take."); return TRUE; }
            if (nv->os != MGR_OS_OTHER) {
                wchar_t f[WPATH];
                u2w(nv->ovmf, f, WPATH);
                if (!nv->ovmf[0] || !file_exists_w(f)) {
                    if (ask(d, MB_YESNO | MB_ICONWARNING, "%s needs OVMF.fd, which was not found%s%s.\n\n%s\n\nCreate the VM anyway (choose the firmware later in Settings)?",
                            mgr_os_names[nv->os], nv->ovmf[0] ? " at " : "", nv->ovmf, ovmf_help) != IDYES) return TRUE;
                    nv->ovmf[0] = 0;
                } else if (strcmp(nv->ovmf, g_set.ovmf)) {
                    snprintf(g_set.ovmf, sizeof g_set.ovmf, "%s", nv->ovmf);
                    settings_save();
                }
            }
            EndDialog(d, IDOK);
            return TRUE;
        }
        case IDCANCEL: EndDialog(d, IDCANCEL); return TRUE;
        }
        break;
    }
    return FALSE;
}

static void do_new(void)
{
    NewVm nv;
    if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_NEW), g_main, new_proc, (LPARAM)&nv) != IDOK) return;
    wchar_t dir[WPATH];
    char err[1200];
    SetDlgItemTextW(g_main, IDC_STATUS, L"Creating the VM...");
    if (!create_vm(&nv, dir, err, sizeof err)) { ask(g_main, MB_OK | MB_ICONERROR, "%s", err); update_buttons(); return; }
    list_refresh(dir);
}

/* ------------------------------------------------------- settings */
static const int dbg_ids[] = { IDC_DBG_STAT, IDC_DBG_NET, IDC_DBG_KEYS, IDC_DBG_INTR, IDC_DBG_AHCI, IDC_DBG_XHCI };
static const char *const dbg_names[] = { "stat", "net", "keys", "intr", "ahci", "xhci" };

static void new_token(char *t, size_t n)
{
    unsigned char r[16];
    if (BCryptGenRandom(NULL, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        LARGE_INTEGER c; QueryPerformanceCounter(&c);   /* never expected; still a token */
        for (int i = 0; i < 16; i++) r[i] = (unsigned char)(c.QuadPart >> (i % 8 * 8)) ^ (unsigned char)(GetTickCount() >> i);
    }
    t[0] = 0;
    for (int i = 0; i < 16 && 2 * i + 2 < (int)n; i++) snprintf(t + 2 * i, 3, "%02x", r[i]);
}

static void new_uuid(char *u, size_t n)
{
    uint8_t r[16];
    if (BCryptGenRandom(NULL, r, sizeof r, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        for (int i = 0; i < 16; i++) r[i] = (uint8_t)(GetTickCount() * (i + 7) + rand());
    mgr_uuid_from(r, u, n);
}
static void tools_default(char *out, size_t n)
{
    wchar_t p[WPATH];
    join_w(p, g_exe_dir, L"vslop-tools.iso");
    w2u(p, out, (int)n);
}
static void settings_enable(HWND d)
{
    int uefi = SendDlgItemMessageW(d, IDC_FIRMWARE, CB_GETCURSEL, 0, 0) == 1;
    EnableWindow(GetDlgItem(d, IDC_OVMF), uefi);
    EnableWindow(GetDlgItem(d, IDC_OVMF_BROWSE), uefi);
    EnableWindow(GetDlgItem(d, IDC_TPMFILE), IsDlgButtonChecked(d, IDC_TPM));
    EnableWindow(GetDlgItem(d, IDC_TOOLSFILE), IsDlgButtonChecked(d, IDC_TOOLS));
    EnableWindow(GetDlgItem(d, IDC_TOOLS_BROWSE), IsDlgButtonChecked(d, IDC_TOOLS));
    int ctl = IsDlgButtonChecked(d, IDC_CONTROL);
    EnableWindow(GetDlgItem(d, IDC_CTL_PORT), ctl);
    EnableWindow(GetDlgItem(d, IDC_CTL_TOKEN), ctl);
    EnableWindow(GetDlgItem(d, IDC_CTL_NEW), ctl);
}

/* Settings' "Closing the window" (vslop -close): the first is the default, not written */
static const char *const close_values[4] = { "ask", "background", "shutdown", "poweroff" };
static const wchar_t *const close_labels[4] = {
    L"Ask (default)", L"Keep the VM running in the background", L"Shut down the guest (power button)", L"Turn the VM off at once" };

/* Settings' "Hard disk controller" (vslop -hd-bus): the first is the default, not written */
static const char *const hdbus_values[4] = { NULL, "ide", "ahci", "virtio" };
static const wchar_t *const hdbus_labels[4] = {
    L"Default (SATA with UEFI, else IDE)", L"IDE", L"SATA (AHCI)", L"virtio-blk (fastest; Windows: viostor first)" };

/* Settings' "On a crash" (vslop -on-crash): the first is vslop's default
 * (stop with a window or control port, else exit), not written */
static const char *const oncrash_values[3] = { NULL, "stop", "exit" };
static const wchar_t *const oncrash_labels[3] = {
    L"Default", L"Stop: keep it for inspection", L"Exit vslop" };

/* Settings' "Why?" beside "Large RAM pages" (-mem-pages large): what it
 * does, why it needs an administrator once, and the policy editor on
 * request. vslop does no elevation itself: secpol.msc asks Windows for it. */
static void mempages_help(HWND d)
{
    int r = ask(d, MB_YESNO | MB_ICONINFORMATION,
        "Large RAM pages (-mem-pages large) put the guest's memory in 2 MB pages instead of 4 KB "
        "ones. Meant for programs in the guest that jump around a lot of memory (fewer TLB misses); the gain depends on the hardware and is still being measured.\n\n"
        "It needs the Windows right \"Lock pages in memory\" (SeLockMemoryPrivilege): large-page "
        "memory is locked in RAM and cannot be paged out, so Windows keeps it for accounts an "
        "administrator allows. The VM's whole memory is taken when it starts and stays in RAM.\n\n"
        "vslop itself does not need to run as administrator. An administrator grants the right once: "
        "secpol.msc > Local Policies > User Rights Assignment > Lock pages in memory > Add User or "
        "Group: your user. Then sign out and in again. (Windows Home has no secpol.msc.)\n\n"
        "Without the right, or when Windows cannot find enough free memory in 2 MB pieces, vslop "
        "explains it at start and asks whether to continue with normal pages.\n\n"
        "Open the Local Security Policy editor (secpol.msc) now?");
    if (r != IDYES) return;
    if ((INT_PTR)ShellExecuteW(d, L"open", L"secpol.msc", NULL, NULL, SW_SHOWNORMAL) <= 32)
        ask(d, MB_OK | MB_ICONWARNING, "secpol.msc could not be opened (this Windows edition may not have it). "
            "An administrator can grant the right with ntrights or a group policy instead.");
}

static INT_PTR CALLBACK settings_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    static VmItem *it;
    switch (m) {
    case WM_INITDIALOG: {
        it = (VmItem *)l;
        MgrVm *vm = &it->vm;
        wchar_t title[MGR_NAME + 32], nm[MGR_NAME];
        u2w(vm->name[0] ? vm->name : "VM", nm, MGR_NAME);
        _snwprintf(title, MGR_NAME + 32, L"Settings: %ls", nm);
        title[MGR_NAME + 31] = 0;
        SetWindowTextW(d, title);
        if (vm->ram_mb) SetDlgItemInt(d, IDC_RAM, vm->ram_mb, FALSE);
        SetDlgItemInt(d, IDC_CPUS, vm->cpus ? (UINT)vm->cpus : 1, FALSE);
        SendDlgItemMessageW(d, IDC_FIRMWARE, CB_ADDSTRING, 0, (LPARAM)L"Built-in BIOS");
        SendDlgItemMessageW(d, IDC_FIRMWARE, CB_ADDSTRING, 0, (LPARAM)L"UEFI (OVMF.fd)");
        SendDlgItemMessageW(d, IDC_FIRMWARE, CB_SETCURSEL, vm->bios[0] ? 1 : 0, 0);
        set_text8(d, IDC_OVMF, vm->bios[0] ? vm->bios : g_set.ovmf);
        set_text8(d, IDC_HDA, vm->hda);
        set_text8(d, IDC_CDROM, vm->cdrom);
        set_text8(d, IDC_BOOT, vm->boot);
        CheckDlgButton(d, IDC_NET, vm->net[0] ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(d, IDC_NET_HOST, mgr_net_has(vm->net, "host") ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(d, IDC_NET_LAN, mgr_net_has(vm->net, "restrict=internet") ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(d, IDC_USB, vm->usb ? BST_CHECKED : BST_UNCHECKED);
        {   /* the TPM vslop gives it: "tpm =", or the default DISK.tpm (UEFI and a disk) */
            char tb[MGR_PATH];
            const char *tf = mgr_tpm_file(vm, tb, sizeof tb);
            CheckDlgButton(d, IDC_TPM, tf ? BST_CHECKED : BST_UNCHECKED);
            set_text8(d, IDC_TPMFILE, tf ? tf : "tpm.state");
        }
        CheckDlgButton(d, IDC_NESTED, vm->nested ? BST_CHECKED : BST_UNCHECKED);
        SendDlgItemMessageW(d, IDC_KBD, CB_ADDSTRING, 0, (LPARAM)L"US");
        SendDlgItemMessageW(d, IDC_KBD, CB_ADDSTRING, 0, (LPARAM)L"Finnish / Swedish");
        SendDlgItemMessageW(d, IDC_KBD, CB_SETCURSEL, strcmp(vm->kbd, "us") != 0, 0);   /* empty: vslop's default, fi */
        CheckDlgButton(d, IDC_CONTROL, vm->control_port ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemInt(d, IDC_CTL_PORT, vm->control_port ? (UINT)vm->control_port : 5555, FALSE);
        if (vm->control_token[0]) set_text8(d, IDC_CTL_TOKEN, vm->control_token);
        else { char t[40]; new_token(t, sizeof t); set_text8(d, IDC_CTL_TOKEN, t); }
        {
            static char sh[MGR_SHARES * (MGR_PATH + 2) + 1];
            sh[0] = 0;
            for (int i = 0; i < vm->nshare; i++) { strcat(sh, vm->share[i]); strcat(sh, "\r\n"); }
            set_text8(d, IDC_SHARES, sh);
        }
        for (int i = 0; i < 6; i++) {
            const char *p = vm->debug;
            size_t ln = strlen(dbg_names[i]);
            int on = 0;
            while (*p) {
                size_t k = strcspn(p, ",");
                if (k == ln && !strncmp(p, dbg_names[i], k)) on = 1;
                p += k + (p[k] == ',');
            }
            CheckDlgButton(d, dbg_ids[i], on ? BST_CHECKED : BST_UNCHECKED);
        }
        set_text8(d, IDC_EXTRA, vm->extra);
        {   /* options kept in other[]: display, SMBIOS UUID, guest tools disc, the window's X */
            const char *vga = mgr_other_get(vm, "vga"), *disp = mgr_other_get(vm, "display"), *uu = mgr_other_get(vm, "uuid");
            const char *gt = mgr_other_get(vm, "guest-tools"), *cl = mgr_other_get(vm, "close");
            for (int k = 0; k < 4; k++) SendDlgItemMessageW(d, IDC_CLOSE, CB_ADDSTRING, 0, (LPARAM)close_labels[k]);
            int ck = 0;
            for (int k = 1; k < 4; k++) if (cl && !strcmp(cl, close_values[k])) ck = k;
            SendDlgItemMessageW(d, IDC_CLOSE, CB_SETCURSEL, ck, 0);
            const char *hb = mgr_other_get(vm, "hd-bus");
            for (int k = 0; k < 4; k++) SendDlgItemMessageW(d, IDC_HDBUS, CB_ADDSTRING, 0, (LPARAM)hdbus_labels[k]);
            int hk = 0;
            for (int k = 1; k < 4; k++) if (hb && (!strcmp(hb, hdbus_values[k]) || (k == 2 && !strcmp(hb, "sata")))) hk = k;
            SendDlgItemMessageW(d, IDC_HDBUS, CB_SETCURSEL, hk, 0);
            const char *oc = mgr_other_get(vm, "on-crash");
            for (int k = 0; k < 3; k++) SendDlgItemMessageW(d, IDC_ONCRASH, CB_ADDSTRING, 0, (LPARAM)oncrash_labels[k]);
            int ok_ = 0;
            for (int k = 1; k < 3; k++) if (oc && !strcmp(oc, oncrash_values[k])) ok_ = k;
            SendDlgItemMessageW(d, IDC_ONCRASH, CB_SETCURSEL, ok_, 0);
            CheckDlgButton(d, IDC_VINPUT, mgr_other_get(vm, "virtio-input") ? BST_CHECKED : BST_UNCHECKED);
            { const char *au = mgr_other_get(vm, "audio");
              CheckDlgButton(d, IDC_AUDIO, au && strcmp(au, "off") ? BST_CHECKED : BST_UNCHECKED); }
            { const char *mp = mgr_other_get(vm, "mem-pages");   /* -mem-pages: large or auto = on */
              CheckDlgButton(d, IDC_MEMPAGES, mp && (!strcmp(mp, "large") || !strcmp(mp, "auto")) ? BST_CHECKED : BST_UNCHECKED); }
            SendDlgItemMessageW(d, IDC_VGA, CB_ADDSTRING, 0, (LPARAM)L"virtio-vga (default)");
            SendDlgItemMessageW(d, IDC_VGA, CB_ADDSTRING, 0, (LPARAM)L"Standard VGA only");
            SendDlgItemMessageW(d, IDC_VGA, CB_SETCURSEL, vga && !strcmp(vga, "std"), 0);
            CheckDlgButton(d, IDC_HEADLESS, disp && !strcmp(disp, "none") ? BST_CHECKED : BST_UNCHECKED);
            set_text8(d, IDC_UUID, uu ? uu : "");
            CheckDlgButton(d, IDC_TOOLS, gt ? BST_CHECKED : BST_UNCHECKED);
            char td[MGR_PATH];
            tools_default(td, sizeof td);
            set_text8(d, IDC_TOOLSFILE, gt && *gt ? gt : td);
        }
        settings_enable(d);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_FIRMWARE: if (HIWORD(w) == CBN_SELCHANGE) settings_enable(d); return TRUE;
        case IDC_TPM: case IDC_CONTROL: case IDC_TOOLS: settings_enable(d); return TRUE;
        case IDC_MEMPAGES_HELP: mempages_help(d); return TRUE;
        case IDC_UUID_NEW: { char u[40]; new_uuid(u, sizeof u); set_text8(d, IDC_UUID, u); return TRUE; }
        case IDC_TOOLS_BROWSE: browse_file(d, IDC_TOOLSFILE, L"CD/DVD images (*.iso)\0*.iso\0All files\0*.*\0", 0); return TRUE;
        case IDC_OVMF_BROWSE: browse_file(d, IDC_OVMF, L"Firmware (*.fd)\0*.fd\0All files\0*.*\0", 0); return TRUE;
        case IDC_HDA_BROWSE: browse_file(d, IDC_HDA, L"Disk images (*.img;*.vdi;*.raw)\0*.img;*.vdi;*.raw\0All files\0*.*\0", 0); return TRUE;
        case IDC_CD_BROWSE: browse_file(d, IDC_CDROM, L"CD/DVD images (*.iso)\0*.iso\0All files\0*.*\0", 0); return TRUE;
        case IDC_CD_EJECT: SetDlgItemTextW(d, IDC_CDROM, L""); return TRUE;
        case IDC_CTL_NEW: { char t[40]; new_token(t, sizeof t); set_text8(d, IDC_CTL_TOKEN, t); return TRUE; }
        case IDOK: {
            MgrVm v = it->vm;    /* keeps name, os, other options and the note */
            char why[300];
            BOOL ok1, ok2;
            UINT mb = GetDlgItemInt(d, IDC_RAM, &ok1, FALSE), cpus = GetDlgItemInt(d, IDC_CPUS, &ok2, FALSE);
            if (!ok1 || mb < 16 || mb > 1048576) { ask(d, MB_OK | MB_ICONWARNING, "Memory: 16 to 1048576 MB."); SetFocus(GetDlgItem(d, IDC_RAM)); return TRUE; }
            if (!ok2 || cpus < 1 || cpus > 64) { ask(d, MB_OK | MB_ICONWARNING, "CPUs: 1 to 64."); SetFocus(GetDlgItem(d, IDC_CPUS)); return TRUE; }
            v.ram_mb = mb;
            v.cpus = (int)cpus;
            if (SendDlgItemMessageW(d, IDC_FIRMWARE, CB_GETCURSEL, 0, 0) == 1) {
                get_text8(d, IDC_OVMF, v.bios, sizeof v.bios);
                if (!v.bios[0]) { ask(d, MB_OK | MB_ICONWARNING, "UEFI needs the OVMF.fd file.\n\n%s", ovmf_help); SetFocus(GetDlgItem(d, IDC_OVMF)); return TRUE; }
            } else v.bios[0] = 0;
            get_text8(d, IDC_HDA, v.hda, sizeof v.hda);
            get_text8(d, IDC_CDROM, v.cdrom, sizeof v.cdrom);
            get_text8(d, IDC_BOOT, v.boot, sizeof v.boot);
            for (const char *p = v.boot; *p; p++)
                if (!strchr("acd", *p)) { ask(d, MB_OK | MB_ICONWARNING, "Boot order: the letters a, c and d only."); SetFocus(GetDlgItem(d, IDC_BOOT)); return TRUE; }
            if (IsDlgButtonChecked(d, IDC_NET)) {
                if (!v.net[0]) snprintf(v.net, sizeof v.net, "user");
                /* vslop's -net user reaches neither this computer (without ,host) nor, with
                 * restrict=internet, the LAN: src/net/net_nohost.h */
                if (!mgr_net_set(v.net, sizeof v.net, "host", IsDlgButtonChecked(d, IDC_NET_HOST) == BST_CHECKED) ||
                    !mgr_net_set(v.net, sizeof v.net, "restrict=internet", IsDlgButtonChecked(d, IDC_NET_LAN) == BST_CHECKED)) {
                    ask(d, MB_OK | MB_ICONWARNING, "Network: the setting is too long."); return TRUE;
                }
            }
            else v.net[0] = 0;
            v.usb = IsDlgButtonChecked(d, IDC_USB) == BST_CHECKED;
            v.nested = IsDlgButtonChecked(d, IDC_NESTED) == BST_CHECKED;
            if (IsDlgButtonChecked(d, IDC_TPM)) {
                get_text8(d, IDC_TPMFILE, v.tpm, sizeof v.tpm);
                if (!v.tpm[0] || !strcmp(v.tpm, "none")) snprintf(v.tpm, sizeof v.tpm, "tpm.state");
            } else {   /* "none" where vslop would give it the default one */
                char tb[MGR_PATH];
                v.tpm[0] = 0;
                if (mgr_tpm_file(&v, tb, sizeof tb)) snprintf(v.tpm, sizeof v.tpm, "none");
            }
            snprintf(v.kbd, sizeof v.kbd, "%s", SendDlgItemMessageW(d, IDC_KBD, CB_GETCURSEL, 0, 0) == 1 ? "fi" : "us");
            if (IsDlgButtonChecked(d, IDC_CONTROL)) {
                UINT port = GetDlgItemInt(d, IDC_CTL_PORT, &ok1, FALSE);
                if (!ok1 || port < 1 || port > 65535) { ask(d, MB_OK | MB_ICONWARNING, "Control port: 1 to 65535."); SetFocus(GetDlgItem(d, IDC_CTL_PORT)); return TRUE; }
                v.control_port = (int)port;
                get_text8(d, IDC_CTL_TOKEN, v.control_token, sizeof v.control_token);
                if (strlen(v.control_token) < 8) new_token(v.control_token, sizeof v.control_token);
            } else { v.control_port = 0; v.control_token[0] = 0; }
            {
                static char sh[MGR_SHARES * (MGR_PATH + 2) * 2];
                wchar_t *wsh = (wchar_t *)malloc(sizeof sh * sizeof(wchar_t));
                GetDlgItemTextW(d, IDC_SHARES, wsh, (int)sizeof sh);
                w2u(wsh, sh, sizeof sh);
                free(wsh);
                v.nshare = 0;
                for (char *p = sh; *p; ) {
                    size_t k = strcspn(p, "\r\n");
                    char save = p[k];
                    p[k] = 0;
                    char *q = p;
                    while (*q == ' ' || *q == '\t') q++;
                    size_t ql = strlen(q);
                    while (ql && (q[ql - 1] == ' ' || q[ql - 1] == '\t')) q[--ql] = 0;
                    if (*q) {
                        char *eq = strchr(q, '=');
                        if (!eq || eq == q || !eq[1] || v.nshare >= MGR_SHARES || ql >= MGR_PATH || !mgr_value_ok(q)) {
                            ask(d, MB_OK | MB_ICONWARNING, "Shared folders: up to %d lines of TAG=FOLDER or TAG=FOLDER,ro.", MGR_SHARES);
                            SetFocus(GetDlgItem(d, IDC_SHARES));
                            return TRUE;
                        }
                        memcpy(v.share[v.nshare++], q, ql + 1);
                    }
                    p[k] = save;
                    p += k;
                    while (*p == '\r' || *p == '\n') p++;
                }
            }
            v.debug[0] = 0;
            for (int i = 0; i < 6; i++)
                if (IsDlgButtonChecked(d, dbg_ids[i])) { if (v.debug[0]) strcat(v.debug, ","); strcat(v.debug, dbg_names[i]); }
            get_text8(d, IDC_EXTRA, v.extra, sizeof v.extra);
            if (!mgr_extra_ok(v.extra, why, sizeof why)) { ask(d, MB_OK | MB_ICONWARNING, "%s", why); SetFocus(GetDlgItem(d, IDC_EXTRA)); return TRUE; }
            {
                char uu[MGR_PATH], gt[MGR_PATH];
                get_text8(d, IDC_UUID, uu, sizeof uu);
                if (uu[0] && !mgr_uuid_ok(uu)) { ask(d, MB_OK | MB_ICONWARNING, "SMBIOS UUID: xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx (hex digits), or empty."); SetFocus(GetDlgItem(d, IDC_UUID)); return TRUE; }
                get_text8(d, IDC_TOOLSFILE, gt, sizeof gt);
                if (IsDlgButtonChecked(d, IDC_TOOLS) && !gt[0]) tools_default(gt, sizeof gt);
                int std = SendDlgItemMessageW(d, IDC_VGA, CB_GETCURSEL, 0, 0) == 1;
                int close_sel = (int)SendDlgItemMessageW(d, IDC_CLOSE, CB_GETCURSEL, 0, 0);
                int hb_sel = (int)SendDlgItemMessageW(d, IDC_HDBUS, CB_GETCURSEL, 0, 0);
                int oc_sel = (int)SendDlgItemMessageW(d, IDC_ONCRASH, CB_GETCURSEL, 0, 0);
                const char *was = mgr_other_get(&v, "vga");
                if (!mgr_other_set(&v, "vga", std ? "std" : (was ? "virtio" : NULL)) ||
                    !mgr_other_set(&v, "display", IsDlgButtonChecked(d, IDC_HEADLESS) ? "none" : NULL) ||
                    !mgr_other_set(&v, "close", close_sel > 0 && close_sel < 4 ? close_values[close_sel] : NULL) ||
                    !mgr_other_set(&v, "hd-bus", hb_sel > 0 && hb_sel < 4 ? hdbus_values[hb_sel] : NULL) ||
                    !mgr_other_set(&v, "on-crash", oc_sel > 0 && oc_sel < 3 ? oncrash_values[oc_sel] : NULL) ||
                    !mgr_other_flag(&v, "virtio-input", IsDlgButtonChecked(d, IDC_VINPUT) == BST_CHECKED) ||
                    !mgr_audio_set(&v, IsDlgButtonChecked(d, IDC_AUDIO) == BST_CHECKED) ||
                    !mgr_other_set(&v, "mem-pages", IsDlgButtonChecked(d, IDC_MEMPAGES) != BST_CHECKED ? NULL :
                                   (mgr_other_get(&it->vm, "mem-pages") && !strcmp(mgr_other_get(&it->vm, "mem-pages"), "auto") ? "auto" : "large")) ||
                    !mgr_other_set(&v, "uuid", uu[0] ? uu : NULL) ||
                    !mgr_other_set(&v, "guest-tools", IsDlgButtonChecked(d, IDC_TOOLS) ? gt : NULL)) {
                    ask(d, MB_OK | MB_ICONWARNING, "Too many other options in vm.cfg.");
                    return TRUE;
                }
            }
            char err[300];
            if (!vm_save(it->dir, &v, err, sizeof err)) { ask(d, MB_OK | MB_ICONERROR, "Cannot save: %s", err); return TRUE; }
            it->vm = v;
            EndDialog(d, IDOK);
            return TRUE;
        }
        case IDCANCEL: EndDialog(d, IDCANCEL); return TRUE;
        }
        break;
    }
    return FALSE;
}

static void do_settings(void)
{
    int i = selected();
    if (i < 0 || !g_vms[i].ok) return;
    if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), g_main, settings_proc, (LPARAM)&g_vms[i]) == IDOK) {
        if (run_find(g_vms[i].dir) >= 0) ask(g_main, MB_OK | MB_ICONINFORMATION, "Saved. The VM is running: the changes take effect at its next start.");
        list_refresh(NULL);
    }
}

/* ------------------------------------------------------- log */
static HFONT g_logfont;
static unsigned long long g_logsize = ~0ULL;
static void log_reload(HWND d)
{
    wchar_t p[WPATH];
    join_w(p, g_logdir, L"console.log");
    HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        if (g_logsize != 0) SetDlgItemTextW(d, IDC_LOGTEXT, L"(no console.log yet: it is written while the VM runs)");
        g_logsize = 0;
        return;
    }
    LARGE_INTEGER sz;
    GetFileSizeEx(h, &sz);
    if ((unsigned long long)sz.QuadPart == g_logsize) { CloseHandle(h); return; }
    g_logsize = (unsigned long long)sz.QuadPart;
    long long from = sz.QuadPart > LOG_TAIL ? sz.QuadPart - LOG_TAIL : 0;
    LARGE_INTEGER off; off.QuadPart = from;
    SetFilePointerEx(h, off, NULL, FILE_BEGIN);
    char *b = (char *)malloc(LOG_TAIL + 1);
    DWORD n = 0;
    if (b) ReadFile(h, b, LOG_TAIL, &n, NULL);
    CloseHandle(h);
    if (!b) return;
    char *s = b;
    if (from) { char *nl = memchr(b, '\n', n); if (nl) { n -= (DWORD)(nl + 1 - b); s = nl + 1; } }
    /* LF -> CRLF, NUL -> space, as UTF-16 (bad UTF-8 shown as U+FFFD) */
    char *c = (char *)malloc((size_t)n * 2 + 1);
    size_t o = 0;
    for (DWORD i = 0; c && i < n; i++) {
        if (s[i] == '\r') continue;
        if (s[i] == '\n') c[o++] = '\r';
        c[o++] = s[i] ? s[i] : ' ';
    }
    if (c) {
        c[o] = 0;
        int wl = MultiByteToWideChar(CP_UTF8, 0, c, -1, NULL, 0);
        wchar_t *wt = (wchar_t *)malloc((size_t)(wl + 1) * sizeof *wt);
        if (wt) {
            MultiByteToWideChar(CP_UTF8, 0, c, -1, wt, wl);
            SetDlgItemTextW(d, IDC_LOGTEXT, wt);
            HWND e = GetDlgItem(d, IDC_LOGTEXT);
            int len = GetWindowTextLengthW(e);
            SendMessageW(e, EM_SETSEL, (WPARAM)len, (LPARAM)len);
            SendMessageW(e, EM_SCROLLCARET, 0, 0);
            free(wt);
        }
        free(c);
    }
    free(b);
}
static UINT dpi_of(HWND h)
{
    typedef UINT (WINAPI *GetDpiForWindow_t)(HWND);
    static GetDpiForWindow_t f;
    static int looked;
    if (!looked) { looked = 1; f = (GetDpiForWindow_t)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"); }
    if (f) { UINT d = f(h); if (d) return d; }
    HDC dc = GetDC(h);
    int d = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(h, dc);
    return d > 0 ? (UINT)d : 96;
}
static void log_font(HWND d)
{
    if (g_logfont) DeleteObject(g_logfont);
    g_logfont = CreateFontW(-MulDiv(9, (int)dpi_of(d), 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY,
                            FIXED_PITCH | FF_MODERN, L"Consolas");
    SendDlgItemMessageW(d, IDC_LOGTEXT, WM_SETFONT, (WPARAM)g_logfont, TRUE);
}
static void layout_log(HWND d)
{
    RECT rc, u = { 7, 7, 50, 14 };
    GetClientRect(d, &rc);
    MapDialogRect(d, &u);
    int mx = u.left, my = u.top, bw = u.right, bh = u.bottom;
    MoveWindow(GetDlgItem(d, IDCANCEL), rc.right - mx - bw, rc.bottom - my - bh, bw, bh, TRUE);
    MoveWindow(GetDlgItem(d, IDC_LOGTEXT), mx, my, rc.right - 2 * mx, rc.bottom - 3 * my - bh, TRUE);
}
static INT_PTR CALLBACK log_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    (void)l;
    switch (m) {
    case WM_INITDIALOG:
        SendDlgItemMessageW(d, IDC_LOGTEXT, EM_SETLIMITTEXT, 4 * LOG_TAIL, 0);
        log_font(d);
        layout_log(d);
        SetTimer(d, 1, 1000, NULL);
        return TRUE;
    case WM_TIMER: log_reload(d); return TRUE;
    case WM_SIZE: layout_log(d); return TRUE;
    case WM_DPICHANGED: log_font(d); return FALSE;
    case WM_COMMAND:
        if (LOWORD(w) == IDCANCEL) { DestroyWindow(d); return TRUE; }
        break;
    case WM_DESTROY:
        KillTimer(d, 1);
        g_logdlg = NULL;
        return TRUE;
    }
    return FALSE;
}
static void show_log(const wchar_t *dir)
{
    wcscpy(g_logdir, dir);
    g_logsize = ~0ULL;
    if (!g_logdlg) g_logdlg = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_LOG), g_main, log_proc, 0);
    if (!g_logdlg) return;
    const wchar_t *n = wcsrchr(dir, L'\\');
    wchar_t t[WPATH];
    _snwprintf(t, WPATH, L"Log: %ls\\console.log", n ? n + 1 : dir);
    t[WPATH - 1] = 0;
    SetWindowTextW(g_logdlg, t);
    log_reload(g_logdlg);
    if (!g_selftest) { ShowWindow(g_logdlg, SW_SHOW); SetForegroundWindow(g_logdlg); }
}

/* ------------------------------------------------------- preferences */
static int browse_folder(HWND owner, int id, const wchar_t *title)
{
    BROWSEINFOW b;
    wchar_t name[MAX_PATH];
    memset(&b, 0, sizeof b);
    b.hwndOwner = owner;
    b.pszDisplayName = name;
    b.lpszTitle = title;
    b.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE p = SHBrowseForFolderW(&b);
    if (!p) return 0;
    wchar_t path[MAX_PATH];
    int ok = SHGetPathFromIDListW(p, path);
    CoTaskMemFree(p);
    if (ok) SetDlgItemTextW(owner, id, path);
    return ok;
}
static INT_PTR CALLBACK prefs_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    (void)l;
    switch (m) {
    case WM_INITDIALOG:
        set_text8(d, IDC_LIBRARY, g_set.library);
        set_text8(d, IDC_OVMF, g_set.ovmf);
        set_text8(d, IDC_OVMF_HELP, ovmf_help);
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_LIB_BROWSE: browse_folder(d, IDC_LIBRARY, L"The folder for your VMs"); return TRUE;
        case IDC_OVMF_BROWSE: browse_file(d, IDC_OVMF, L"Firmware (*.fd)\0*.fd\0All files\0*.*\0", 0); return TRUE;
        case IDOK: {
            MgrSettings s = g_set;
            get_text8(d, IDC_LIBRARY, s.library, sizeof s.library);
            get_text8(d, IDC_OVMF, s.ovmf, sizeof s.ovmf);
            if (!s.library[0] || !mgr_value_ok(s.library) || !mgr_value_ok(s.ovmf)) { ask(d, MB_OK | MB_ICONWARNING, "Choose a library folder."); return TRUE; }
            g_set = s;
            if (!settings_save()) ask(d, MB_OK | MB_ICONWARNING, "The settings could not be saved.");
            EndDialog(d, IDOK);
            return TRUE;
        }
        case IDCANCEL: EndDialog(d, IDCANCEL); return TRUE;
        }
        break;
    }
    return FALSE;
}

/* ------------------------------------------------------- delete, import */
static int vm_delete(int idx, int disks, char *msg, size_t msgn)
{
    VmItem *it = &g_vms[idx];
    if (run_find(it->dir) >= 0) { snprintf(msg, msgn, "Stop the VM first."); return 0; }
    static const wchar_t *const mine[] = { L"vm.cfg", L"manager.cfg", L"console.log", L"console.old.log", L"running.pid", L"vm.cfg.new", L"manager.cfg.new" };
    wchar_t p[WPATH];
    for (size_t i = 0; i < sizeof mine / sizeof mine[0]; i++) { join_w(p, it->dir, mine[i]); DeleteFileW(p); }
    msg[0] = 0;
    if (disks) {
        /* the disk and TPM state, but only files inside the VM's own folder */
        char tb[MGR_PATH];
        const char *files[] = { it->vm.hda, mgr_tpm_file(&it->vm, tb, sizeof tb) };
        for (int i = 0; i < 2; i++) {
            char full[MGR_PATH];
            wchar_t w[WPATH];
            if (!files[i] || !files[i][0] || !full_path8(it->dir8, files[i], full, sizeof full) || !u2w(full, w, WPATH)) continue;
            size_t dl = wcslen(it->dir);
            if (_wcsnicmp(w, it->dir, dl) || w[dl] != L'\\' || wcschr(w + dl + 1, L'\\')) {
                size_t o = strlen(msg);
                snprintf(msg + o, msgn - o, "Kept %s: it is outside the VM's folder.\n", full);
                continue;
            }
            DeleteFileW(w);
        }
    }
    if (!RemoveDirectoryW(it->dir)) {
        size_t o = strlen(msg);
        snprintf(msg + o, msgn - o, "The folder %s still holds files (%s) and was kept.", it->dir8, disks ? "not made by the manager" : "the disk");
    }
    return 1;
}

static int import_vbox(const wchar_t *path, wchar_t *dirout, char *msg, size_t msgn)
{
    size_t n;
    char *b = read_file_w(path, VBOX_MAX_FILE, &n);
    char p8[WPATH], dir8[WPATH], err[600];
    w2u(path, p8, sizeof p8);
    if (!b) { snprintf(msg, msgn, "Cannot read %s (or larger than 4 MB).", p8); return 0; }
    mgr_dirname(p8, dir8, sizeof dir8);
    MgrVbox x;
    int ok = mgr_vbox_parse(b, n, dir8, &x, err, sizeof err);
    free(b);
    if (!ok) { snprintf(msg, msgn, "Cannot import %s:\n%s", p8, err); return 0; }
    if (x.use_vbox) snprintf(x.hda, sizeof x.hda, "%s", p8);   /* vslop opens the chain from the .vbox */
    MgrVm vm;
    mgr_vbox_to_vm(&x, g_set.ovmf, &vm);
    /* the folder name: the VM's, made valid and unused */
    char name[MGR_NAME], why[200];
    snprintf(name, sizeof name, "%s", x.name[0] ? x.name : "Imported VM");
    for (char *q = name; *q; q++) if (strchr("\\/:*?\"<>|", *q) || (unsigned char)*q < 0x20) *q = '_';
    size_t l = strlen(name);
    while (l && (name[l - 1] == '.' || name[l - 1] == ' ')) name[--l] = 0;
    if (!mgr_name_ok(name, why, sizeof why)) snprintf(name, sizeof name, "Imported VM");
    wchar_t lib[WPATH], dir[WPATH], wn[MGR_NAME];
    u2w(g_set.library, lib, WPATH);
    mkdirs_w(lib);
    char base[MGR_NAME];
    snprintf(base, sizeof base, "%.80s", name);
    for (int k = 2; ; k++) {
        u2w(name, wn, MGR_NAME);
        join_w(dir, lib, wn);
        if (!dir_exists_w(dir) && !file_exists_w(dir)) break;
        if (k > 99) { snprintf(msg, msgn, "No free folder name for %s.", base); return 0; }
        snprintf(name, sizeof name, "%s (%d)", base, k);
    }
    snprintf(vm.name, sizeof vm.name, "%s", name);
    if (!CreateDirectoryW(dir, NULL)) { snprintf(msg, msgn, "Cannot create the VM's folder (error %lu).", GetLastError()); return 0; }
    if (!vm_save(dir, &vm, err, sizeof err)) { RemoveDirectoryW(dir); snprintf(msg, msgn, "%s", err); return 0; }
    snprintf(msg, msgn, "Imported \"%s\".\n\nIts disk is used where it is:\n%s\nNever run this VM in VirtualBox and in vslop at the same time.%s%s%s",
             name, vm.hda[0] ? vm.hda : "(none)", x.efi && !g_set.ovmf[0] ? "\n\nIt uses UEFI: choose OVMF.fd in Settings." : "",
             x.warn[0] ? "\n\n" : "", x.warn);
    wcscpy(dirout, dir);
    return 1;
}

/* Screenshot (rec 0) or start/stop recording (rec 1) of the selected
 * running VM; the answer (the file's path) in the status line. */
static void do_media(int rec)
{
    int i = selected(), r = i >= 0 ? run_find(g_vms[i].dir) : -1;
    if (r < 0) return;
    char msg[1400];
    const char *cmd = !rec ? "screenshot" : g_run[r].recording ? "record stop" : "record start";
    HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
    int ok = vm_media(&g_vms[i], cmd, msg, sizeof msg);
    SetCursor(old);
    if (rec) {
        if (ok) g_run[r].recording = !g_run[r].recording;
        else if (g_run[r].recording && strstr(msg, "not recording")) g_run[r].recording = 0;   /* it ended by itself */
        else if (!g_run[r].recording && strstr(msg, "already recording")) g_run[r].recording = 1;
        list_refresh(NULL);
    }
    if (!ok) { ask(g_main, MB_OK | MB_ICONERROR, "%s", msg); return; }
    update_buttons();
    wchar_t w[1400];
    u2w(msg, w, 1400);
    SetDlgItemTextW(g_main, IDC_STATUS, w);   /* until the selection changes */
}

/* ------------------------------------------------------- main window */
static void layout_main(void)
{
    RECT rc, u = { 7, 7, 84, 14 };
    GetClientRect(g_main, &rc);
    MapDialogRect(g_main, &u);
    int m = u.left, bw = u.right, bh = u.bottom, gap = bh / 5, big = bh / 2;
    RECT st = { 0, 0, 0, 10 };
    MapDialogRect(g_main, &st);
    int sth = st.bottom;
    MoveWindow(g_list, m, m, rc.right - 3 * m - bw, rc.bottom - 3 * m - sth, TRUE);
    static const int ids[] = { IDC_NEW, IDC_IMPORT, 0, IDC_SETTINGS, IDC_SERVICE, 0, IDC_START, IDC_SHUTDOWN, IDC_STOP, IDC_RESET,
                               IDC_VIEW, IDC_SHOT, IDC_REC, 0, IDC_LOG, IDC_FOLDER, 0, IDC_DELETE, 0, IDC_PREFS };
    int y = m;
    for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++) {
        if (!ids[i]) { y += big; continue; }
        MoveWindow(GetDlgItem(g_main, ids[i]), rc.right - m - bw, y, bw, bh, TRUE);
        y += bh + gap;
    }
    MoveWindow(GetDlgItem(g_main, IDC_STATUS), m, rc.bottom - m - sth, rc.right - 3 * m - bw, sth, TRUE);
}
static void list_columns(void)
{
    static const wchar_t *const names[] = { L"Name", L"Type", L"Memory", L"CPUs", L"State" };
    static const int du[] = { 120, 62, 48, 28, 100 };
    ListView_SetExtendedListViewStyle(g_list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    for (int i = 0; i < 5; i++) {
        RECT r = { 0, 0, du[i], 0 };
        MapDialogRect(g_main, &r);
        LVCOLUMNW c;
        memset(&c, 0, sizeof c);
        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        c.fmt = i == 2 || i == 3 ? LVCFMT_RIGHT : LVCFMT_LEFT;
        c.cx = r.right;
        c.pszText = (wchar_t *)names[i];
        if (ListView_GetHeader(g_list) && Header_GetItemCount(ListView_GetHeader(g_list)) > i) ListView_SetColumn(g_list, i, &c);
        else ListView_InsertColumn(g_list, i, &c);
    }
}

static void do_start(void)
{
    int i = selected();
    char err[1200];
    if (i < 0) return;
    if (svc_query(&g_vms[i]) >= 0) {   /* a service VM: the service starts it */
        if (!svc_control(&g_vms[i], 1, err, sizeof err)) ask(g_main, MB_OK | MB_ICONERROR, "Cannot start: %s", err);
        list_refresh(NULL);
        return;
    }
    if (!vm_start(i, err, sizeof err)) { ask(g_main, MB_OK | MB_ICONERROR, "Cannot start: %s", err); list_refresh(NULL); return; }
    list_refresh(NULL);
}
static void do_delete(void)
{
    int i = selected();
    if (i < 0) return;
    char n8[MGR_NAME * 2];
    snprintf(n8, sizeof n8, "%s", g_vms[i].vm.name[0] ? g_vms[i].vm.name : g_vms[i].dir8);
    if (ask(g_main, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2, "Delete the VM \"%s\"?", n8) != IDYES) return;
    int r = ask(g_main, MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON2,
                "Also delete its disk and TPM state files?\n\nYes: delete them (only files inside the VM's folder).\nNo: keep them in %s.", g_vms[i].dir8);
    if (r == IDCANCEL) return;
    char msg[1500];
    if (!vm_delete(i, r == IDYES, msg, sizeof msg)) { ask(g_main, MB_OK | MB_ICONERROR, "%s", msg); return; }
    if (msg[0]) ask(g_main, MB_OK | MB_ICONINFORMATION, "%s", msg);
    list_refresh(NULL);
}
static void do_import(void)
{
    wchar_t f[WPATH] = L"";
    OPENFILENAMEW o;
    memset(&o, 0, sizeof o);
    o.lStructSize = sizeof o;
    o.hwndOwner = g_main;
    o.lpstrFilter = L"VirtualBox machines (*.vbox)\0*.vbox\0";
    o.lpstrFile = f;
    o.nMaxFile = WPATH;
    o.lpstrTitle = L"Import a VirtualBox machine";
    o.Flags = OFN_EXPLORER | OFN_HIDEREADONLY | OFN_NOCHANGEDIR | OFN_FILEMUSTEXIST;
    if (!GetOpenFileNameW(&o)) return;
    wchar_t dir[WPATH];
    char msg[2000];
    if (!import_vbox(f, dir, msg, sizeof msg)) { ask(g_main, MB_OK | MB_ICONERROR, "%s", msg); return; }
    list_refresh(dir);
    ask(g_main, MB_OK | MB_ICONINFORMATION, "%s", msg);
}

#include "manager_service_win.h"   /* services, Open screen, Shut down */

static INT_PTR CALLBACK main_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_INITDIALOG: {
        g_main = d;
        g_list = GetDlgItem(d, IDC_LIST);
        SetWindowTextA(d, "vslop VM manager " VSLOP_VERSION);
        HICON ic = LoadIconW(g_inst, MAKEINTRESOURCEW(IDI_APP));
        if (!ic) ic = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
        SendMessageW(d, WM_SETICON, ICON_BIG, (LPARAM)ic);
        SendMessageW(d, WM_SETICON, ICON_SMALL, (LPARAM)ic);
        list_columns();
        layout_main();
        return TRUE;
    }
    case WM_SIZE: layout_main(); return TRUE;
    case WM_DPICHANGED: {
        RECT *r = (RECT *)l;
        SetWindowPos(d, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        list_columns();
        layout_main();
        return TRUE;
    }
    case WM_GETMINMAXINFO: {
        RECT r = { 0, 0, 330, 320 };   /* every button visible */
        if (g_main) { MapDialogRect(d, &r); ((MINMAXINFO *)l)->ptMinTrackSize.x = r.right; ((MINMAXINFO *)l)->ptMinTrackSize.y = r.bottom; }
        return TRUE;
    }
    case WM_APP_EXITED: on_exited((int)w); return TRUE;
    case WM_TIMER: if (w >= 100 && w < 100 + MAX_RUN) on_stop_timeout((int)w - 100); return TRUE;
    case WM_NOTIFY: {
        NMHDR *h = (NMHDR *)l;
        if (h->idFrom == IDC_LIST) {
            if (h->code == LVN_ITEMCHANGED) update_buttons();
            else if (h->code == NM_DBLCLK && selected() >= 0) {
                if (run_find(g_vms[selected()].dir) < 0) do_start();
            } else if (h->code == LVN_KEYDOWN && ((NMLVKEYDOWN *)l)->wVKey == VK_DELETE) do_delete();
            else if (h->code == NM_RCLICK) do_settings();
        }
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDOK:          /* Enter: start the selected VM, or open the focused button */
            if (GetFocus() == g_list) { int i = selected(); if (i >= 0 && run_find(g_vms[i].dir) < 0) do_start(); }
            return TRUE;
        case IDCANCEL: return TRUE;   /* Esc does not close the manager */
        case IDC_NEW: do_new(); return TRUE;
        case IDC_SETTINGS: do_settings(); return TRUE;
        case IDC_START: do_start(); return TRUE;
        case IDC_STOP: {
            int i = selected(), r = i >= 0 ? run_find(g_vms[i].dir) : -1;
            if (r >= 0) vm_stop(r);
            else if (i >= 0 && svc_query(&g_vms[i]) == SERVICE_RUNNING) do_shutdown();   /* a service stops by shutting down */
            return TRUE;
        }
        case IDC_SHUTDOWN: do_shutdown(); return TRUE;
        case IDC_VIEW: do_view(); return TRUE;
        case IDC_SERVICE: do_service(); return TRUE;
        case IDC_RESET: {
            int i = selected();
            char err[300];
            if (i >= 0 && run_find(g_vms[i].dir) >= 0 &&
                ask(d, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2, "Reset the VM? Like pressing a PC's reset button.") == IDYES &&
                !vm_reset(&g_vms[i], err, sizeof err))
                ask(d, MB_OK | MB_ICONERROR, "%s", err);
            return TRUE;
        }
        case IDC_SHOT: do_media(0); return TRUE;
        case IDC_REC: do_media(1); return TRUE;
        case IDC_DELETE: do_delete(); return TRUE;
        case IDC_IMPORT: do_import(); return TRUE;
        case IDC_FOLDER: { int i = selected(); if (i >= 0) ShellExecuteW(d, L"open", g_vms[i].dir, NULL, NULL, SW_SHOWNORMAL); return TRUE; }
        case IDC_LOG: { int i = selected(); if (i >= 0) show_log(g_vms[i].dir); return TRUE; }
        case IDC_PREFS:
            if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_PREFS), d, prefs_proc, 0) == IDOK) { list_refresh(NULL); reattach_all(); list_refresh(NULL); }
            return TRUE;
        }
        break;
    case WM_CLOSE: {
        int n = 0;
        for (int i = 0; i < MAX_RUN; i++) n += g_run[i].used;
        if (n && ask(d, MB_OKCANCEL | MB_ICONINFORMATION, "%d VM%s still running. %s on; the manager finds %s again when it starts.",
                     n, n > 1 ? "s are" : " is", n > 1 ? "They keep running" : "It keeps running", n > 1 ? "them" : "it") != IDOK) return TRUE;
        DestroyWindow(d);
        return TRUE;
    }
    case WM_DESTROY: PostQuitMessage(0); return TRUE;
    }
    return FALSE;
}

/* ------------------------------------------------------- self-test */
#define ST(c, ...) do { g_st_checks++; if (!(c)) { g_st_fail++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

static void pump(int ms, int (*done)(void))
{
    DWORD t0 = GetTickCount();
    while ((int)(GetTickCount() - t0) < ms && !(done && done())) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        MsgWaitForMultipleObjects(0, NULL, FALSE, 50, QS_ALLINPUT);
    }
}
static DWORD g_st_pid;
static BOOL CALLBACK has_win_enum(HWND h, LPARAM l)
{
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == g_st_pid && (GetWindowLongPtrW(h, GWL_STYLE) & WS_CAPTION) == WS_CAPTION) { *(int *)l = 1; return FALSE; }
    return TRUE;
}
static int child_has_window(void) { int f = 0; EnumWindows(has_win_enum, (LPARAM)&f); return f; }
static int none_running(void) { for (int i = 0; i < MAX_RUN; i++) if (g_run[i].used) return 0; return 1; }

/* h and its children drawn into dc, each at its place relative to top
 * (WM_PRINT window by window: PrintWindow leaves out the children of a
 * hidden window under Wine) */
static void print_tree(HWND top, HWND h, HDC dc)
{
    RECT t, r;
    GetWindowRect(top, &t);
    GetWindowRect(h, &r);
    int w = r.right - r.left, ht = r.bottom - r.top;
    HDC m = CreateCompatibleDC(dc);                   /* each window at 0,0 of its own bitmap: */
    HBITMAP b = CreateCompatibleBitmap(dc, w, ht);    /* some controls clip in device units */
    HGDIOBJ o = SelectObject(m, b);
    RECT all = { 0, 0, w, ht };
    FillRect(m, &all, GetSysColorBrush(COLOR_WINDOW));
    SendMessageW(h, WM_PRINT, (WPARAM)m, PRF_NONCLIENT | PRF_CLIENT | PRF_ERASEBKGND);
    BitBlt(dc, r.left - t.left, r.top - t.top, w, ht, m, 0, 0, SRCCOPY);
    SelectObject(m, o);
    DeleteObject(b);
    DeleteDC(m);
    HWND first = GetWindow(h, GW_CHILD);
    if (!first) return;
    for (int pass = 0; pass < 2; pass++)           /* group boxes first: they are frames around others */
        for (HWND c = GetWindow(first, GW_HWNDLAST); c; c = GetWindow(c, GW_HWNDPREV)) {
            LONG_PTR st = GetWindowLongPtrW(c, GWL_STYLE);
            wchar_t cls[16];
            GetClassNameW(c, cls, 16);
            int group = !_wcsicmp(cls, L"Button") && (st & BS_TYPEMASK) == BS_GROUPBOX;
            if ((st & WS_VISIBLE) && group == !pass) print_tree(top, c, dc);
        }
}
/* a window drawn into a 24-bit BMP */
static int save_bmp(HWND h, const wchar_t *path)
{
    RECT r;
    GetWindowRect(h, &r);
    int wd = r.right - r.left, ht = r.bottom - r.top;
    HDC sdc = GetDC(NULL), mdc = CreateCompatibleDC(sdc);
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = wd;
    bi.bmiHeader.biHeight = ht;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 24;
    void *bits;
    HBITMAP bm = CreateDIBSection(mdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    HGDIOBJ old = SelectObject(mdc, bm);
    PatBlt(mdc, 0, 0, wd, ht, WHITENESS);
    print_tree(h, h, mdc);
    BOOL ok = TRUE;
    GdiFlush();
    int stride = (wd * 3 + 3) & ~3;
    BITMAPFILEHEADER fh;
    memset(&fh, 0, sizeof fh);
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof fh + sizeof bi.bmiHeader;
    fh.bfSize = fh.bfOffBits + (DWORD)(stride * ht);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    DWORD n;
    if (f != INVALID_HANDLE_VALUE) {
        WriteFile(f, &fh, sizeof fh, &n, NULL);
        WriteFile(f, &bi.bmiHeader, sizeof bi.bmiHeader, &n, NULL);
        WriteFile(f, bits, (DWORD)(stride * ht), &n, NULL);
        CloseHandle(f);
    }
    SelectObject(mdc, old);
    DeleteObject(bm);
    DeleteDC(mdc);
    ReleaseDC(NULL, sdc);
    return ok && f != INVALID_HANDLE_VALUE;
}
static int find_vm(const char *name)
{
    for (int i = 0; i < g_nvms; i++) if (!strcmp(g_vms[i].vm.name, name)) return i;
    return -1;
}
static char *read_log8(const wchar_t *dir)
{
    wchar_t p[WPATH];
    size_t n;
    join_w(p, dir, L"console.log");
    char *b = read_file_w(p, 1 << 20, &n);
    if (b) { size_t o = 0; for (size_t i = 0; i < n; i++) if (b[i] != '\r') b[o++] = b[i]; b[o] = 0; }   /* text-mode CRLF */
    return b;
}

static int selftest(const wchar_t *libarg)
{
    char err[2000];
    wchar_t lib[WPATH], p[WPATH];
    GetFullPathNameW(libarg, WPATH, lib, NULL);
    mkdirs_w(lib);
    w2u(lib, g_set.library, sizeof g_set.library);
    join_w(g_set_path, lib, L"manager-settings.cfg");
    join_w(p, lib, L"OVMF.fd");
    write_file_w(p, "fake firmware", 13);
    w2u(p, g_set.ovmf, sizeof g_set.ovmf);
    ST(settings_save(), "settings save");
    MgrSettings keep = g_set;
    memset(&g_set, 0, sizeof g_set);
    settings_load();
    ST(!strcmp(keep.library, g_set.library) && !strcmp(keep.ovmf, g_set.ovmf), "settings round trip");

    /* the main window, hidden: the same code paths as with a user */
    HWND mw = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_MAIN), NULL, main_proc, 0);
    ST(mw != NULL, "main window");
    if (!mw) return 1;
    char title[128];
    GetWindowTextA(mw, title, sizeof title);
    ST(!strcmp(title, "vslop VM manager " VSLOP_VERSION), "main window title carries the version");

    /* 1. a new Windows 11 VM with a new disk, through vslop -create */
    const char *name1 = "Test VM \xC3\xA4 \xF0\x9F\x92\xBE";
    NewVm nv;
    memset(&nv, 0, sizeof nv);
    snprintf(nv.name, sizeof nv.name, "%s", name1);
    nv.os = MGR_OS_WIN11;
    nv.disk = 0;
    nv.disk_gb = 1;
    snprintf(nv.ovmf, sizeof nv.ovmf, "%s", g_set.ovmf);
    snprintf(nv.iso, sizeof nv.iso, "C:\\iso\\Win 11 \"23H2\".iso");
    wchar_t dir1[WPATH] = L"";
    ST(create_vm(&nv, dir1, err, sizeof err), "create_vm: %s", err);
    ST(!create_vm(&nv, dir1, err, sizeof err) && strstr(err, "exists already"), "second create_vm with the same name: %s", err);
    snprintf(nv.name, sizeof nv.name, "bad:name");
    ST(!create_vm(&nv, p, err, sizeof err) && strstr(err, "cannot contain"), "bad name: %s", err);
    snprintf(nv.name, sizeof nv.name, "nul");
    ST(!create_vm(&nv, p, err, sizeof err) && strstr(err, "reserved"), "reserved name: %s", err);
    join_w(p, dir1, L"disk.img");
    ST(file_exists_w(p), "disk.img made by -create");

    /* 2. read back through the library scan */
    list_refresh(NULL);
    int i1 = find_vm(name1);
    ST(i1 >= 0 && g_vms[i1].ok, "VM in the list after a scan");
    if (i1 < 0) return 1;
    MgrVm *v = &g_vms[i1].vm;
    ST(v->ram_mb == 8192 && v->cpus == 2 && v->usb && !strcmp(v->net, "user") && !strcmp(v->tpm, "tpm.state") &&
       !strcmp(v->hda, "disk.img") && !strcmp(v->bios, g_set.ovmf) && !strcmp(v->cdrom, "C:\\iso\\Win 11 \"23H2\".iso") &&
       !strcmp(v->boot, "dc") && !strcmp(v->os, "windows11"), "Windows 11 preset read back");
    ST(!v->nested && mgr_other_get(v, "rtc") && !strcmp(mgr_other_get(v, "rtc"), "local"), "Windows 11 preset: nested off (default), rtc = local");

    /* 3. every setting through save and load */
    MgrVm want = *v;
    want.control_port = 5599;
    snprintf(want.control_token, sizeof want.control_token, "0123456789abcdef");
    want.nshare = 1;
    snprintf(want.share[0], MGR_PATH, "home=C:\\Users\\me,ro");
    snprintf(want.debug, sizeof want.debug, "stat,net");
    snprintf(want.extra, sizeof want.extra, "--echo \"x y\" --window");
    snprintf(want.kbd, sizeof want.kbd, "fi");
    snprintf(want.net, sizeof want.net, "user,host");
    want.nested = 1;
    mgr_other_set(&want, "vga", "std");
    mgr_other_set(&want, "uuid", "0123abcd-4567-89ab-cdef-0011223344ff");
    mgr_other_set(&want, "guest-tools", "C:\\tools\\vslop-tools.iso");
    ST(vm_save(g_vms[i1].dir, &want, err, sizeof err), "vm_save: %s", err);
    {   /* review S9/D24: the VM's folder is owner-only, vm.cfg inherits it.
         * Wine 6 answers the calls but keeps no access lists: there the
         * list is built in memory and read back as SDDL, and what the
         * folder holds is checked only on Windows. */
        int wine = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != NULL;
        ST(!wacl_make_private(g_vms[i1].dir, NULL, 1), "make the VM's folder private");
        PACL acl = NULL, old = NULL;
        PSECURITY_DESCRIPTOR osd = NULL;
        SECURITY_DESCRIPTOR sd;
        wchar_t *sddl = NULL;
        /* an existing list with a grant of its own and an inherited entry */
        ST(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;OICI;FA;;;S-1-5-32-547)(A;OICIID;FA;;;WD)(D;;FA;;;S-1-5-32-546)",
                                                                  SDDL_REVISION_1, &osd, NULL), "old SD");
        BOOL pr = FALSE, df = FALSE;
        GetSecurityDescriptorDacl(osd, &pr, &old, &df);
        DWORD e = wacl_build(old, "S-1-5-21-11-22-33-1001", 1, &acl);
        ST(!e && InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) && SetSecurityDescriptorDacl(&sd, TRUE, acl, FALSE) &&
           SetSecurityDescriptorControl(&sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED) &&
           ConvertSecurityDescriptorToStringSecurityDescriptorW(&sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &sddl, NULL),
           "build the owner-only list (%lu)", e);
        ST(sddl && !wcsncmp(sddl, L"D:P(D;;FA;;;", 12) && (wcsstr(sddl, L"(D;;FA;;;BG)") || wcsstr(sddl, L"(D;;FA;;;S-1-5-32-546)")) && wcschr(sddl + 12, L'(') && !wcsncmp(wcschr(sddl + 12, L'('), L"(A;OICI;GA;;;SY)", 16) && wcsstr(sddl, L";;;SY)") && wcsstr(sddl, L";;;BA)") &&
           wcsstr(sddl, L";;;S-1-5-21-11-22-33-1001)") && wcsstr(sddl, L";;;S-1-5-32-547") && !wcsstr(sddl, L";;;WD)"),
           "owner-only list: deny kept first, SYSTEM, Administrators, owner, the folder's own grant; the inherited Everyone gone: %ls",
           sddl ? sddl : L"-");
        /* built again from itself: nothing added twice */
        PACL acl2 = NULL;
        wchar_t *sddl2 = NULL;
        SECURITY_DESCRIPTOR sd2;
        ST(!wacl_build(acl, "S-1-5-21-11-22-33-1001", 1, &acl2) && InitializeSecurityDescriptor(&sd2, SECURITY_DESCRIPTOR_REVISION) &&
           SetSecurityDescriptorDacl(&sd2, TRUE, acl2, FALSE) && SetSecurityDescriptorControl(&sd2, SE_DACL_PROTECTED, SE_DACL_PROTECTED) &&
           ConvertSecurityDescriptorToStringSecurityDescriptorW(&sd2, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &sddl2, NULL) &&
           sddl && !wcscmp(sddl, sddl2), "making it private twice changes nothing: %ls", sddl2 ? sddl2 : L"-");
        if (sddl2) LocalFree(sddl2);
        if (acl2) LocalFree(acl2);
        if (sddl) LocalFree(sddl);
        if (acl) LocalFree(acl);
        LocalFree(osd);
        if (!wine) ST(wacl_is_protected(g_vms[i1].dir), "the VM's folder has its own access list");
    }
    list_refresh(NULL);
    i1 = find_vm(name1);
    ST(i1 >= 0 && !memcmp(&g_vms[i1].vm, &want, sizeof want), "all settings read back");

    /* 4. quoting against Windows' own CommandLineToArgvW */
    {
        static const char *const a[] = { "C:\\vslop\\vslop.exe", "-config", "C:\\Users\\J\xC3\xB6rg\\vslop VMs\\x\\vm.cfg", "a\"b", "end\\",
                                         "sp ace\\", "\\\\srv\\s h", "", "\\\"", "tab\tx", "\xF0\x9F\x92\xBE" };
        int n = (int)(sizeof a / sizeof a[0]);
        static wchar_t cmd[8192];
        ST(build_cmdline(a, n, cmd, 8192), "build_cmdline");
        int argc = 0;
        wchar_t **argv = CommandLineToArgvW(cmd, &argc);
        ST(argv && argc == n, "CommandLineToArgvW count %d of %d", argc, n);
        for (int i = 0; argv && i < n && i < argc; i++) {
            char back[WPATH];
            w2u(argv[i], back, sizeof back);
            ST(!strcmp(back, a[i]), "argument %d [%s] came back as [%s]", i, a[i], back);
        }
        LocalFree(argv);
    }

    /* 5. start: the child (a stand-in for vslop.exe) gets the command line,
     *    folder and environment, its output goes to console.log */
    ST(vm_start(i1, err, sizeof err), "vm_start: %s", err);
    list_refresh(NULL);
    i1 = find_vm(name1);
    ST(i1 >= 0 && run_find(g_vms[i1].dir) >= 0, "running after start");
    {
        wchar_t lt[64];
        ListView_GetItemText(g_list, i1, 4, lt, 64);
        ST(!wcscmp(lt, L"running"), "state column says running");
    }
    ST(!vm_start(i1, err, sizeof err) && strstr(err, "running already"), "no second start: %s", err);
    /* a second VM on the same disk is refused while the first runs */
    memset(&nv, 0, sizeof nv);
    snprintf(nv.name, sizeof nv.name, "Second");
    nv.os = MGR_OS_OTHER;
    nv.disk = 1;
    w2u(dir1, nv.disk_path, sizeof nv.disk_path);
    strcat(nv.disk_path, "\\DISK.img");                /* other case: same file */
    wchar_t dir2[WPATH] = L"";
    ST(create_vm(&nv, dir2, err, sizeof err), "create second: %s", err);
    list_refresh(NULL);
    int i2 = find_vm("Second");
    ST(i2 >= 0 && !vm_start(i2, err, sizeof err) && strstr(err, "in use"), "disk in use refused: %s", err);
    i1 = find_vm(name1);
    int slot = i1 >= 0 ? run_find(g_vms[i1].dir) : -1;
    ST(slot >= 0, "run slot");
    g_st_pid = slot >= 0 ? g_run[slot].pid : 0;
    pump(20000, child_has_window);                     /* let the child make its window */
    ST(i1 >= 0 && vm_reset(&g_vms[i1], err, sizeof err), "Reset through the control pipe: %s", err);
    ST(i1 >= 0 && vm_media(&g_vms[i1], "screenshot", err, sizeof err) && strstr(err, ".png"), "Screenshot through the control pipe: %s", err);
    ST(i1 >= 0 && vm_media(&g_vms[i1], "record start", err, sizeof err) && strstr(err, "recording to"), "record start: %s", err);
    ST(i1 >= 0 && vm_media(&g_vms[i1], "record stop", err, sizeof err) && strstr(err, "stopped"), "record stop: %s", err);
    ST(i1 >= 0 && !vm_media(&g_vms[i1], "record status", err, sizeof err) && strstr(err, "unknown command"), "an ERR answer: %s", err);
    if (slot >= 0) vm_stop(slot);
    pump(20000, none_running);
    ST(none_running(), "stopped after WM_CLOSE");
    char *log = read_log8(dir1);
    ST(log != NULL, "console.log exists");
    if (log) {
        char cfg8[WPATH], d8[WPATH], line[WPATH + 64];
        wchar_t cfg[WPATH];
        join_w(cfg, dir1, L"vm.cfg");
        w2u(cfg, cfg8, sizeof cfg8);
        w2u(dir1, d8, sizeof d8);
        char aid[64];
        mgr_attach_id(name1, aid, sizeof aid);
        snprintf(line, sizeof line, "arg1=-config\narg2=%s\narg3=-attach\narg4=%s\narg5=-control\narg6=pipe:%s\narg7=--echo\narg8=x y\narg9=--window\n",
                 cfg8, aid, aid);
        ST(strstr(log, line) != NULL, "arguments in console.log:\n%s\nwanted:\n%s", log, line);
        ST(strstr(log, "VSLOP_DEBUG=stat,net\n") != NULL, "VSLOP_DEBUG in the child's environment");
        snprintf(line, sizeof line, "cwd=%s\n", d8);
        ST(strstr(log, line) != NULL, "working directory: wanted %s", line);
        ST(strstr(log, "closed by WM_CLOSE") != NULL, "graceful stop");
        ST(strstr(log, "control: reset\n") != NULL, "the child got reset on its control pipe");   /* "quit" may race its exit */
        free(log);
    }
    ST(vm_start(i2 = find_vm("Second"), err, sizeof err), "second VM starts once the first stopped: %s", err);
    pump(20000, none_running);

    /* 6. import a VirtualBox machine */
    {
        wchar_t vb[WPATH], vbf[WPATH], vdi[WPATH], idir[WPATH];
        join_w(vb, lib, L"VirtualBox VMs");
        mkdirs_w(vb);
        join_w(vbf, vb, L"Ubuntu 24.vbox");
        join_w(vdi, vb, L"Ubuntu 24.vdi");
        write_file_w(vdi, "x", 1);
        static const char vx[] =
            "<?xml version=\"1.0\"?>\n<VirtualBox xmlns=\"http://www.virtualbox.org/\" version=\"1.19-windows\">\n"
            "<Machine uuid=\"{1}\" name=\"Ubuntu 24\" OSType=\"Ubuntu_64\"><MediaRegistry><HardDisks>"
            "<HardDisk uuid=\"{d}\" location=\"Ubuntu 24.vdi\" format=\"VDI\" type=\"Normal\"/></HardDisks></MediaRegistry>"
            "<Hardware><CPU count=\"2\"/><Memory RAMSize=\"4096\"/><Firmware type=\"EFI\"/>"
            "<USB><Controllers><Controller name=\"xHCI\" type=\"XHCI\"/></Controllers></USB>"
            "<Network><Adapter slot=\"0\" enabled=\"true\"><NAT/></Adapter></Network></Hardware>"
            "<StorageControllers><StorageController name=\"SATA\" type=\"AHCI\"><AttachedDevice type=\"HardDisk\" port=\"0\" device=\"0\">"
            "<Image uuid=\"{D}\"/></AttachedDevice></StorageController></StorageControllers></Machine></VirtualBox>\n";
        write_file_w(vbf, vx, sizeof vx - 1);
        ST(import_vbox(vbf, idir, err, sizeof err), "import: %s", err);
        list_refresh(NULL);
        int k = find_vm("Ubuntu 24");
        char vdi8[WPATH];
        w2u(vdi, vdi8, sizeof vdi8);
        ST(k >= 0 && g_vms[k].vm.ram_mb == 4096 && g_vms[k].vm.cpus == 2 && g_vms[k].vm.usb && !strcmp(g_vms[k].vm.net, "user") &&
           !strcmp(g_vms[k].vm.hda, vdi8) && !strcmp(g_vms[k].vm.bios, g_set.ovmf), "imported VM's settings");
        ST(import_vbox(vbf, idir, err, sizeof err), "import again: %s", err);
        list_refresh(NULL);
        ST(find_vm("Ubuntu 24 (2)") >= 0, "second import gets a new name");
        write_file_w(vbf, "<!DOCTYPE x [<!ENTITY a 'b'>]><VirtualBox/>", 44);
        ST(!import_vbox(vbf, idir, err, sizeof err) && strstr(err, "DOCTYPE"), "hostile .vbox refused: %s", err);
    }

    /* 7. delete keeps the disk unless asked */
    list_refresh(NULL);
    i2 = find_vm("Second");
    ST(i2 >= 0 && vm_delete(i2, 0, err, sizeof err), "delete Second: %s", err);
    join_w(p, dir1, L"disk.img");
    ST(file_exists_w(p), "the first VM's disk is still there (it was Second's disk too, outside its folder)");
    list_refresh(NULL);
    ST(find_vm("Second") < 0, "Second gone from the list");

    /* 8. pictures of the windows, for a look at the layout */
    list_refresh(dir1);
    SetWindowPos(mw, NULL, 0, 0, 900, 560, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
    layout_main();
    join_w(p, lib, L"window.bmp");
    ST(save_bmp(mw, p), "main window picture");
    i1 = find_vm(name1);
    HWND sd = i1 >= 0 ? CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), mw, settings_proc, (LPARAM)&g_vms[i1]) : NULL;
    if (sd) ST(SendDlgItemMessageW(sd, IDC_FIRMWARE, CB_GETCURSEL, 0, 0) == 1 && SendDlgItemMessageW(sd, IDC_KBD, CB_GETCURSEL, 0, 0) == 1 &&
               IsDlgButtonChecked(sd, IDC_DBG_STAT) && IsDlgButtonChecked(sd, IDC_DBG_NET) && !IsDlgButtonChecked(sd, IDC_DBG_KEYS) &&
               IsDlgButtonChecked(sd, IDC_CONTROL) && GetDlgItemInt(sd, IDC_CTL_PORT, NULL, FALSE) == 5599 &&
               IsDlgButtonChecked(sd, IDC_NET) && IsDlgButtonChecked(sd, IDC_NET_HOST) && !IsDlgButtonChecked(sd, IDC_NET_LAN),
               "settings dialog shows the settings");
    if (sd) {
        char u[64], t[MGR_PATH];
        get_text8(sd, IDC_UUID, u, sizeof u);
        get_text8(sd, IDC_TOOLSFILE, t, sizeof t);
        ST(SendDlgItemMessageW(sd, IDC_VGA, CB_GETCURSEL, 0, 0) == 1 && !IsDlgButtonChecked(sd, IDC_HEADLESS) &&
           !strcmp(u, "0123abcd-4567-89ab-cdef-0011223344ff") && IsDlgButtonChecked(sd, IDC_TOOLS) && !strcmp(t, "C:\\tools\\vslop-tools.iso"),
           "settings dialog shows display, UUID, guest tools (%s, %s)", u, t);
        ST(SendDlgItemMessageW(sd, IDC_CLOSE, CB_GETCURSEL, 0, 0) == 0 && SendDlgItemMessageW(sd, IDC_CLOSE, CB_GETCOUNT, 0, 0) == 4,
           "settings dialog: closing the window = ask");
        ST(SendDlgItemMessageW(sd, IDC_HDBUS, CB_GETCURSEL, 0, 0) == 0 && SendDlgItemMessageW(sd, IDC_HDBUS, CB_GETCOUNT, 0, 0) == 4,
           "settings dialog: hard disk controller = default");
        ST(SendDlgItemMessageW(sd, IDC_ONCRASH, CB_GETCURSEL, 0, 0) == 0 && SendDlgItemMessageW(sd, IDC_ONCRASH, CB_GETCOUNT, 0, 0) == 3 &&
           !IsDlgButtonChecked(sd, IDC_VINPUT) && !IsDlgButtonChecked(sd, IDC_AUDIO), "settings dialog: on a crash = default, no virtio-input, no sound");
        ST(IsDlgButtonChecked(sd, IDC_NESTED) && IsDlgButtonChecked(sd, IDC_TPM), "settings dialog: nested virtualization (saved on above) and the TPM on");
        SendDlgItemMessageW(sd, IDC_ONCRASH, CB_SETCURSEL, 2, 0);
        CheckDlgButton(sd, IDC_VINPUT, BST_CHECKED);
        CheckDlgButton(sd, IDC_AUDIO, BST_CHECKED);
        /* change them through the dialog: headless on, a new UUID, no guest tools, virtio, close to the background */
        CheckDlgButton(sd, IDC_HEADLESS, BST_CHECKED);
        SendDlgItemMessageW(sd, IDC_CLOSE, CB_SETCURSEL, 1, 0);
        SendDlgItemMessageW(sd, IDC_HDBUS, CB_SETCURSEL, 3, 0);
        SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDC_UUID_NEW, BN_CLICKED), 0);
        CheckDlgButton(sd, IDC_TOOLS, BST_UNCHECKED);
        SendDlgItemMessageW(sd, IDC_VGA, CB_SETCURSEL, 0, 0);
        get_text8(sd, IDC_UUID, u, sizeof u);
        ST(mgr_uuid_ok(u) && strcmp(u, "0123abcd-4567-89ab-cdef-0011223344ff"), "Generate made a new UUID: %s", u);
        join_w(p, lib, L"settings.bmp"); ST(save_bmp(sd, p), "settings picture");
        SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
        list_refresh(dir1);
        i1 = find_vm(name1);
        const MgrVm *sv = i1 >= 0 ? &g_vms[i1].vm : NULL;
        ST(sv && !strcmp(mgr_other_get(sv, "display"), "none") && !strcmp(mgr_other_get(sv, "uuid"), u) &&
           !mgr_other_get(sv, "guest-tools") && !strcmp(mgr_other_get(sv, "vga"), "virtio") && sv->nested && !strcmp(sv->kbd, "fi"),
           "settings saved: display none, the new UUID, no guest tools, vga virtio, the rest kept");
        ST(sv && mgr_other_get(sv, "close") && !strcmp(mgr_other_get(sv, "close"), "background"), "settings saved: close = background");
        ST(sv && mgr_other_get(sv, "hd-bus") && !strcmp(mgr_other_get(sv, "hd-bus"), "virtio"), "settings saved: hd-bus = virtio");
        ST(sv && mgr_other_get(sv, "on-crash") && !strcmp(mgr_other_get(sv, "on-crash"), "exit"), "settings saved: on-crash = exit");
        {
            static char cb[CFG_MAX_FILE];
            char e2[200];
            ST(sv && mgr_other_get(sv, "virtio-input") && !*mgr_other_get(sv, "virtio-input") && mgr_vm_write(sv, cb, sizeof cb, e2, sizeof e2) &&
               strstr(cb, "\nvirtio-input\n") && strstr(cb, "\non-crash = exit\n"), "settings saved: virtio-input as a flag in vm.cfg");
            ST(sv && mgr_other_get(sv, "audio") && !*mgr_other_get(sv, "audio") && strstr(cb, "\naudio\n"), "settings saved: sound as a flag in vm.cfg");
            ST(sv && strstr(cb, "\nnested = on\n") && strstr(cb, "\nrtc = local\n"), "settings saved: nested = on, rtc = local kept");
        }
        sd = NULL;
    }
    if (sd) DestroyWindow(sd);

    /* 9. Install as service: the elevated step's plan (--dry-run; nothing is installed under Wine) */
    {
        wchar_t dry[WPATH];
        join_w(dry, lib, L"service-plan.txt");
        ST(svc_helper_install(dir1, "S-1-5-21-11-22-33-1001", dry) == 0, "service plan");
        size_t n;
        char *t = read_file_w(dry, 1 << 20, &n);
        char sn[64], ovmf_line[MGR_PATH + 40];
        mgr_service_name(name1, sn, sizeof sn);
        snprintf(ovmf_line, sizeof ovmf_line, "grant: read file %s\n", g_set.ovmf);
        ST(t && strstr(t, sn) && strstr(t, "-service ") && strstr(t, "-display none -attach ") && strstr(t, "-attach-owner S-1-5-21-11-22-33-1001") &&
           strstr(t, "-service-timeout 120") && strstr(t, "grant: modify folder ") && strstr(t, ovmf_line) && strstr(t, "vslop.exe\n") == NULL,
           "service plan contents:\n%s", t ? t : "(none)");
        if (t) { say("service plan:\n%s", t); free(t); }
        ST(svc_helper_install(dir1, "S-1-5-18)(A;;GA;;;WD", dry) == 2, "a SID with SDDL in it is refused");
        /* write access in Windows' own folder is refused */
        i1 = find_vm(name1);
        MgrVm bad = g_vms[i1].vm;
        wchar_t wd[MAX_PATH];
        GetWindowsDirectoryW(wd, MAX_PATH);
        char wd8[MAX_PATH * 3];
        w2u(wd, wd8, sizeof wd8);
        snprintf(bad.hda, sizeof bad.hda, "%s\\System32\\evil.img", wd8);
        ST(vm_save(dir1, &bad, err, sizeof err), "save bad");
        ST(svc_helper_install(dir1, "S-1-5-21-11-22-33-1001", dry) == 3, "write access in the Windows folder refused");
        snprintf(bad.hda, sizeof bad.hda, "D:\\");
        ST(vm_save(dir1, &bad, err, sizeof err) && svc_helper_install(dir1, "S-1-5-21-11-22-33-1001", dry) == 3, "write access to a whole drive refused");
        ST(vm_save(dir1, &g_vms[i1].vm, err, sizeof err), "restore");
        /* removal takes back what service.grants lists */
        join_w(p, dir1, L"service.grants");
        write_file_w(p, "WD C:\\lib\\x\nRF C:\\fw\\OVMF.fd\nbogus line\n", 40);
        ST(svc_helper_remove(dir1, dry) == 0, "removal plan");
        t = read_file_w(dry, 1 << 20, &n);
        ST(t && strstr(t, "revoke: WD C:\\lib\\x\n") && strstr(t, "revoke: RF C:\\fw\\OVMF.fd\n") && !strstr(t, "bogus"), "removal plan: %s", t ? t : "");
        free(t);
        list_refresh(dir1);
        i1 = find_vm(name1);
        ST(i1 >= 0 && svc_query(&g_vms[i1]) < 0, "no service for the VM");
    }
    NewVm nv2;
    HWND nd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NEW), mw, new_proc, (LPARAM)&nv2);
    if (nd) { join_w(p, lib, L"new.bmp"); ST(save_bmp(nd, p), "new VM picture"); DestroyWindow(nd); }
    show_log(dir1);
    if (g_logdlg) { SetWindowPos(g_logdlg, NULL, 0, 0, 700, 300, SWP_NOZORDER | SWP_NOMOVE); join_w(p, lib, L"log.bmp"); ST(save_bmp(g_logdlg, p), "log picture"); }
    DestroyWindow(mw);

    if (g_st_fail) { printf("selftest: FAIL %d of %d checks\n", g_st_fail, g_st_checks); return 1; }
    printf("selftest: PASS %d checks\n", g_st_checks);
    return 0;
}

/* ------------------------------------------------------- main */
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show)
{
    (void)prev; (void)cmdline;
    g_inst = inst;
    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    GetModuleFileNameW(NULL, g_exe_dir, WPATH);
    wchar_t *s = wcsrchr(g_exe_dir, L'\\');
    if (s) *s = 0;
    join_w(g_vslop, g_exe_dir, L"vslop.exe");

    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    const wchar_t *st_lib = NULL, *svc_dir = NULL, *dry = NULL;
    int svc_op = 0;
    char svc_sid[200] = "";
    for (int i = 1; argv && i < argc; i++) {
        if (!wcscmp(argv[i], L"--selftest") && i + 1 < argc) st_lib = argv[++i];
        else if (!wcscmp(argv[i], L"--service-install") && i + 2 < argc) { svc_op = 1; svc_dir = argv[++i]; w2u(argv[++i], svc_sid, sizeof svc_sid); }
        else if (!wcscmp(argv[i], L"--service-remove") && i + 1 < argc) { svc_op = 2; svc_dir = argv[++i]; }
        else if (!wcscmp(argv[i], L"--dry-run") && i + 1 < argc) dry = argv[++i];
        else if (!wcscmp(argv[i], L"--vslop") && i + 1 < argc) GetFullPathNameW(argv[++i], WPATH, g_vslop, NULL);
        else if (!wcscmp(argv[i], L"--library") && i + 1 < argc) { wchar_t f[WPATH]; GetFullPathNameW(argv[++i], WPATH, f, NULL); w2u(f, g_set.library, sizeof g_set.library); }
    }
    if (svc_op) {   /* the elevated step of Install as service / Remove service (manager_service_win.h) */
        if (dry && AttachConsole(ATTACH_PARENT_PROCESS)) { freopen("CONOUT$", "w", stdout); freopen("CONOUT$", "w", stderr); }
        g_selftest = dry != NULL;   /* a dry run asks nothing */
        return svc_op == 1 ? svc_helper_install(svc_dir, svc_sid, dry) : svc_helper_remove(svc_dir, dry);
    }
    if (st_lib) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) { freopen("CONOUT$", "w", stdout); freopen("CONOUT$", "w", stderr); }
        g_selftest = 1;
        int r = selftest(st_lib);
        fflush(stdout);
        return r;
    }

    wchar_t appdata[MAX_PATH], d[WPATH];
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, appdata))) {
        join_w(d, appdata, L"vslop");
        join_w(g_set_path, d, L"manager.cfg");
    } else join_w(g_set_path, g_exe_dir, L"vslop-manager.cfg");
    char lib_arg[MGR_PATH];
    snprintf(lib_arg, sizeof lib_arg, "%s", g_set.library);
    settings_load();
    if (lib_arg[0]) snprintf(g_set.library, sizeof g_set.library, "%s", lib_arg);

    HWND mw = CreateDialogParamW(inst, MAKEINTRESOURCEW(IDD_MAIN), NULL, main_proc, 0);
    if (!mw) { MessageBoxW(NULL, L"Cannot create the main window.", L"vslop VM manager", MB_ICONERROR); return 1; }
    scan_library();
    reattach_all();
    list_refresh(NULL);
    ShowWindow(mw, show);
    SetFocus(g_list);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (g_logdlg && IsDialogMessageW(g_logdlg, &msg)) continue;
        if (IsDialogMessageW(mw, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
