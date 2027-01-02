/* SPDX-License-Identifier: GPL-3.0-or-later */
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
#include <iphlpapi.h>   /* types only: GetExtendedTcpTable is looked up at run time */
#include <windows.h>
#include <tlhelp32.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include "manager_import.h"   /* manager_core.h, and Import command line */
#include "manager_engine.h"   /* the engines: -engine hcs from the manager (0.7.0) */
#include "manager_mem.h"      /* mem-max, and the running VM's memory */
#include "usbipd_win.h"        /* usbipd state: host USB devices (manager_usb.h) */
#include "host/win_acl.h"   /* owner-only VM folders (review S9, D24) */
#include "host/win_resident.h"   /* the program stays in memory; crash.log */
#include "manager_res.h"
#include "version.h"
#include "disk/linked_clones.h"   /* a VM's linked clones: Delete... refused while they exist */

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
#pragma comment(lib, "winhttp.lib")
#endif

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif
#define WPATH 2048
#define WM_APP_EXITED (WM_APP + 1)
#define WM_APP_REREAD (WM_APP + 42)  /* the library is read again, from the message loop */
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
    int paused;                   /* paused (0.5): the manager's Pause, or `stat` said so at the last look */
    char ip[160];                 /* the guest's addresses from its agent (mgr_agent_ips()), "" if unknown */
    DWORD ip_tick;                /* when they were asked for */
    char clock[120];              /* "not set: REASON" when its agent could not set the guest's clock (mgr_agent_clock()) */
    char agent[200];              /* the guest tools' state (mgr_agent_state()), "" = not known */
    DWORD started;                /* GetTickCount() at the start: "not connected" only after a while */
    int elevated;                 /* started through an elevation prompt (a GPU partition): no window messages, the pipe only */
} Run;

static int svc_query(const VmItem *it);              /* manager_service_win.h */
static const wchar_t *svc_state_text(int st);
static int svc_control(const VmItem *it, int start, char *err, size_t errn);

static HINSTANCE g_inst;
static HWND g_main, g_list, g_logdlg;
static MgrSettings g_set;
static wchar_t g_set_path[WPATH], g_exe_dir[WPATH], g_vslop[WPATH];
/* the bundled UEFI firmware next to the manager: the split pair
 * OVMF_CODE.fd + OVMF_VARS.fd, and optionally OVMF_VARS_4M.ms.fd for Secure
 * Boot. Empty when not there; an incomplete pair is not used. Used by New VM
 * only - Settings and the VirtualBox import keep g_set.ovmf (legacy OVMF.fd
 * or a firmware the user chose). */
static char g_fw_code[MGR_PATH], g_fw_vars[MGR_PATH], g_fw_vars_ms[MGR_PATH];
static int g_ovmf_saved;               /* g_set.ovmf came from a saved choice, not the automatic legacy fallback */
static char g_ovmf_shown[MGR_PATH];    /* the firmware the Preferences dialog showed at init (may be the automatic fallback) */
static wchar_t g_st_fw_dir[WPATH];     /* --selftest: redirect firmware discovery here (under the scratch library) */
static int g_st_block_mgrcfg;          /* --selftest: plant manager.cfg.new as a directory, so the real second write in vm_save fails */
static wchar_t g_st_usbipd[WPATH];    /* --selftest: the stand-in usbipd.exe (tests/test_usbipd_stub.c) */
static wchar_t g_vslop_check[WPATH];   /* the vslop.exe that checks an imported command line: g_vslop (--vslop-check in the self-test) */
static VmItem *g_vms;
static int g_nvms;
static Run g_run[MAX_RUN];
static wchar_t g_logdir[WPATH];
static int g_selftest;
static int g_st_fail, g_st_checks;
static wchar_t g_st_save_hook[WPATH];  /* --selftest: when set, create_vm makes saving vm.cfg fail after the rename, and first creates this file (to block a rollback move) */
static int g_st_block_mgrcfg;          /* --selftest: plant manager.cfg.new as a directory, so the real second write in vm_save fails */
static int g_st_cand_cap;              /* --selftest: override the child-scan candidate cap to force a partial scan */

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
static char g_st_last_ask[2048];   /* --selftest: the last message */
static int g_st_tpm_warned;        /* --selftest: ticking TPM encryption showed the recovery-key warning */
static int ask(HWND owner, UINT flags, const char *fmt, ...)
{
    char b[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (g_selftest) {
        say("message: %s", b);
        snprintf(g_st_last_ask, sizeof g_st_last_ask, "%s", b);
        UINT t = flags & 0xF;
        if (t == MB_YESNO || t == MB_YESNOCANCEL) return (flags & MB_DEFBUTTON2) ? IDNO : IDYES;
        if (t == MB_OKCANCEL) return (flags & MB_DEFBUTTON2) ? IDCANCEL : IDOK;
        return IDOK;
    }
    static wchar_t w[2048];
    u2w(b, w, 2048);
    return MessageBoxW(owner, w, L"VirtualSlop VM Manager", flags);
}
static char g_st_said[300];   /* --selftest: the last note, for the watchdog */
static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_st_said, sizeof g_st_said, fmt, ap);
    va_end(ap);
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
/* Any length: text that does not fit the stack buffer (release notes, logs)
 * is converted into one of its own size; MultiByteToWideChar converts
 * nothing at all when its buffer is too small. */
static void set_text8(HWND dlg, int id, const char *s)
{
    wchar_t w[WPATH];
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n > WPATH) {
        wchar_t *big = malloc((size_t)n * sizeof *big);
        if (big && MultiByteToWideChar(CP_UTF8, 0, s, -1, big, n)) {
            SetDlgItemTextW(dlg, id, big);
            free(big);
            return;
        }
        free(big);
    }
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
    /* a new file, as host_save_file() makes its own (AUD-13): an old one,
     * or a link a VM's folder came with, goes and is never written through */
    DeleteFileW(tmp);
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE | WRITE_DAC, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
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
static void fw_discover(void);
static void fw_default_ovmf(void);
static void settings_load(void)
{
    size_t n;
    char *b = read_file_w(g_set_path, CFG_MAX_FILE, &n);
    if (b) {
        char err[300];
        MgrSettings s;
        memset(&s, 0, sizeof s);   /* the file is the source of truth: an absent key is not a saved choice */
        if (mgr_settings_parse(b, n, &s, err, sizeof err)) g_set = s;
        free(b);
    } else {
        memset(&g_set, 0, sizeof g_set);
    }
    if (!g_set.library[0]) {
        wchar_t prof[MAX_PATH], lib[WPATH];
        if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_PROFILE, NULL, 0, prof))) {
            join_w(lib, prof, L"vslop VMs");
            w2u(lib, g_set.library, sizeof g_set.library);
        }
    }
    fw_discover();
    int had_ovmf = g_set.ovmf[0] != 0;   /* a saved choice, vs the automatic legacy fallback below */
    fw_default_ovmf();
    g_ovmf_saved = had_ovmf;
}
/* find the bundled firmware next to the manager (--selftest: in g_st_fw_dir):
 * the split pair and the optional Microsoft-keys template */
static void fw_discover(void)
{
    wchar_t f[WPATH];
    const wchar_t *base = g_st_fw_dir[0] ? g_st_fw_dir : g_exe_dir;
    g_fw_code[0] = g_fw_vars[0] = g_fw_vars_ms[0] = 0;
    if (!w2u(base, mgr_fw_dir, sizeof mgr_fw_dir)) mgr_fw_dir[0] = 0;   /* vm.cfg's bundled:NAME (core/fw_bundled.h) */
    join_w(f, base, L"OVMF_CODE.fd");
    if (file_exists_w(f)) w2u(f, g_fw_code, sizeof g_fw_code);
    join_w(f, base, L"OVMF_VARS.fd");
    if (file_exists_w(f)) w2u(f, g_fw_vars, sizeof g_fw_vars);
    join_w(f, base, L"OVMF_VARS_4M.ms.fd");
    if (file_exists_w(f)) w2u(f, g_fw_vars_ms, sizeof g_fw_vars_ms);
}
/* the default firmware in Settings when the user has none chosen: legacy
 * OVMF.fd next to the manager. The split pair is New VM's business only and
 * never lands in g_set.ovmf, so Settings and imports are unaffected. */
static void fw_default_ovmf(void)
{
    if (g_set.ovmf[0]) return;
    wchar_t f[WPATH];
    join_w(f, g_st_fw_dir[0] ? g_st_fw_dir : g_exe_dir, L"OVMF.fd");
    if (file_exists_w(f)) w2u(f, g_set.ovmf, sizeof g_set.ovmf);
}
/* the file exists right now (discovery caches paths; files can disappear while
 * the manager or the New dialog is open) */
static int fw_file(const char *p)
{
    wchar_t w[WPATH];
    return p[0] && u2w(p, w, WPATH) && file_exists_w(w);
}
/* a one-image firmware with its own variable store (OVMF.fd), checked in
 * the file itself: vslop can make a VM's private store from it
 * (`bios-vars` without `bios-vars-from`, dev_fw.c) */
static int fw_one_image(const char *p)
{
    wchar_t w[WPATH];
    unsigned char hdr[64];
    DWORD got = 0;
    LARGE_INTEGER sz;
    char rp[MGR_PATH];
    if (fw_bundled_of(p) && mgr_fw_in(rp, sizeof rp, p)) p = rp;   /* bundled:NAME: the file next to the manager */
    if (!p[0] || !u2w(p, w, WPATH)) return 0;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ok = GetFileSizeEx(h, &sz) && ReadFile(h, hdr, sizeof hdr, &got, NULL) && got == sizeof hdr;
    CloseHandle(h);
    uint32_t n = ok ? fw_store_len(hdr, sizeof hdr, (unsigned long long)sz.QuadPart) : 0;
    return n && n < (unsigned long long)sz.QuadPart;
}
/* the split pair is in use for this firmware file and complete right now
 * (its VARS template matches it and both files exist) */
static int fw_split_active(const char *bios)
{
    return fw_file(g_fw_code) && fw_file(g_fw_vars) && bios[0] && mgr_same_path(bios, g_fw_code);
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
static void lbl_load(VmItem *it);   /* manager_labels_win.h: labels.cfg */
static int lbl_save(const wchar_t *dir, const MgrVm *vm, char *err, size_t errn);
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
    lbl_load(it);   /* after vm.cfg: mgr_vm_parse() clears it */
    return it->ok;
}
/* A VM's folder holds vm.cfg (a control token, paths), the TPM state,
 * the disk and console.log: SYSTEM, Administrators and this user only,
 * whatever the library folder allows (review S9, D24; win_acl.h). Done
 * when the folder is made, at the first scan of each folder in a manager
 * run (a folder from an older manager, or one copied into the library:
 * audit AUD-07) and before each start (vm_start(): wacl_vm_dir_secure()).
 * What it holds inherits that; a service's or the VM's own grants set on
 * the folder itself stay, anyone else's go. 0 = done or already so; else a Win32 error. */
static DWORD vm_dir_private(const wchar_t *dir)
{
    return wacl_is_private(dir, NULL) ? 0 : wacl_make_private(dir, NULL, 1);
}
/* The folders the library scan has made private in this run (hashes of
 * their lower-case paths): once each, so a big library scans no slower
 * after the first look. 1 = dir is new (and now recorded). */
static unsigned long long *g_acl_seen;
static int g_acl_nseen, g_acl_cap;
static DWORD g_st_acl_err;   /* the self-test: act as if making a folder private failed with this */
static unsigned long long path_hash(const wchar_t *p)
{
    unsigned long long h = 1469598103934665603ULL;
    for (; *p; p++) h = (h ^ (unsigned long long)towlower(*p)) * 1099511628211ULL;
    return h;
}
static int acl_first_look(const wchar_t *dir, int record)
{
    unsigned long long h = path_hash(dir);
    for (int i = 0; i < g_acl_nseen; i++) if (g_acl_seen[i] == h) return 0;
    if (!record) return 1;
    if (g_acl_nseen == g_acl_cap) {
        int cap = g_acl_cap ? g_acl_cap * 2 : 64;
        unsigned long long *n = (unsigned long long *)realloc(g_acl_seen, (size_t)cap * sizeof *n);
        if (!n) return 1;   /* not recorded: done again next time */
        g_acl_seen = n;
        g_acl_cap = cap;
    }
    g_acl_seen[g_acl_nseen++] = h;
    return 1;
}
/* vm.cfg, manager.cfg and labels.cfg of the VM in dir. Every path inside
 * the folder is written relative to it (mgr_vm_relative()), so the folder
 * can be moved or copied to another drive whole. */
static int vm_save(const wchar_t *dir, const MgrVm *vm, char *err, size_t errn)
{
    static char b[CFG_MAX_FILE];
    static MgrVm rel;
    char dir8[WPATH];
    wchar_t p[WPATH];
    rel = *vm;
    if (w2u(dir, dir8, sizeof dir8)) mgr_vm_relative(&rel, dir8);
    if (!mgr_vm_write(&rel, b, sizeof b, err, errn)) return 0;
    vm_dir_private(dir);   /* before vm.cfg is written; a file system without access lists (FAT) cannot */
    join_w(p, dir, L"vm.cfg");
    if (!write_file_w(p, b, strlen(b))) { snprintf(err, errn, "cannot write vm.cfg (error %lu)", GetLastError()); return 0; }
    if (!mgr_vmside_write(vm, b, sizeof b)) { snprintf(err, errn, "manager.cfg: a value is too long"); return 0; }
    join_w(p, dir, L"manager.cfg");
    if (!write_file_w(p, b, strlen(b))) { snprintf(err, errn, "cannot write manager.cfg (error %lu)", GetLastError()); return 0; }
    return lbl_save(dir, vm, err, errn);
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
        if (acl_first_look(dir, 1)) vm_dir_private(dir);   /* best effort (FAT has no lists); before vm.cfg is read */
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
static int lbl_vm_of(int row);   /* manager_labels_win.h: a row's VM */
static int selected(void)
{
    return lbl_vm_of(ListView_GetNextItem(g_list, -1, LVNI_SELECTED));
}
static int browse_file(HWND owner, int id, const wchar_t *filter, int save);
#include "manager_ui_win.h"   /* icons, toolbar, details pane, the settings pages */
#include "manager_labels_win.h"   /* groups and tags: labels.cfg, the list's order and filter */
#include "manager_update.h"   /* the update check, Preferences > Updates */
static void guest_ip_poll(int force);
/* what VM i's engine greys (manager_engine.h); everything on for a VM
 * whose vm.cfg cannot be read */
static void vm_engine_ui(int i, MgrEngineUi *u)
{
    EngineCfg c = { ENGINE_NATIVE, GPU_NONE, GUEST_OS_WINDOWS };
    if (i >= 0 && g_vms[i].ok) mgr_vm_engine_cfg(&g_vms[i].vm, &c);
    mgr_engine_ui(&c, u);
}
/* the VM's folder has snapshots.cfg: snapshots or a saved state */
static int vm_has_snaps(const wchar_t *dir)
{
    wchar_t p[WPATH];
    join_w(p, dir, L"snapshots.cfg");
    return file_exists_w(p);
}
static void update_buttons(void)
{
    int i = selected();
    int run = i >= 0 && run_find(g_vms[i].dir) >= 0;
    int ok = i >= 0 && g_vms[i].ok;
    int svc = i >= 0 ? svc_query(&g_vms[i]) : -1, svc_run = svc >= 0 && svc != SERVICE_STOPPED;
    ui_tb_enable(IDC_SETTINGS, ok);
    ui_tb_enable(IDC_START, ok && !run && !svc_run);
    ui_tb_enable(IDC_STOP, run || svc == SERVICE_RUNNING);
    ui_tb_enable(IDC_SHUTDOWN, run || svc == SERVICE_RUNNING);
    MgrEngineUi eu;
    vm_engine_ui(i, &eu);
    ui_tb_enable(IDC_VIEW, (run || svc_run) && eu.on[MUI_VIEW]);
    guest_ip_poll(0);
    ui_tb_enable(IDC_SERVICE, ok && !run && !svc_run);
    ui_tb_text(IDC_SERVICE, svc >= 0 ? L"Remove service" : L"Service");
    ui_tb_enable(IDC_RESET, run && eu.on[MUI_RESET]);   /* through the control pipe the manager gives every VM */
    ui_tb_enable(IDC_SHOT, run && eu.on[MUI_SHOT]);
    ui_tb_enable(IDC_REC, run && eu.on[MUI_RECORD]);
    {   /* Pause turns into Resume for a paused VM (0.5) */
        int rr = i >= 0 ? run_find(g_vms[i].dir) : -1;
        int pz = rr >= 0 && g_run[rr].paused;
        ui_tb_enable(IDC_PAUSE, rr >= 0 && !g_run[rr].stopping);
        ui_tb_text(IDC_PAUSE, pz ? L"Resume" : L"Pause");
        ui_tb_image(IDC_PAUSE, pz ? IC_START : IC_PAUSE);
    }
    {
        int rr = i >= 0 ? run_find(g_vms[i].dir) : -1;
        int rec = rr >= 0 && g_run[rr].recording;
        ui_tb_text(IDC_REC, rec ? L"Stop recording" : L"Record");
        ui_tb_image(IDC_REC, rec ? IC_RECSTOP : IC_REC);
    }
    ui_tb_enable(IDC_DELETE, i >= 0 && !run && svc < 0);
    ui_tb_enable(IDC_FOLDER, i >= 0);
    ui_tb_enable(IDC_CAPTS, ok);
    /* the window says why its actions are off while the VM runs; an
     * engine without snapshots greys it, unless the VM has some to delete */
    ui_tb_enable(IDC_SNAPS, ok && (eu.on[MUI_SNAPSHOTS] || vm_has_snaps(g_vms[i].dir)));
    ui_tb_enable(IDC_LOG, i >= 0);
    ui_details_update();
    wchar_t st[600] = L"";
    if (i >= 0 && !g_vms[i].ok) { u2w(g_vms[i].err, st, 600); }
    else if (i >= 0) {
        wchar_t hd[400];
        u2w(g_vms[i].vm.hda[0] ? g_vms[i].vm.hda : "(no disk)", hd, 400);
        if (eu.on[MUI_SNAPSHOTS] && eu.on[MUI_RESET]) _snwprintf(st, 600, L"%ls", g_vms[i].dir);
        else _snwprintf(st, 600, L"%ls  |  engine %hs: no snapshots or save state (%hs)%hs%hs%hs%hs", g_vms[i].dir,
                        engine_desc(mgr_vm_engine(&g_vms[i].vm)), eu.why[MUI_SNAPSHOTS] ? eu.why[MUI_SNAPSHOTS] : "",
                        eu.on[MUI_RESET] ? "" : "; no reset: ", eu.on[MUI_RESET] ? "" : eu.why[MUI_RESET],
                        eu.on[MUI_SHOT] ? "" : "; screenshot: ", eu.on[MUI_SHOT] ? "" : eu.why[MUI_SHOT]);
        (void)hd;
        st[599] = 0;
    } else {
        wchar_t lib[WPATH];
        u2w(g_set.library, lib, WPATH);
        wchar_t fw[MGR_GROUP_MAX + 40];
        lbl_filter_text(fw, MGR_GROUP_MAX + 40);
        _snwprintf(st, 600, L"Library: %ls  (%d VMs)%ls", lib, g_nvms, fw);
        st[599] = 0;
    }
    SetDlgItemTextW(g_main, IDC_STATUS, st);
}
static void reattach_all(void);
/* save state (0.4): the VM folder's snapshots.cfg says its next start
 * resumes (mgr_snap_saved(): a file, read bounded, only looked at) */
static int vo_saved_dir(const wchar_t *dir)
{
    wchar_t p[WPATH];
    size_t n = 0;
    join_w(p, dir, L"snapshots.cfg");
    char *b = read_file_w(p, 512 * 1024, &n);
    int s = b && mgr_snap_saved(b, n);
    free(b);
    return s;
}
/* The state column's dot, from its text: green running, grey stopped,
 * amber in between (and paused, saved), red error */
static int state_dot(const wchar_t *state)
{
    if (!wcsncmp(state, L"running", 7)) return IC_DOT_RUN;   /* also "running, recording" */
    if (!wcsncmp(state, L"stopped", 7)) return IC_DOT_STOP;  /* also "stopped (exit code N)" */
    return !wcsncmp(state, L"error", 5) ? IC_DOT_ERR : IC_DOT_BUSY;
}
/* The row's state: text and dot always together */
static void row_state(int row, const wchar_t *state)
{
    LVITEMW lv;
    memset(&lv, 0, sizeof lv);
    lv.mask = LVIF_TEXT | LVIF_IMAGE;
    lv.iItem = row;
    lv.iSubItem = LCOL_STATE;
    lv.pszText = (wchar_t *)state;
    lv.iImage = UI_LIST_IMG(state_dot(state));
    SendMessageW(g_list, LVM_SETITEMW, 0, (LPARAM)&lv);
}
/* Row i's state column, from what is known of the VM */
static void list_state(int i)
{
    const VmItem *it = &g_vms[i];
    wchar_t state[64];
    int r = run_find(it->dir);
    if (!it->ok) wcscpy(state, L"error in vm.cfg");
    else if (r >= 0) wcscpy(state, g_run[r].stopping ? L"stopping" : g_run[r].paused ? L"paused" :
                                   g_run[r].recording ? L"running, recording" : L"running");
    else { int sv = svc_query(it); wcscpy(state, sv >= 0 ? svc_state_text(sv) : vo_saved_dir(it->dir) ? L"saved" : L"stopped"); }
    int row = lbl_row_of(i);
    if (row >= 0) row_state(row, state);   /* else not shown (the filter) */
}
static unsigned g_list_reads;   /* --selftest: how often */
static void list_refresh(const wchar_t *keep)
{
    g_list_reads++;
    wchar_t sel[WPATH] = L"";
    int s = selected();
    if (keep) wcscpy(sel, keep);
    else if (s >= 0) wcscpy(sel, g_vms[s].dir);
    scan_library();
    reattach_all();   /* VMs started outside the manager (vslop start NAME) since the last look */
    ListView_DeleteAllItems(g_list);
    lbl_filter_fill();
    int pick = -1, first = -1;
    for (int i = 0; i < g_nvms; i++) {
        VmItem *it = &g_vms[i];
        if (!lbl_shown(it)) continue;
        wchar_t name[MGR_NAME], os[64], mem[32], cpus[16];
        if (it->vm.name[0]) u2w(it->vm.name, name, MGR_NAME);
        else wcsncpy(name, vm_folder_name(it), MGR_NAME - 1), name[MGR_NAME - 1] = 0;
        int k = mgr_os_index(it->vm.os);
        u2w(it->vm.os[0] ? mgr_os_names[k] : "", os, 64);
        if (it->vm.ram_mb) _snwprintf(mem, 32, L"%u MB", it->vm.ram_mb); else wcscpy(mem, L"default");
        _snwprintf(cpus, 16, L"%d", it->vm.cpus ? it->vm.cpus : 1);
        LVITEMW lv;
        memset(&lv, 0, sizeof lv);
        lv.mask = LVIF_TEXT | LVIF_IMAGE | LVIF_PARAM;
        lv.iItem = ListView_GetItemCount(g_list);
        lv.pszText = name;
        lv.lParam = i;   /* the row's VM (lbl_vm_of) */
        lv.iImage = UI_LIST_IMG(ui_os_icon(it));
        int row = ListView_InsertItem(g_list, &lv);
        lbl_row_text(row, it);
        ListView_SetItemText(g_list, row, 2, os);
        ListView_SetItemText(g_list, row, 3, mem);
        ListView_SetItemText(g_list, row, 4, cpus);
        list_state(i);
        if (sel[0] && !_wcsicmp(sel, it->dir)) pick = i;
        if (first < 0) first = i;
    }
    lbl_sort();
    lbl_group_column();
    if (pick < 0) pick = lbl_vm_of(0) >= 0 ? lbl_vm_of(0) : first;
    if (pick >= 0) {
        int row = lbl_row_of(pick);
        ListView_SetItemState(g_list, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(g_list, row, FALSE);
    }
    update_buttons();
}
static void set_state_text(const wchar_t *dir, const wchar_t *text)
{
    for (int i = 0; i < g_nvms; i++)
        if (!_wcsicmp(g_vms[i].dir, dir) && lbl_row_of(i) >= 0) row_state(lbl_row_of(i), text);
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
        r->started = GetTickCount();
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
        int elev = 0;
        if (!h && got == 2 && (h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid))) elev = 1;   /* started elevated */
        FILETIME c, e, k, u;
        if (h && GetProcessTimes(h, &c, &e, &k, &u) && (((unsigned long long)c.dwHighDateTime << 32) | c.dwLowDateTime) == t &&
            WaitForSingleObject(h, 0) == WAIT_TIMEOUT) {
            char disk[MGR_PATH] = "";
            full_path8(it->dir8, it->vm.hda, disk, sizeof disk);
            int slot = run_add(it->dir, h, pid, disk);
            if (slot >= 0) { g_run[slot].elevated = elev; continue; }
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

static int user_sid(char *out, size_t n);   /* manager_service_win.h */
/* the full paths of the disks a VM writes: the boot disk and its
 * read-write "disk" lines (CDs and ro disks may be shared) */
static int vm_disk_files(const VmItem *it, char out[][MGR_PATH])
{
    int n = 0;
    if (it->vm.hda[0] && full_path8(it->dir8, it->vm.hda, out[n], MGR_PATH)) n++;
    for (int i = 0; i < it->vm.ndisk; i++)
        if (!it->vm.disk[i].cdrom && !it->vm.disk[i].ro && full_path8(it->dir8, it->vm.disk[i].file, out[n], MGR_PATH)) n++;
    return n;
}
static char g_usb_notes[1024];   /* vm_start(): the usb-device entries left out, and why */
static char g_path_notes[2048];  /* vm_start(): paths repaired after the VM's folder moved (vm_repair_paths()) */
/* mgr_vm_repair()'s host check (ctx: the VM's folder, UTF-8): full is
 * there as a file (dir 0) or folder (dir 1); inside the VM's folder, no
 * part of it below the folder is a link, junction or other reparse point
 * (a moved VM's files are found only inside its own folder) */
static int vm_path_there(void *ctx, const char *full, int dir)
{
    const char *vmdir = (const char *)ctx;
    char rel[MGR_PATH], part[MGR_PATH];
    wchar_t w[WPATH];
    if (!u2w(full, w, WPATH)) return 0;
    DWORD a = GetFileAttributesW(w);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) != !dir) return 0;
    if (!mgr_path_rel(vmdir, full, rel, sizeof rel)) return 1;
    for (size_t k = 0; ; k++) {
        if (rel[k] && rel[k] != '/') continue;
        char c = rel[k];
        rel[k] = 0;
        int ok = mgr_join(vmdir, rel, part, sizeof part) && u2w(part, w, WPATH);
        rel[k] = c;
        a = ok ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
        if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_REPARSE_POINT)) return 0;
        if (!c) return 1;
    }
}
/* A VM folder moved or copied (to another drive): vm.cfg's absolute paths
 * into its old place are missing, the files are in the folder. Each found
 * there is named relative to it, the old firmware of an older vslop's
 * folder becomes the bundled one (mgr_vm_repair()); vm.cfg is saved, the
 * old one kept as vm.cfg.bak, and g_path_notes says what changed. 1 = done
 * or nothing to do; 0 with err when the new vm.cfg cannot be written. */
static int vm_repair_paths(VmItem *it, char *err, size_t errn)
{
    static MgrVm fixed;
    static char note[1600];
    g_path_notes[0] = 0;
    fixed = it->vm;
    if (mgr_vm_repair(&fixed, it->dir8, vm_path_there, it->dir8, note, sizeof note) <= 0) return 1;
    wchar_t p[WPATH], bak[WPATH];
    size_t n;
    join_w(p, it->dir, L"vm.cfg");
    join_w(bak, it->dir, L"vm.cfg.bak");
    char *b = read_file_w(p, CFG_MAX_FILE, &n);
    int kept = b && write_file_w(bak, b, n);
    free(b);
    if (!kept) { snprintf(err, errn, "Its files have moved with its folder (%s), but vm.cfg.bak cannot be written to keep the old vm.cfg.", note); return 0; }
    if (!vm_save(it->dir, &fixed, err, errn)) return 0;
    if (!vm_load(it)) { snprintf(err, errn, "%s", it->err); return 0; }
    snprintf(g_path_notes, sizeof g_path_notes, "The VM's folder has moved: vm.cfg now names its files relative to the folder "
             "(%s). The old vm.cfg is kept as vm.cfg.bak.", note);
    return 1;
}
/* What mgr_run_args() gets besides the VM, for vm_start() and the command
 * line shown (manager_cmdline_win.h): vslop.exe, vm.cfg's full path, the
 * folder's name. exe8 and cfg8 WPATH bytes, fname MGR_NAME * 3. */
static void vm_run_strings(const VmItem *it, char *exe8, char *cfg8, char *fname)
{
    wchar_t cfg[WPATH];
    join_w(cfg, it->dir, L"vm.cfg");
    w2u(g_vslop, exe8, WPATH);
    w2u(cfg, cfg8, WPATH);
    w2u(vm_folder_name(it), fname, MGR_NAME * 3);
}
/* manager_hcs_win.h: the HCS engine's start */
static int hcs_prepare_start(VmItem *it, char *err, size_t errn);
static int hcs_runas(HWND owner, const wchar_t *exe, const wchar_t *params, const wchar_t *dir, int show, HANDLE *proc, DWORD *e);
static void hcs_runas_why(DWORD e, const char *what, char *err, size_t errn);
static int mgr_is_admin(void);
static void mgr_hcs_rights(int *admin, int *hvadmin);
static int hcs_rights_explain(HWND owner);
/* Before a start: a guest tools disc of another build than the one next
 * to the manager (core/hcs_doc.h hcs_tools_disc(); an older disc's agent
 * may lack the HCS engine's Hyper-V socket). Asked, never changed
 * silently: Yes puts the bundled disc in its place (vm.cfg saved), No
 * starts as it is and is not asked again for this VM until the manager
 * restarts, Cancel does not start. 0 = do not start. */
static int mgr_iso_rd(void *ctx, uint64_t off, void *buf, size_t n)
{
    OVERLAPPED o;
    memset(&o, 0, sizeof o);
    o.Offset = (DWORD)off;
    o.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    return n <= 0x7FFFFFFF && ReadFile((HANDLE)ctx, buf, (DWORD)n, &got, &o) && got == n;
}
static HANDLE mgr_iso_open(const char *path8, uint64_t *size)
{
    wchar_t w[WPATH];
    *size = 0;
    if (!u2w(path8, w, WPATH)) return INVALID_HANDLE_VALUE;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER s;
    if (h != INVALID_HANDLE_VALUE && !GetFileSizeEx(h, &s)) { CloseHandle(h); return INVALID_HANDLE_VALUE; }
    if (h != INVALID_HANDLE_VALUE) *size = (uint64_t)s.QuadPart;
    return h;
}
static int tools_disc_other(const char *dir8, const char *file, const char *bundled)
{
    char full[MGR_PATH];
    if (!file || !*file || !full_path8(dir8, file, full, sizeof full) || !_stricmp(full, bundled)) return 0;
    uint64_t as, bs;
    HANDLE a = mgr_iso_open(full, &as);
    if (a == INVALID_HANDLE_VALUE) return 0;
    HANDLE b = mgr_iso_open(bundled, &bs);
    int r = hcs_tools_disc(mgr_iso_rd, a, as, b != INVALID_HANDLE_VALUE ? mgr_iso_rd : NULL, b, bs);
    CloseHandle(a);
    if (b != INVALID_HANDLE_VALUE) CloseHandle(b);
    return r == HCS_TOOLS_OTHER && bs;   /* without a bundled disc there is nothing to offer */
}
static wchar_t g_tools_declined[16][WPATH];
static void tools_default(char *out, size_t n);
static int tools_disc_offer(VmItem *it)
{
    for (int i = 0; i < 16; i++) if (!_wcsicmp(g_tools_declined[i], it->dir)) return 1;
    MgrVm *vm = &it->vm;
    char bundled[MGR_PATH];
    tools_default(bundled, sizeof bundled);
    const char *gt = mgr_other_get(vm, "guest-tools");
    int slot = -2;   /* -1 the CD line, -3 guest-tools, else a disk line */
    const char *file = NULL;
    if (tools_disc_other(it->dir8, vm->cdrom, bundled)) slot = -1, file = vm->cdrom;
    else if (gt && *gt && tools_disc_other(it->dir8, gt, bundled)) slot = -3, file = gt;
    else
        for (int i = 0; i < vm->ndisk; i++)
            if (vm->disk[i].cdrom && tools_disc_other(it->dir8, vm->disk[i].file, bundled)) { slot = i, file = vm->disk[i].file; break; }
    if (slot == -2) return 1;
    char shown[MGR_PATH];
    snprintf(shown, sizeof shown, "%s", file);
    int a = ask(g_main, MB_YESNOCANCEL | MB_ICONQUESTION,
                "This VM's CD %s is a VirtualSlop guest tools disc of another version than this vslop's. Guest tools installed from it "
                "may be old: their agent may not connect on the Hyper-V (HCS) engine, and features of this version are missing.\n\n"
                "Use the guest tools disc that came with this vslop instead?\n%s\n\n"
                "Yes: put this vslop's disc in its place (the VM's settings are saved).  No: start with the disc as it is.  Cancel: do not start.",
                shown, bundled);
    if (a == IDCANCEL) return 0;
    if (a == IDNO) {
        for (int i = 0; i < 16; i++) if (!g_tools_declined[i][0]) { wcscpy(g_tools_declined[i], it->dir); break; }
        return 1;
    }
    if (slot == -1) vm->cdrom[0] = 0;
    else if (slot >= 0) {
        memmove(&vm->disk[slot], &vm->disk[slot + 1], (size_t)(vm->ndisk - slot - 1) * sizeof vm->disk[0]);
        vm->ndisk--;
    }
    char err[300] = "too many settings";
    if (!mgr_other_set(vm, "guest-tools", bundled) || !vm_save(it->dir, vm, err, sizeof err)) {
        ask(g_main, MB_OK | MB_ICONWARNING, "The VM's settings could not be saved (%s): it starts with the disc as it was.", err);
        vm_load(it);
    }
    return 1;
}

static int vm_start(int idx, char *err, size_t errn)
{
    VmItem *it = &g_vms[idx];
    if (run_find(it->dir) >= 0) { snprintf(err, errn, "It is running already."); return 0; }
    {   /* AUD-07: no other user may have read the token or written the settings vslop is about to run with */
        char why[600];
        if (!wacl_vm_dir_secure(it->dir, g_st_acl_err, why, sizeof why)) { snprintf(err, errn, "%s.", why); err[0] = (char)toupper((unsigned char)err[0]); return 0; }
    }
    if (!vm_load(it)) { snprintf(err, errn, "%s", it->err); return 0; }
    if (!vm_repair_paths(it, err, errn)) return 0;
    MgrVm *vm = &it->vm;
    if (!vm->hda[0] && !vm->cdrom[0] && !vm->bios[0]) {
        for (int i = 0; i < vm->nother; i++) if (!strcmp(vm->other[i].key, "fda") || !strcmp(vm->other[i].key, "kernel")) goto has_boot;
        snprintf(err, errn, "This VM has no disk, CD or firmware to start from: choose them in Settings.");
        return 0;
    }
has_boot:;
    if (!tools_disc_offer(it)) { err[0] = 0; return 0; }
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
    {   /* the extra disks ("disk =" lines) too: against every disk of the running VMs */
        static char mine[1 + MGR_DISKS][MGR_PATH], theirs[1 + MGR_DISKS][MGR_PATH];
        int nm = vm_disk_files(it, mine);
        for (int r = 0; r < MAX_RUN; r++) {
            if (!g_run[r].used) continue;
            for (int j = 0; j < g_nvms; j++) {
                if (_wcsicmp(g_vms[j].dir, g_run[r].dir)) continue;
                int nt = vm_disk_files(&g_vms[j], theirs);
                const char *tp[1 + MGR_DISKS];
                for (int k = 0; k < nt; k++) tp[k] = theirs[k];
                for (int k = 0; k < nm; k++)
                    if (mgr_disk_in_use(mine[k], tp, nt) >= 0) {
                        char od[WPATH];
                        w2u(g_run[r].dir, od, sizeof od);
                        snprintf(err, errn, "The disk %s is in use by the running VM in %s. Two VMs on one disk would corrupt it.", mine[k], od);
                        return 0;
                    }
            }
        }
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
    /* the HCS engine: its disk converted first if due; a GPU partition is
     * the one thing that starts vslop.exe elevated (manager_engine.h) */
    int elevated = 0, for_rights = 0;
    if (mgr_vm_engine(vm) == ENGINE_HCS) {
        static wchar_t keep[WPATH];
        wcscpy(keep, it->dir);
        if (!hcs_prepare_start(it, err, errn)) return 0;
        /* the conversion's window ran the message loop: the folder watcher
         * may have refreshed the list (g_vms moved), so the VM is found again */
        int j = -1;
        for (int k = 0; k < g_nvms && j < 0; k++) if (!_wcsicmp(g_vms[k].dir, keep)) j = k;
        if (j < 0) { snprintf(err, errn, "The VM's folder is gone from the list."); return 0; }
        it = &g_vms[j];
        if (!vm_load(it)) { snprintf(err, errn, "%s", it->err); return 0; }
        vm = &it->vm;
        uint8_t rnd[3];   /* the network adapter's MAC: made once, kept in vm.cfg */
        if (BCryptGenRandom(NULL, rnd, sizeof rnd, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0 && mgr_hcs_mac_ensure(vm, rnd) &&
            !vm_save(it->dir, vm, err, errn))
            return 0;
        int admin, hvadmin;
        mgr_hcs_rights(&admin, &hvadmin);
        elevated = mgr_run_elevated(vm, admin, hvadmin);
        for_rights = elevated && mgr_vm_gpu(vm) != GPU_PARTITION;
        if (for_rights && !hcs_rights_explain(g_main)) {
            snprintf(err, errn, "The VM was not started: you chose Cancel. Windows asks for permission at each HCS start until you are "
                     "in \"Hyper-V Administrators\".");
            return 0;
        }
    }
    /* the command line */
    static char store[MGR_RUN_ARGS][MGR_PATH];
    const char *args[MGR_RUN_ARGS];
    char exe8[WPATH], cfg8[WPATH], fname[MGR_NAME * 3];
    vm_run_strings(it, exe8, cfg8, fname);
    char why[300];
    if (vm->extra[0] && !mgr_extra_ok(vm->extra, why, sizeof why)) { snprintf(err, errn, "%s", why); return 0; }
    g_usb_notes[0] = 0;
    usbipd_resolve(vm, g_usb_notes, sizeof g_usb_notes);   /* usb-device lines: their bus IDs now */
    int na = mgr_run_args(vm, fname, exe8, cfg8, args, store, MGR_RUN_ARGS);
    if (na < 0) { snprintf(err, errn, "Extra options: too many, or one is too long."); return 0; }
    static wchar_t cmd[32768];
    if (!build_cmdline(args, na, cmd, 32768)) { snprintf(err, errn, "The command line is too long."); return 0; }
    if (elevated) {   /* one elevation prompt; its handles cannot be passed on, so vslop writes console.log itself */
        static wchar_t params[32768];
        static char logp8[MGR_PATH];
        const char *eargs[MGR_RUN_ARGS + 6];
        HANDLE ph = NULL;
        DWORD e = 0;
        wchar_t logp[WPATH], oldp[WPATH];
        int ne = 0;
        snprintf(logp8, sizeof logp8, "%s\\console.log", it->dir8);
        eargs[ne++] = "-console-log";   /* first on the line (vslop.c main()) */
        eargs[ne++] = logp8;
        if (vm->debug[0]) {   /* VSLOP_DEBUG does not pass through an elevation */
            eargs[ne++] = "-console-debug";
            eargs[ne++] = vm->debug;
        }
        /* whose VM it is: the prompt may be answered with another
         * administrator's account, and what that run makes private (state
         * files, the signing key) must stay open to this user. Open only:
         * Windows ties the signing key itself to the account that made it,
         * so with another one's key the VM starts with a warning and signs
         * no modules */
        static char osid[200];
        if (!user_sid(osid, sizeof osid)) { snprintf(err, errn, "Cannot read this user's SID for the start as administrator."); return 0; }
        eargs[ne++] = "-attach-owner";
        eargs[ne++] = osid;
        for (int i = 1; i < na; i++) eargs[ne++] = args[i];
        if (!build_cmdline(eargs, ne, params, 32768)) { snprintf(err, errn, "The command line is too long."); return 0; }
        join_w(logp, it->dir, L"console.log");
        join_w(oldp, it->dir, L"console.old.log");
        MoveFileExW(logp, oldp, MOVEFILE_REPLACE_EXISTING);
        char note[300];
        snprintf(note, sizeof note, "vslop-manager: vslop.exe was started as administrator (%s); its messages follow.\r\n",
                 for_rights ? "you are not in \"Hyper-V Administrators\" yet" : "a GPU partition needs it");
        write_file_w(logp, note, strlen(note));
        if (!hcs_runas(g_main, g_vslop, params, it->dir, SW_SHOWNORMAL, &ph, &e)) {
            hcs_runas_why(e, for_rights ? "the VM was not started (until you are in \"Hyper-V Administrators\", an HCS VM needs "
                                          "administrator rights at each start)"
                                        : "the VM was not started (a GPU partition needs administrator rights at each start; "
                                          "with GPU: none in Settings > Engine it starts without the prompt)", err, errn);
            return 0;
        }
        int slot = run_add(it->dir, ph, GetProcessId(ph), disk);
        if (slot < 0) { snprintf(err, errn, "Too many VMs running in this manager."); return 1; }
        g_run[slot].elevated = 1;
        pidfile_write(it->dir, ph, GetProcessId(ph));
        return 1;
    }

    /* console.log (the last one kept as console.old.log), stdin from NUL */
    wchar_t logp[WPATH], oldp[WPATH];
    join_w(logp, it->dir, L"console.log");
    join_w(oldp, it->dir, L"console.old.log");
    MoveFileExW(logp, oldp, MOVEFILE_REPLACE_EXISTING);
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE log = CreateFileW(logp, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (log == INVALID_HANDLE_VALUE) { snprintf(err, errn, "Cannot create console.log in the VM's folder (error %lu).", GetLastError()); return 0; }
    if (g_usb_notes[0]) {   /* why a USB device was left out, at the top of the run's log */
        char line[sizeof g_usb_notes + 64];
        DWORD wr;
        int w = snprintf(line, sizeof line, "vslop-manager: %s", g_usb_notes);
        if (w > 0) WriteFile(log, line, (DWORD)strlen(line), &wr, NULL);
    }
    if (g_path_notes[0]) {   /* the paths repaired after a move */
        char line[sizeof g_path_notes + 64];
        DWORD wr;
        int w = snprintf(line, sizeof line, "vslop-manager: %s\r\n", g_path_notes);
        if (w > 0) WriteFile(log, line, (DWORD)strlen(line), &wr, NULL);
    }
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
/* the control pipe's id of the VM running in slot (as vm_start() gave it) */
static int run_ctl_id(int slot, char *id, size_t idn)
{
    for (int j = 0; j < g_nvms; j++) {
        if (_wcsicmp(g_vms[j].dir, g_run[slot].dir)) continue;
        char fname[MGR_NAME * 3];
        w2u(vm_folder_name(&g_vms[j]), fname, sizeof fname);
        mgr_attach_id(g_vms[j].vm.name[0] ? g_vms[j].vm.name : fname, id, idn);
        return 1;
    }
    return 0;
}
static int ctl_pipe_cmd(const char *id, const char *cmd, char *err, size_t errn);
static int ctl_pipe_ask(const char *id, const char *cmd, char *reply, size_t replyn, char *err, size_t errn);
#ifdef _MSC_VER
static __declspec(thread) DWORD g_pipe_wait = 5000;   /* ms an answer may take (longer for "record") */
#else
static __thread DWORD g_pipe_wait = 5000;
#endif
static void vm_stop(int slot)
{
    Run *r = &g_run[slot];
    if (r->elevated) {   /* an elevated vslop's window takes no messages from here: its control pipe switches it off */
        char id[MGR_ID_MAX + 1], e[300] = "";
        if (run_ctl_id(slot, id, sizeof id) && ctl_pipe_cmd(id, "poweroff", e, sizeof e) > 0) {
            r->stopping = 1;
            set_state_text(r->dir, L"stopping");
            r->wait_s = STOP_WAIT_MS / 1000;
            SetTimer(g_main, 100 + slot, STOP_WAIT_MS, NULL);
        } else ask(g_main, MB_OK | MB_ICONWARNING, "The VM runs as administrator and did not take the power-off request%s%s. Close its window instead.",
                   e[0] ? ": " : "", e);
        return;
    }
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
    if (g_run[slot].elevated) {   /* this manager cannot end an elevated process */
        char id[MGR_ID_MAX + 1], st[1400] = "", e[300];
        g_pipe_wait = 800;
        int got = run_ctl_id(slot, id, sizeof id) && ctl_pipe_ask(id, "stat", st, sizeof st, e, sizeof e) > 0;
        g_pipe_wait = 5000;
        int k = got ? mgr_hcs_stop_state(st) : MGR_STOP_RUNNING;
        if (k == MGR_STOP_CLEANING) {   /* off: vslop still cleans up; looked at again later */
            set_state_text(g_run[slot].dir, L"off, cleaning up");
            g_run[slot].wait_s += STOP_WAIT_MS / 1000;
            SetTimer(g_main, 100 + slot, STOP_WAIT_MS, NULL);
            return;
        }
        if (k == MGR_STOP_FAILED) {
            ask(g_main, MB_OK | MB_ICONWARNING, "Hyper-V refused to switch the VM off (console.log says why). It still runs: shut it down from "
                "inside the guest, or close its window.");
            g_run[slot].stopping = 0;
            set_state_text(g_run[slot].dir, L"running (switching off failed)");
            return;
        }
        ask(g_main, MB_OK | MB_ICONWARNING, "The VM did not stop within %d seconds. It runs as administrator: close its window, or end vslop.exe "
            "in Task Manager.", g_run[slot].wait_s);
        g_run[slot].stopping = 0;
        set_state_text(g_run[slot].dir, L"running");
        return;
    }
    if (ask(g_main, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2,
            "The VM did not stop within %d seconds. Terminate vslop?\n\nAnything the guest has not written to its disk yet is lost.",
            g_run[slot].wait_s) == IDYES)
        TerminateProcess(g_run[slot].proc, 1);
    else { g_run[slot].stopping = 0; set_state_text(g_run[slot].dir, L"running"); }
}

static void show_log(const wchar_t *dir);
static int hcs_exit_hint(const wchar_t *dir);
static int hcs_elevated_log_check(const wchar_t *dir);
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
    int stopping = r->stopping, elevated = r->elevated;
    r->used = 0;
    wchar_t st[64];
    if (code) _snwprintf(st, 64, L"stopped (exit code %lu)", (unsigned long)code); else wcscpy(st, vo_saved_dir(dir) ? L"saved" : L"stopped");
    set_state_text(dir, st);
    if (g_selftest) say("exited: code %lu", (unsigned long)code);
    if (elevated && hcs_elevated_log_check(dir)) return;   /* nothing of vslop's in console.log: where it is */
    if (code && !(stopping && code == 1) && !hcs_exit_hint(dir)) {   /* an HCS start's log may ask for something itself */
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
/* ctl_pipe_cmd() that also gives the answer's text (after "OK ") in reply;
 * of a "DATA N" answer its first line, or with WHOLE its lines up to N
 * bytes (as many as fit), each ending in '\n' */
static int ctl_pipe_talk(const char *id, const char *cmd, char *reply, size_t replyn, char *err, size_t errn, int whole)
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
    int data = 0;   /* "DATA N text" (stat): the answer is its first line; the rest is not read (but with WHOLE) */
    unsigned long dn = 0;
    if (ok && !(pipe_io(h, ev, 1, c, (DWORD)strlen(c), &got) && pipe_line(h, ev, line, sizeof line) &&
                (!strncmp(line, "OK", 2) || ((data = !strncmp(line, "DATA ", 5)) && (dn = strtoul(line + 5, NULL, 10), 1) &&
                                              pipe_line(h, ev, line, sizeof line))))) {
        ok = 0;
        snprintf(err, errn, "%s", line[0] == 'E' && line[1] == 'R' && line[2] == 'R' ? line + (line[3] ? 4 : 3) : line);
    }
    if (ok && reply && replyn) snprintf(reply, replyn, "%s", data ? line : line + (line[2] ? 3 : 2));
    if (ok && reply && replyn && data && whole) {   /* the lines after the first, up to N bytes in all */
        size_t o = strlen(reply), used = strlen(line) + 1;
        if (o + 1 < replyn) reply[o++] = '\n', reply[o] = 0;
        while (used < dn && dn <= 65536 && pipe_line(h, ev, line, sizeof line)) {
            used += strlen(line) + 1;
            snprintf(reply + o, replyn - o, "%s\n", line);
            o += strlen(reply + o);
        }
    }
    if (ok) pipe_io(h, ev, 1, "quit\n", 5, &got);
    if (ev) CloseHandle(ev);
    CloseHandle(h);
    return ok;
}
static int ctl_pipe_ask(const char *id, const char *cmd, char *reply, size_t replyn, char *err, size_t errn)
{
    return ctl_pipe_talk(id, cmd, reply, replyn, err, errn, 0);
}
static int ctl_pipe_cmd(const char *id, const char *cmd, char *err, size_t errn)
{
    return ctl_pipe_ask(id, cmd, NULL, 0, err, errn);
}

/* The selected running VM's addresses, through its control pipe's "agent
 * ip" (vslop answers at once from its last list): on selection, and every
 * GUEST_IP_MS from the timer. A short wait, as this is the UI thread. */
#define GUEST_IP_MS 10000
#define TIMER_GUEST_IP 90
/* Is the VM paused (0.5)? `stat`'s first line, "paused P, ...", or
 * "crashed: ..." (stopped too) - so a pause from the VM window (Host+P)
 * shows in the list. Row i, run slot r; a short wait (the UI thread). */
static void list_state(int i);
static void update_buttons(void);
static void vm_pause_poll(int i, int r)
{
    char id[MGR_ID_MAX + 1], fname[MGR_NAME * 3], reply[1400], err[300];
    w2u(vm_folder_name(&g_vms[i]), fname, sizeof fname);
    mgr_attach_id(g_vms[i].vm.name[0] ? g_vms[i].vm.name : fname, id, sizeof id);
    g_pipe_wait = 800;
    int ok = ctl_pipe_ask(id, "stat", reply, sizeof reply, err, sizeof err) > 0;
    g_pipe_wait = 5000;
    if (!ok) return;   /* no answer: as it was */
    int pz = !strncmp(reply, "crashed:", 8) || !strncmp(reply, "paused 1", 8);
    if (pz == g_run[r].paused) return;
    g_run[r].paused = pz;
    list_state(i);
    update_buttons();
}
/* Could its agent not set the guest's clock? `agent`'s "guest clock: not
 * set: REASON" line, for the details pane (run slot r). */
static void guest_clock_poll(const char *id, int r)
{
    char st[4096], err[300], ck[sizeof g_run[r].clock];
    g_pipe_wait = 800;
    if (ctl_pipe_talk(id, "agent", st, sizeof st, err, sizeof err, 1) <= 0 || !mgr_agent_clock(st, ck, sizeof ck)) ck[0] = 0;
    g_pipe_wait = 5000;
    if (strcmp(ck, g_run[r].clock)) { memcpy(g_run[r].clock, ck, sizeof ck); ui_details_update(); }
    char ag[sizeof g_run[r].agent];
    if (!mgr_agent_state(st, ag, sizeof ag)) ag[0] = 0;
    if (!strncmp(ag, "not connected", 13) && GetTickCount() - g_run[r].started < 90000) ag[0] = 0;   /* the guest still booting */
    if (strcmp(ag, g_run[r].agent)) { memcpy(g_run[r].agent, ag, sizeof ag); ui_details_update(); }
}
static int g_live_dlg;   /* a running VM's CPUs or Memory dialog is open (manager_cpu_win.h) */
static void guest_ip_poll(int force)
{
    int i = selected(), r = i >= 0 ? run_find(g_vms[i].dir) : -1;
    if (r < 0 || g_run[r].stopping || g_live_dlg) return;   /* the pipe is that dialog's: do not wait for it here */
    DWORD now = GetTickCount();
    if (!force && g_run[r].ip_tick && now - g_run[r].ip_tick < GUEST_IP_MS) return;
    g_run[r].ip_tick = now ? now : 1;
    char id[MGR_ID_MAX + 1], fname[MGR_NAME * 3], reply[1400], err[300], ips[sizeof g_run[r].ip];
    w2u(vm_folder_name(&g_vms[i]), fname, sizeof fname);
    mgr_attach_id(g_vms[i].vm.name[0] ? g_vms[i].vm.name : fname, id, sizeof id);
    g_pipe_wait = 800;
    int ok = ctl_pipe_ask(id, "agent ip", reply, sizeof reply, err, sizeof err) > 0;
    g_pipe_wait = 5000;
    if (!ok || !mgr_agent_ips(reply, ips, sizeof ips)) ips[0] = 0;
    if (strcmp(ips, g_run[r].ip)) { memcpy(g_run[r].ip, ips, sizeof ips); ui_details_update(); }
    guest_clock_poll(id, r);
    vm_pause_poll(i, r);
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

/* AUD-16: does every TCP listener that 127.0.0.1:port reaches (bound to
 * 127.0.0.1 or to every address) belong to process pid? Checked before
 * the token is sent: another local user who took the port while the VM
 * was not listening would otherwise be handed the token. 1 = yes; 0 =
 * another process listens there, or nothing does, or it cannot be told. */
static int tcp_port_owned_by(int port, DWORD pid)
{
    typedef DWORD (WINAPI *GetTable)(PVOID, PDWORD, BOOL, ULONG, TCP_TABLE_CLASS, ULONG);
    static GetTable get;
    if (!get) {
        HMODULE m = LoadLibraryExW(L"iphlpapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        get = m ? (GetTable)(void (*)(void))GetProcAddress(m, "GetExtendedTcpTable") : NULL;
        if (!get) return 0;
    }
    if (!pid) return 0;
    DWORD sz = 0;
    MIB_TCPTABLE_OWNER_PID *t = NULL;
    DWORD e = ERROR_INSUFFICIENT_BUFFER;
    for (int tries = 0; tries < 4 && e == ERROR_INSUFFICIENT_BUFFER; tries++) {
        free(t);
        sz += 4096;
        t = (MIB_TCPTABLE_OWNER_PID *)malloc(sz);
        if (!t) return 0;
        e = get(t, &sz, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    }
    int mine = 0, other = 0;
    for (DWORD i = 0; !e && i < t->dwNumEntries; i++) {
        const MIB_TCPROW_OWNER_PID *r = &t->table[i];
        if (ntohs((u_short)r->dwLocalPort) != port) continue;
        if (r->dwLocalAddr != htonl(INADDR_LOOPBACK) && r->dwLocalAddr != htonl(INADDR_ANY)) continue;
        if (r->dwOwningPid == pid) mine++; else other++;
    }
    free(t);
    return !e && mine && !other;
}
/* A session on a VM's TCP control port (a VM an older manager started,
 * with no control pipe), only when the VM's own process (pid) listens
 * there: the token, then vslop's exact greeting, then cmd and its OK.
 * 1 = done; 0 with the reason in err. */
static const char CTL_GREETING[] = "OK vslop control 1 (help lists the commands)";
static int ctl_tcp_cmd(int port, const char *token, DWORD pid, const char *cmd, char *err, size_t errn)
{
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { snprintf(err, errn, "no socket"); return 0; }
    DWORD tmo = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    char line[300] = "", tok[MGR_TOKEN + 2], c[64];
    int ok = connect(s, (struct sockaddr *)&a, sizeof a) == 0;
    if (!ok) snprintf(err, errn, "cannot connect to the control port 127.0.0.1:%d", port);
    if (ok && !tcp_port_owned_by(port, pid)) {   /* checked with the connection open: the listener cannot go away in between */
        ok = 0;
        snprintf(err, errn, "the control port 127.0.0.1:%d is not the VM's (another program listens there): its token was not sent", port);
    }
    snprintf(tok, sizeof tok, "%s\n", token);
    if (ok && !(ctl_send(s, tok) && ctl_line(s, line, sizeof line) && !strcmp(line, CTL_GREETING))) { ok = 0; snprintf(err, errn, "the control port refused the token"); }
    snprintf(c, sizeof c, "%s\n", cmd);
    if (ok && !(ctl_send(s, c) && ctl_line(s, line, sizeof line) && !strncmp(line, "OK", 2))) { ok = 0; snprintf(err, errn, "%s", line); }
    if (ok) ctl_send(s, "quit\n");
    closesocket(s);
    return ok;
}
/* the process of a VM this manager runs (or found running), or 0 */
static DWORD vm_run_pid(const VmItem *it)
{
    int r = run_find(it->dir);
    return r >= 0 ? g_run[r].pid : 0;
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
    char why[300];
    if (ctl_tcp_cmd(vm->control_port, vm->control_token, vm_run_pid(it), "reset", why, sizeof why)) return 1;
    snprintf(err, errn, "Reset failed: %s.", why);
    return 0;
}

/* run a short command (vslop -create, -check-args), its output into out. Exit code, or -1. */
/* --selftest: a vslop.exe that does not end in 90 s is stopped (its output so
 * far is then read and shown), so one stuck command fails a check instead
 * of holding the whole run */
static volatile LONG g_rc_timed_out;
static DWORD WINAPI rc_limit(LPVOID h)
{
    if (WaitForSingleObject((HANDLE)h, 90000) == WAIT_TIMEOUT) { InterlockedExchange(&g_rc_timed_out, 1); TerminateProcess((HANDLE)h, 124); }
    CloseHandle((HANDLE)h);
    return 0;
}
/* Cancel for a command run off the UI thread (manager_job_win.h): the
 * child is stopped at once, before or after it started; proc is the
 * running child, both under cs */
/* line (may be NULL): each line of the child's output as it comes, with a
 * progress line - text a carriage return ends without a line feed, as in
 * "\rMerging: 1 GB of 3 GB (33%)" - given to it and not kept in out (only
 * the last one, which a line feed ends, stays); on the reading thread */
typedef struct {
    CRITICAL_SECTION cs; HANDLE proc; int cancel;
    void (*line)(void *ctx, const char *s, size_t n); void *line_ctx;
} RcCancel;
static void rc_cancel(RcCancel *c)
{
    EnterCriticalSection(&c->cs);
    c->cancel = 1;
    if (c->proc) TerminateProcess(c->proc, 1223);   /* ERROR_CANCELLED */
    LeaveCriticalSection(&c->cs);
}
static long rc_run(const wchar_t *exe, wchar_t *cmd, char *out, size_t outn, RcCancel *c)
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
    if (!spawn_with(exe, cmd, CREATE_NO_WINDOW, NULL, NULL, &si, &wr, 1, &pi)) {
        snprintf(out, outn, "cannot run vslop.exe (error %lu)", GetLastError());
        CloseHandle(rd); CloseHandle(wr);
        return -1;
    }
    CloseHandle(wr);
    if (c) {
        EnterCriticalSection(&c->cs);
        if (c->cancel) TerminateProcess(pi.hProcess, 1223);
        else c->proc = pi.hProcess;
        LeaveCriticalSection(&c->cs);
    }
    HANDLE lim = NULL;
    if (g_selftest) {
        HANDLE dup;
        InterlockedExchange(&g_rc_timed_out, 0);
        if (DuplicateHandle(GetCurrentProcess(), pi.hProcess, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS) &&
            !(lim = CreateThread(NULL, 0, rc_limit, dup, 0, NULL)))
            CloseHandle(dup);
    }
    size_t o = 0, ls = 0;   /* ls: where the line being read starts in out */
    int cr = 0;             /* a '\r' was the last byte: a line end when '\n' follows */
    void (*line)(void *, const char *, size_t) = c ? c->line : NULL;
    for (;;) {
        char b[512];
        DWORD n = 0;
        if (!ReadFile(rd, b, sizeof b, &n, NULL) || !n) break;
        for (DWORD i = 0; i < n; i++) {
            if (cr && b[i] != '\n' && line) {   /* "\rtext\r...": text was a progress line */
                if (o > ls) line(c->line_ctx, out + ls, o - ls);
                o = ls;
            }
            cr = b[i] == '\r';
            if (cr) continue;
            if (o + 1 < outn) out[o++] = b[i];
            if (b[i] == '\n') { if (line && o > ls) line(c->line_ctx, out + ls, o - ls); ls = o; }
        }
        out[o] = 0;
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    if (lim) {
        WaitForSingleObject(lim, INFINITE);
        CloseHandle(lim);
        if (g_rc_timed_out) {
            char c8[600];
            w2u(cmd, c8, sizeof c8);
            printf("selftest: FAIL vslop.exe did not end in 90 s and was stopped: %s; its output: %s\n", c8, out);
            fflush(stdout);
            g_st_fail++;
        }
    }
    if (c) {
        EnterCriticalSection(&c->cs);
        c->proc = NULL;
        LeaveCriticalSection(&c->cs);
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (long)code;
}
static long run_capture_exe(const wchar_t *exe, wchar_t *cmd, char *out, size_t outn) { return rc_run(exe, cmd, out, outn, NULL); }
#include "manager_job_win.h"   /* the same off the UI thread, with a progress window and Cancel (0.6.1) */
#include "manager_hcs_win.h"   /* the HCS engine: elevation, the disk's conversion, the certificate (0.7.0) */

/* 1 = the drive that holds path (a file or folder; the nearest folder that
 * exists counts) has sparse files, so vslop -create's raw image takes no
 * space and no time. The volume of the folder itself (GetVolumePathNameW),
 * not its drive letter: a folder may be another drive's mount point.
 * fs: the file system's name ("NTFS", "exFAT"), "" when not known. 0 = no
 * sparse files: New VM then makes a growing VDI, which is quick everywhere
 * (a raw image on exFAT is written out in full: minutes for 30 GB, owner
 * 2026-12-25). -1 = not known (Windows does not say): a raw image as
 * before, made in the progress window all the same. */
static int g_st_sparse;   /* --selftest: 1 every drive has sparse files (Wine's have none), 2 none (as exFAT) */
static int vol_sparse(const wchar_t *path, char *fs, size_t fsn)
{
    wchar_t p[WPATH], vol[WPATH], fsw[64] = L"";
    DWORD flags = 0;
    fs[0] = 0;
    if (wcslen(path) >= WPATH) return -1;
    wcscpy(p, path);
    while (!dir_exists_w(p)) {   /* the library may not exist yet */
        wchar_t *s = wcsrchr(p, L'\\');
        if (!s || s == p || s[-1] == L':') break;
        *s = 0;
    }
    if (g_st_sparse == 1) { snprintf(fs, fsn, "NTFS"); return 1; }
    if (g_st_sparse == 2) { snprintf(fs, fsn, "exFAT"); return 0; }
    if (!GetVolumePathNameW(p, vol, WPATH) || !GetVolumeInformationW(vol, NULL, 0, NULL, NULL, &flags, fsw, 64)) return -1;
    w2u(fsw, fs, (int)fsn);
    return (flags & FILE_SUPPORTS_SPARSE_FILES) != 0;
}
/* New VM's and Create disk's line about it ("" when the drive has them) */
static void sparse_note(const wchar_t *path, char *out, size_t n)
{
    char fs[64];
    if (vol_sparse(path, fs, sizeof fs) != 0) out[0] = 0;
    else snprintf(out, n, "This drive (%s) has no sparse files: the disk is made as a growing .vdi image.", fs[0] ? fs : "?");
}
/* vslop -create's line in its window: "Creating the disk (30 GB)..." */
static long create_disk_run(HWND owner, wchar_t *cmd, unsigned gb, char *out, size_t outn)
{
    char t[120];
    snprintf(t, sizeof t, "Creating the disk (%u GB)...", gb);
    return mgr_job_run(owner, g_vslop, cmd, t, out, outn);
}

/* ------------------------------------------------------- new VM */
static int ic_exists(void *ctx, const char *p);   /* defined with the import dialog's helpers below */
static int ic_busy(const char *p, char *who, size_t whon);

typedef struct {
    char name[MGR_NAME];
    int os;
    int disk;                /* 0 new, 1 existing, 2 none */
    int secure_boot;         /* UEFI: start from the Microsoft-keys VARS template */
    int disk_move;           /* existing disk: 1 = move into the VM's folder, 0 = keep where it is */
    unsigned disk_gb;
    char disk_path[MGR_PATH], iso[MGR_PATH], ovmf[MGR_PATH];
} NewVm;

/* a VirtualBox .vbox (a whole VM with its own snapshots), any case */
static int nv_is_vbox(const char *path)
{
    size_t l = strlen(path);
    return l > 5 && imp_ieq(path + l - 5, ".vbox");
}
/* snapshots.cfg beside the disk: its vslop disk snapshots need it where it is */
static int nv_snap_beside(const char *path)
{
    char dir[MGR_PATH], cfg[MGR_PATH];
    snprintf(dir, sizeof dir, "%s", path);
    char *s = strrchr(dir, '/'), *t = strrchr(dir, '\\');
    if (t && (!s || t > s)) s = t;
    if (s) *s = 0; else snprintf(dir, sizeof dir, ".");
    size_t n = strlen(dir);
    snprintf(cfg, sizeof cfg, "%s%s%s", dir, n && (dir[n - 1] == '/' || dir[n - 1] == '\\') ? "" : "/", "snapshots.cfg");
    return ic_exists(NULL, cfg) == 1;
}
/* ---- the disk's own metadata for the Move guard ----
 * The header checks mirror the runtime parser (disk_vdi.c vdi_hdr) and fail
 * closed: a VDI whose header is damaged or unreadable, or whose dependency
 * scan cannot be completed, is treated as unsafe to move. */
#define NV_VDI_MAX_CAND 4096       /* .vdi files looked at for children (disk_vdi.c's VDI_MAX_CAND) */
static uint32_t nv_rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static int nv_uuid_zero(const uint8_t *u)
{
    for (int i = 0; i < 16; i++) if (u[i]) return 0;
    return 1;
}
/* the runtime parser's header checks (disk_vdi.c vdi_hdr) on the first 512
 * bytes: 0 = not a VDI (no signature / too small, as vdi_hdr says), 1 = a
 * valid VDI header (type and UUIDs out), -1 = VDI signature but damaged or
 * unreadable - fail closed */
static int nv_vdi_hdr(const char *path, uint32_t *type, uint8_t uuid[16], uint8_t puuid[16])
{
    uint8_t h[512];
    wchar_t w[WPATH];
    if (!u2w(path, w, WPATH)) return -1;
    HANDLE f = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return -1;   /* exists but cannot be opened: fail closed */
    LARGE_INTEGER sz;
    DWORD got = 0;
    if (!GetFileSizeEx(f, &sz)) { CloseHandle(f); return -1; }
    unsigned long long fsize = (unsigned long long)sz.QuadPart;
    if (fsize < 512) { CloseHandle(f); return 0; }   /* too small for a header: not a VDI */
    if (!ReadFile(f, h, 512, &got, NULL) || got != 512) { CloseHandle(f); return -1; }
    CloseHandle(f);
    if (nv_rd32(h + 0x40) != 0xBEDA107Fu) return 0;   /* not a VDI */
    uint32_t ver = nv_rd32(h + 0x44), hdr = nv_rd32(h + 0x48), tp = nv_rd32(h + 0x4C);
    uint32_t off_map = nv_rd32(h + 0x154), off_data = nv_rd32(h + 0x158);
    uint64_t size = nv_rd32(h + 0x170) | (uint64_t)nv_rd32(h + 0x174) << 32;
    uint32_t bsize = nv_rd32(h + 0x178), extra = nv_rd32(h + 0x17C), nblocks = nv_rd32(h + 0x180), nalloc = nv_rd32(h + 0x184);
    if (ver >> 16 != 1) return -1;
    if (tp != 1 && tp != 2 && tp != 4) return -1;
    if (!bsize || (bsize & 511) || (extra & 511) || (uint64_t)nblocks * bsize < size) return -1;
    if (bsize > (64u << 20) || extra > (1u << 20) || nblocks > (16u << 20)) return -1;
    if (nalloc > nblocks) return -1;
    if (0x48 + (uint64_t)hdr > off_map || off_map + (uint64_t)nblocks * 4 > off_data) return -1;
    if (off_map + (uint64_t)nblocks * 4 > fsize) return -1;
    if (off_data + (uint64_t)nalloc * ((uint64_t)bsize + extra) > fsize) return -1;
    if (hdr >= 0x180) {
        memcpy(uuid, h + 0x188, 16);
        memcpy(puuid, h + 0x1A8, 16);
    } else {
        memset(uuid, 0, 16);
        memset(puuid, 0, 16);
        if (tp == 4) return -1;   /* differencing without parent UUIDs, as vdi_hdr */
    }
    *type = tp;
    return 1;
}
/* scan one folder for a differencing .vdi naming `uuid` as its parent:
 * 1 = found, -1 = the scan could not be completed (unreadable/damaged
 * candidate or the cap hit) - fail closed, 0 = none */
static int nv_vdi_child_dir(const char *dir, const uint8_t uuid[16], int *cand)
{
    wchar_t sd[WPATH], pat[WPATH];
    if (!u2w(dir, sd, WPATH)) return -1;   /* conversion failure: fail closed */
    DWORD a = GetFileAttributesW(sd);
    if (a == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        /* only a confirmed missing location counts as clear; any other error
         * is a partial scan and fails closed */
        return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? 0 : -1;
    }
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) return 0;   /* not a folder: no candidates */
    join_w(pat, sd, L"*.vdi");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? 0 : -1;
    }
    int cap = g_st_cand_cap > 0 ? g_st_cand_cap : NV_VDI_MAX_CAND;
    int r = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (++*cand > cap) { r = -1; break; }   /* the scan was cut short: fail closed */
        wchar_t fp[WPATH];
        char p8[MGR_PATH];
        uint32_t tp;
        uint8_t u[16], pu[16];
        join_w(fp, sd, fd.cFileName);
        if (!w2u(fp, p8, sizeof p8)) { r = -1; break; }   /* cannot name it: fail closed */
        int v = nv_vdi_hdr(p8, &tp, u, pu);
        if (v < 0) { r = -1; break; }   /* cannot check this candidate: fail closed */
        if (v > 0 && (tp == 4 || !nv_uuid_zero(pu)) && !memcmp(pu, uuid, 16)) { r = 1; break; }
    } while (FindNextFileW(h, &fd));
    if (r == 0 && GetLastError() != ERROR_NO_MORE_FILES) r = -1;   /* FindNextFileW failed early: fail closed */
    FindClose(h);
    return r;
}
static int nv_vdi_child_subdirs(const char *dir, const uint8_t uuid[16], int *cand);
/* a .vdi near `path` (its folder, its Snapshots subfolder, the folder above -
 * where disk_vdi.c looks for parents) that names `uuid` as its parent:
 * 1 = has children, -1 = could not be ruled out, 0 = none */
static int nv_vdi_child(const char *path, const uint8_t uuid[16])
{
    char dir[MGR_PATH], sd[MGR_PATH];
    snprintf(dir, sizeof dir, "%s", path);
    char *s = strrchr(dir, '/'), *t = strrchr(dir, '\\');
    if (t && (!s || t > s)) s = t;
    if (s) *s = 0; else snprintf(dir, sizeof dir, ".");
    int cand = 0, r;
    r = nv_vdi_child_dir(dir, uuid, &cand);
    if (r) return r;
    snprintf(sd, sizeof sd, "%s/Snapshots", dir);
    r = nv_vdi_child_dir(sd, uuid, &cand);
    if (r) return r;
    snprintf(sd, sizeof sd, "%s/..", dir);
    r = nv_vdi_child_dir(sd, uuid, &cand);
    if (r) return r;
    /* disk_vdi.c also searches a selected child's own folder and the folder
     * above it: a child in ANY direct subfolder of the base's folder resolves
     * the base through that "one above" rule without any registry. Scan them
     * one level deep, fail closed like the other scans. */
    return nv_vdi_child_subdirs(dir, uuid, &cand);
}
/* the direct subfolders of `dir` (Snapshots was scanned above), one level */
static int nv_vdi_child_subdirs(const char *dir, const uint8_t uuid[16], int *cand)
{
    wchar_t sd[WPATH], pat[WPATH];
    if (!u2w(dir, sd, WPATH)) return -1;
    join_w(pat, sd, L"*");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? 0 : -1;
    }
    int r = 0;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (!_wcsicmp(fd.cFileName, L"Snapshots")) continue;   /* scanned already */
        wchar_t sub[WPATH];
        join_w(sub, sd, fd.cFileName);
        char p8[MGR_PATH];
        if (!w2u(sub, p8, sizeof p8)) { r = -1; break; }
        int rr = nv_vdi_child_dir(p8, uuid, cand);
        if (rr) { r = rr; break; }
    } while (FindNextFileW(h, &fd));
    if (r == 0 && GetLastError() != ERROR_NO_MORE_FILES) r = -1;
    FindClose(h);
    return r;
}
/* the file is writable on its own (not read-only, openable for writing): a
 * move renames it, so this must hold; 1 = ok, else why says why not */
static int nv_writable(const char *path, char *why, size_t whyn)
{
    wchar_t w[WPATH];
    if (!u2w(path, w, WPATH)) { snprintf(why, whyn, "%s: the path is too long", imp_base(path)); return 0; }
    DWORD a = GetFileAttributesW(w);
    if (a == INVALID_FILE_ATTRIBUTES) { snprintf(why, whyn, "%s cannot be checked (error %lu)", imp_base(path), GetLastError()); return 0; }
    if (a & FILE_ATTRIBUTE_READONLY) { snprintf(why, whyn, "%s is read-only", imp_base(path)); return 0; }
    HANDLE f = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION) return 1;   /* held open: the busy check reports it, not writability */
        snprintf(why, whyn, "%s cannot be opened for writing (error %lu)", imp_base(path), e);
        return 0;
    }
    CloseHandle(f);
    return 1;
}
/* a .vbox in the disk's folder or the folder above: VirtualBox may list the
 * image in that VM's media registry, which the folder scan cannot see */
static int nv_vbox_near(const char *path)
{
    char dir[MGR_PATH], sd[MGR_PATH], pat[MGR_PATH];
    snprintf(dir, sizeof dir, "%s", path);
    char *s = strrchr(dir, '/'), *t = strrchr(dir, '\\');
    if (t && (!s || t > s)) s = t;
    if (s) *s = 0; else snprintf(dir, sizeof dir, ".");
    static const char *const sub[] = { "", "/.." };
    for (int d = 0; d < 2; d++) {
        snprintf(sd, sizeof sd, "%s%s", dir, sub[d]);
        snprintf(pat, sizeof pat, "%s/*.vbox", sd);
        wchar_t pw[WPATH];
        if (!u2w(pat, pw, WPATH)) continue;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pw, &fd);
        if (h != INVALID_HANDLE_VALUE) { FindClose(h); return 1; }
    }
    return 0;
}
/* the user's VirtualBox media registry: the paths disk_vdi.c's
 * vdi_global_xml reads on Windows ($VBOX_USER_HOME, else
 * %USERPROFILE%\.VirtualBox) plus AppData - conservatively, any of them
 * present means the registry may know the image */
static int nv_vbox_registry(void)
{
    static const char *const envs[] = { "VBOX_USER_HOME", "USERPROFILE" };
    static const char *const subs[] = { "VirtualBox.xml", ".VirtualBox/VirtualBox.xml" };
    for (int e = 0; e < 2; e++) {
        char v[MGR_PATH];
        if (GetEnvironmentVariableA(envs[e], v, sizeof v) <= 0 || !v[0]) continue;
        for (int s = 0; s < 2; s++) {
            char p[MGR_PATH];
            snprintf(p, sizeof p, "%s/%s", v, subs[s]);
            wchar_t w[WPATH];
            if (u2w(p, w, WPATH) && file_exists_w(w)) return 1;
        }
    }
    wchar_t app[MAX_PATH], f[WPATH];
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, app))) {
        _snwprintf(f, WPATH, L"%ls\\VirtualBox\\VirtualBox.xml", app);
        f[WPATH - 1] = 0;
        if (file_exists_w(f)) return 1;
    }
    return 0;
}
/* the names the VM's own files and config writers use, including the
 * temporary names write_file_w writes before renaming over the real file
 * (PATH.new): a moved-in file must never take one - CREATE_ALWAYS on the
 * temporary would truncate it and failure cleanup would delete it.
 * Reserved for the New VM flow only (passed to imp_plan as its extra list);
 * NULL-terminated */
static const char *const nv_reserved_names[] = { "vm.cfg", "manager.cfg", "console.log", "console.old.log", "running.pid",
                                                  "vm.cfg.new", "manager.cfg.new", "console.log.new", "OVMF_VARS.fd",
                                                  MGR_LABELS_FILE, MGR_LABELS_FILE ".new", NULL };
/* Check both the source filename and its 8.3 alias. A volume can return
 * either the original name or a generated alias. Refuse an unreadable alias. */
static int nv_source_reserved(const char *path)
{
    wchar_t w[WPATH], sh[WPATH];
    if (!u2w(path, w, WPATH)) return 1;
    if (!GetShortPathNameW(w, sh, WPATH)) return 1;   /* the alias cannot be established: fail closed */
    char s8[MGR_PATH];
    if (!w2u(sh, s8, sizeof s8)) return 1;
    const char *name = imp_base(path), *alias = imp_base(s8);
    for (int i = 0; nv_reserved_names[i]; i++)
        if (imp_ieq(name, nv_reserved_names[i]) || imp_ieq(alias, nv_reserved_names[i])) return 1;
    return 0;
}
/* Why the existing disk `path` cannot be moved into the VM's folder (ok = it
 * can; then out and pl are its plan, imp_plan IMP_MOVE). base: the VM as it
 * will be (hda = path; its bios decides whether the default TPM state
 * DISK.tpm beside the disk follows). */
static int nv_move_why(const char *path, const MgrVm *base, int check_busy, MgrVm *out, ImpPlan *pl, char *why, size_t whyn)
{
    why[0] = 0;
    if (!path[0]) { snprintf(why, whyn, "choose the disk file first"); return 0; }
    if (nv_is_vbox(path)) { snprintf(why, whyn, "a .vbox is a VirtualBox VM with its own snapshots: it stays where it is"); return 0; }
    int e = ic_exists(NULL, path);
    if (e != 1) { snprintf(why, whyn, e == 2 ? "%s is a folder, not a disk file" : "%s does not exist", path); return 0; }
    if (nv_snap_beside(path)) { snprintf(why, whyn, "snapshots.cfg beside %s: its disk snapshots need it where it is", imp_base(path)); return 0; }
    /* the writer-temporary names (PATH.new) are reserved here, in the New VM
     * flow only (imp_plan's extra list), so the shared Import > VirtualBox
     * plans are unchanged; the planner covers every planned destination */
    if (!imp_plan(base, IMP_MOVE, g_set.library, ic_exists, NULL, nv_reserved_names, out, pl, why, whyn)) return 0;
    /* Reject reserved names and aliases on every planned source. */
    for (int i = 0; i < pl->n; i++)
        if (pl->f[i].exists && nv_source_reserved(pl->f[i].src)) { snprintf(why, whyn, "%s's file name is one the VM's own files use; it stays where it is", imp_base(pl->f[i].src)); return 0; }
    /* the disk's own metadata on the ACTUAL planned source, aligned with the
     * runtime parser and failing closed: a differencing image reads its
     * parent, found relative to where it is - moving it breaks the chain; an
     * image other images name as their parent, or whose dependents cannot be
     * ruled out, must not move either */
    for (int i = 0; i < pl->n; i++) {
        if (!pl->f[i].disk || !pl->f[i].exists) continue;
        uint32_t type = 0;
        uint8_t uuid[16], puuid[16];
        int v = nv_vdi_hdr(pl->f[i].src, &type, uuid, puuid);
        if (v < 0) { snprintf(why, whyn, "%s is a VDI but its header is damaged or cannot be read; it stays where it is", imp_base(pl->f[i].src)); return 0; }
        if (v == 0) continue;   /* not a VDI (a raw image): nothing to check */
        if (type == 4 || !nv_uuid_zero(puuid)) { snprintf(why, whyn, "%s is a VirtualBox differencing image (a snapshot): its parent images are found where it is", imp_base(pl->f[i].src)); return 0; }
        if (nv_uuid_zero(uuid)) { snprintf(why, whyn, "%s's header has no UUIDs, so dependent images cannot be ruled out; it stays where it is", imp_base(pl->f[i].src)); return 0; }
        int ch = nv_vdi_child(pl->f[i].src, uuid);
        if (ch > 0) { snprintf(why, whyn, "other disk images have %s as their parent (its snapshots); it stays where it is", imp_base(pl->f[i].src)); return 0; }
        if (ch < 0) { snprintf(why, whyn, "the images near %s could not all be checked, so dependents cannot be ruled out; it stays where it is", imp_base(pl->f[i].src)); return 0; }
        /* children may also resolve this image through a .vbox's media
         * registry or the user's VirtualBox.xml (disk_vdi.c vdi_add_global),
         * which the folder scan cannot see: conservatively keep a VDI then */
        if (nv_vbox_near(pl->f[i].src) || nv_vbox_registry()) { snprintf(why, whyn, "VirtualBox may know %s (a .vbox or its media registry is near); it stays where it is", imp_base(pl->f[i].src)); return 0; }
    }
    /* every file the move renames must be writable on its own */
    for (int i = 0; i < pl->n; i++)
        if (pl->f[i].exists && !nv_writable(pl->f[i].src, why, whyn)) return 0;
    if (check_busy) {   /* at creation the move loop checks each file right before renaming it */
        char who[300];
        for (int i = 0; i < pl->n; i++)
            if (pl->f[i].exists && ic_busy(pl->f[i].src, who, sizeof who)) { snprintf(why, whyn, "%s", who); return 0; }
    }
    return 1;
}
/* Move the plan's files back out of the VM folder dir (a move failed, or the
 * config save did): upto = how many of pl->f were processed. rb collects
 * the recovery paths when a move back fails. */
static void nv_rollback(wchar_t *dir, const ImpPlan *pl, int upto, char *rb, size_t rbn)
{
    rb[0] = 0;
    for (int i = upto - 1; i >= 0; i--) {
        const ImpFile *f = &pl->f[i];
        if (!f->exists) continue;
        wchar_t src[WPATH], rel[MGR_PATH], dst[WPATH];
        u2w(f->src, src, WPATH);
        u2w(f->rel, rel, MGR_PATH);
        join_w(dst, dir, rel);
        if (!MoveFileExW(dst, src, 0)) {
            char d8[WPATH];
            w2u(dst, d8, sizeof d8);
            size_t o = strlen(rb);
            snprintf(rb + o, rbn - o, "%s%s could not be moved back; it is still at %s", o ? "; " : "", f->rel, d8);
        }
    }
}

/* remove vm.cfg/manager.cfg and their .new leftovers from dir (files and
 * directories), so a failed save leaves no discoverable partial VM (the
 * library scan only lists folders that hold a vm.cfg) */
static void nv_clean_cfg(wchar_t *dir, const ImpPlan *pl)
{
    static const wchar_t *const clean[] = { L"vm.cfg", L"manager.cfg", L"vm.cfg.new", L"manager.cfg.new", L"" MGR_LABELS_FILE, L"" MGR_LABELS_FILE ".new" };
    for (size_t i = 0; i < sizeof clean / sizeof clean[0]; i++) {
        /* never delete a name a planned file was moved to (a blocked rollback
         * may have left one at the destination): only writer leftovers go */
        int planned = 0;
        if (pl) for (int k = 0; k < pl->n; k++) {
            wchar_t rw[MGR_PATH];
            if (pl->f[k].rel[0] && u2w(pl->f[k].rel, rw, MGR_PATH) && !_wcsicmp(rw, clean[i])) planned = 1;
        }
        if (planned) continue;
        wchar_t q[WPATH];
        join_w(q, dir, clean[i]);
        DeleteFileW(q);
        RemoveDirectoryW(q);
    }
}
/* make the folder, the disk and vm.cfg. 1 = ok; *dirout = the folder */
#define MGR_NEW_CANCELLED "Cancelled: the VM was not created."   /* create_vm()'s err, not shown */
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
    /* the bundled split pair (New VM only): vm.cfg names the code file, the
     * private store in the VM's folder (bios-vars) and the matching template
     * (bios-vars-from); vslop itself creates the store at first start through
     * the shared safe-write path (dev_fw.c, host_save_file), only when it
     * does not exist - never overwritten. A one-image firmware with its own
     * store (OVMF.fd) gets the private store too, made by vslop from the
     * image's store (no template; 0.6.5: before, such a VM kept no UEFI
     * variable from one start to the next). Secure Boot uses the Microsoft
     * template and is refused unless the actual firmware is the split pair
     * and that template exists - never silently downgraded. */
    /* revalidate the actual selected firmware and the required templates now
     * (discovery cached their paths; files may have disappeared since) */
    if (nv->secure_boot && !(fw_split_active(vm.bios) && fw_file(g_fw_vars_ms))) {
        snprintf(err, errn, "Secure Boot was asked for, but the firmware in use is not the bundled OVMF_CODE.fd + OVMF_VARS.fd pair or OVMF_VARS_4M.ms.fd (Microsoft's keys) no longer exists next to vslop-manager.exe.\n\nChoose the firmware again; the request is not dropped or downgraded silently.");
        RemoveDirectoryW(dir);
        return 0;
    }
    const char *vars_tpl = NULL;
    int vars_own = 0;   /* a one-image firmware: the private store is made from the image's own (0.6.5) */
    if (fw_split_active(vm.bios)) {
        vars_tpl = nv->secure_boot ? g_fw_vars_ms : g_fw_vars;
    } else if (vm.bios[0] && g_fw_code[0] && mgr_same_path(vm.bios, g_fw_code)) {
        /* the field still holds the bundled CODE, but the pair is no longer
         * complete right now: refuse the stale selection, save nothing */
        snprintf(err, errn, "The bundled firmware pair next to vslop-manager.exe is no longer complete (OVMF_CODE.fd + OVMF_VARS.fd), so %s cannot be used now.\n\nChoose the firmware again in the New VM dialog.", imp_base(nv->ovmf));
        RemoveDirectoryW(dir);
        return 0;
    } else if (vm.bios[0] && fw_one_image(vm.bios)) {
        vars_own = 1;
    }
    snprintf(vm.cdrom, sizeof vm.cdrom, "%s", nv->iso);
    if (nv->iso[0]) snprintf(vm.boot, sizeof vm.boot, "dc");
    /* a raw image where the drive has sparse files, else a growing VDI */
    char fs[64];
    const wchar_t *diskname = nv->disk == 0 && vol_sparse(dir, fs, sizeof fs) == 0 ? L"disk.vdi" : L"disk.img";
    wchar_t diskp[WPATH];
    join_w(diskp, dir, diskname);
    ImpPlan plan;
    int moved = 0;   /* plan.f[0..moved-1] were renamed into dir; rolled back on failure */
    memset(&plan, 0, sizeof plan);
    if (nv->disk == 0) {
        char d8[WPATH], mb[32];
        w2u(diskp, d8, sizeof d8);
        snprintf(mb, sizeof mb, "%u", nv->disk_gb * 1024u);
        char exe8[WPATH];
        w2u(g_vslop, exe8, sizeof exe8);
        const char *args[] = { exe8, "-create", d8, mb };
        static wchar_t cmd[8192];
        static char out[4096];
        long code = build_cmdline(args, 4, cmd, 8192) ? create_disk_run(g_main, cmd, nv->disk_gb, out, sizeof out) : -1;
        if (code != 0 || !file_exists_w(diskp)) {
            if (code == MGR_JOB_CANCELLED) snprintf(err, errn, "%s", MGR_NEW_CANCELLED);
            else snprintf(err, errn, "Creating the disk failed (vslop -create, exit code %ld):\n%s", code, out);
            DeleteFileW(diskp);
            RemoveDirectoryW(dir);
            return 0;
        }
        w2u(diskname, vm.hda, sizeof vm.hda);
    } else if (nv->disk == 1) {
        snprintf(vm.hda, sizeof vm.hda, "%s", nv->disk_path);
        if (nv->disk_move) {
            /* enforce at creation what the dialog showed: a .vbox, a disk
             * with snapshots beside it, one in use or on another drive is
             * kept where it is */
            MgrVm out;
            char why[700];
            if (nv_move_why(nv->disk_path, &vm, 0, &out, &plan, why, sizeof why)) {
                int done = 0, ok = 1;
                DWORD e = 0;
                char who[300] = "";
                for (; done < plan.n; done++) {
                    ImpFile *f = &plan.f[done];
                    if (!f->exists) continue;
                    wchar_t src[WPATH], rel[MGR_PATH], dst[WPATH];
                    u2w(f->src, src, WPATH);
                    u2w(f->rel, rel, MGR_PATH);
                    join_w(dst, dir, rel);
                    if (ic_busy(f->src, who, sizeof who)) { ok = 0; break; }
                    if (!MoveFileExW(src, dst, 0)) { e = GetLastError(); ok = 0; break; }   /* a rename or nothing: never a copy, never over an existing file */
                    moved = done + 1;
                }
                if (ok) {
                    vm = out;   /* hda = its name in the folder; the default TPM state followed */
                } else {
                    char rb[600], cause[400];
                    nv_rollback(dir, &plan, done, rb, sizeof rb);
                    nv_clean_cfg(dir, &plan);
                    RemoveDirectoryW(dir);
                    if (who[0]) snprintf(cause, sizeof cause, "%s", who);
                    else snprintf(cause, sizeof cause, "moving into the VM's folder failed (error %lu)", e);
                    if (rb[0]) snprintf(err, errn, "Cannot move %s: %s. Not everything could be moved back: %s", nv->disk_path, cause, rb);
                    else snprintf(err, errn, "Cannot move %s: %s. Nothing was changed.", nv->disk_path, cause);
                    return 0;
                }
            }
            /* else: not movable now. A .vbox is kept in place as always; an
             * explicit Move that went stale between selection and confirmation
             * is refused with the actual reason, not silently turned into Keep */
            else if (nv->disk_move && !nv_is_vbox(nv->disk_path)) {
                char w2[700];
                MgrVm out2;
                ImpPlan pl2;
                nv_move_why(nv->disk_path, &vm, 0, &out2, &pl2, w2, sizeof w2);
                snprintf(err, errn, "The disk can no longer be moved into the VM's folder: %s", w2[0] ? w2 : "not movable now");
                RemoveDirectoryW(dir);
                return 0;
            }
        }
    }
    /* --selftest hooks: g_st_block_mgrcfg plants manager.cfg.new as a
     * directory so the REAL second write in vm_save fails (vm.cfg is written
     * first); g_st_save_hook alone makes the save fail without running it,
     * after creating the hook file (which blocks a rollback move) */
    if (g_st_block_mgrcfg) {
        wchar_t q[WPATH];
        join_w(q, dir, L"manager.cfg.new");
        CreateDirectoryW(q, NULL);
    }
    int saved;
    /* The private store is created on first boot. Install its options after
     * moving disks so the planner never treats it as an existing source. */
    if ((vars_tpl && (!mgr_other_set(&vm, "bios-vars", MGR_VARS_FILE) ||
                      !mgr_other_set(&vm, "bios-vars-from", vars_tpl))) ||
        (vars_own && !mgr_other_set(&vm, "bios-vars", MGR_VARS_FILE))) {
        snprintf(err, errn, "Too many options for vm.cfg.");
        saved = 0;
    } else if (g_st_save_hook[0] && !g_st_block_mgrcfg) {
        HANDLE b = CreateFileW(g_st_save_hook, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (b != INVALID_HANDLE_VALUE) CloseHandle(b);
        snprintf(err, errn, "Cannot save vm.cfg in the new VM's folder (selftest: made to fail).");
        saved = 0;
    } else {
        if (g_st_save_hook[0]) {
            HANDLE b = CreateFileW(g_st_save_hook, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (b != INVALID_HANDLE_VALUE) CloseHandle(b);
        }
        saved = vm_save(dir, &vm, err, errn);
    }
    if (!saved) {
        if (nv->disk == 0) DeleteFileW(diskp);
        if (moved) {   /* roll the moves back; say where a file stayed if that fails */
            char rb[600];
            nv_rollback(dir, &plan, moved, rb, sizeof rb);
            size_t o = strlen(err);
            if (rb[0]) snprintf(err + o, errn - o, " Not everything could be moved back: %s", rb);
            else snprintf(err + o, errn - o, " The move was rolled back; nothing was changed.");
        }
        /* even with a blocked rollback, no vm.cfg may remain: the folder then
         * stays (a file could not be moved back) but is not discoverable */
        nv_clean_cfg(dir, &plan);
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
    "Windows 11 and Linux VMs start with UEFI firmware. A bundled OVMF_CODE.fd + OVMF_VARS.fd "
    "next to vslop-manager.exe is found by itself; each VM then gets its own OVMF_VARS.fd copy in "
    "its folder (Secure Boot: tick the box, needs OVMF_VARS_4M.ms.fd beside the manager). Else "
    "take a single OVMF.fd (Ubuntu's: package \"ovmf\", /usr/share/ovmf/OVMF.fd, 2 MB; the guide, "
    "docs/guide.html, says how); the manager remembers where it is.";

/* the Secure Boot box: only when the firmware field actually holds the
 * bundled split pair and the Microsoft template exists; without them it
 * stays off and disabled (never silently dropped) */
static void new_sb_update(HWND d)
{
    int os = (int)SendDlgItemMessageW(d, IDC_OS, CB_GETCURSEL, 0, 0);
    char fw[MGR_PATH];
    get_text8(d, IDC_OVMF, fw, sizeof fw);
    int ok = os != MGR_OS_OTHER && g_fw_vars_ms[0] && fw_split_active(fw);
    EnableWindow(GetDlgItem(d, IDC_SECUREBOOT), ok);
    if (!ok) CheckDlgButton(d, IDC_SECUREBOOT, BST_UNCHECKED);
}

/* show/hide and enable/disable the Keep/Move choice for the path in
 * IDC_DISK_PATH, with the reason in IDC_DISK_MOVE_WHY; a .vbox hides the
 * choice and clears a stale selection (it is always used where it is) */
static void new_move_update(HWND d)
{
    char path[MGR_PATH], ovmf[MGR_PATH], w[700];
    get_text8(d, IDC_DISK_PATH, path, sizeof path);
    get_text8(d, IDC_OVMF, ovmf, sizeof ovmf);
    HWND keep = GetDlgItem(d, IDC_DISK_KEEP), move = GetDlgItem(d, IDC_DISK_MOVE), why = GetDlgItem(d, IDC_DISK_MOVE_WHY);
    int old = IsDlgButtonChecked(d, IDC_DISK_OLD) == BST_CHECKED;
    if (!old || !path[0]) {
        ShowWindow(keep, SW_HIDE); ShowWindow(move, SW_HIDE); ShowWindow(why, SW_HIDE);
        CheckRadioButton(d, IDC_DISK_KEEP, IDC_DISK_MOVE, IDC_DISK_KEEP);
        return;
    }
    if (nv_is_vbox(path)) {
        ShowWindow(keep, SW_HIDE); ShowWindow(move, SW_HIDE); ShowWindow(why, SW_SHOW);
        set_text8(d, IDC_DISK_MOVE_WHY, "a .vbox is a VirtualBox VM with its own snapshots: it stays where it is");
        CheckRadioButton(d, IDC_DISK_KEEP, IDC_DISK_MOVE, IDC_DISK_KEEP);
        return;
    }
    ShowWindow(keep, SW_SHOW); ShowWindow(move, SW_SHOW); ShowWindow(why, SW_SHOW);
    MgrVm base, out;
    ImpPlan pl;
    memset(&base, 0, sizeof base);
    snprintf(base.hda, sizeof base.hda, "%s", path);
    int os = (int)SendDlgItemMessageW(d, IDC_OS, CB_GETCURSEL, 0, 0);
    if (os != MGR_OS_OTHER || ovmf[0]) snprintf(base.bios, sizeof base.bios, "OVMF.fd");   /* the preset's UEFI: the default TPM state beside the disk follows */
    int ok = nv_move_why(path, &base, 1, &out, &pl, w, sizeof w);
    EnableWindow(move, ok);
    /* a Move that went stale stays checked but disabled with the reason -
     * IDOK then shows the reason and the owner chooses Keep explicitly */
    if (ok) CheckRadioButton(d, IDC_DISK_KEEP, IDC_DISK_MOVE, IsDlgButtonChecked(d, IDC_DISK_MOVE) == BST_CHECKED ? IDC_DISK_MOVE : IDC_DISK_KEEP);
    set_text8(d, IDC_DISK_MOVE_WHY, ok ? "the disk (and its default TPM state, if any, beside it) is renamed into the VM's folder; nothing is copied"
                                       : w);
}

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
        /* the firmware field: a saved choice if there is one; else the bundled
         * split pair's OVMF_CODE.fd when the pair is complete (New VM only -
         * it is not saved into the settings); else the automatic legacy
         * fallback (or empty) */
        set_text8(d, IDC_OVMF, g_ovmf_saved ? g_set.ovmf : (g_fw_code[0] && g_fw_vars[0] ? g_fw_code : g_set.ovmf));
        set_text8(d, IDC_OVMF_HELP, ovmf_help);
        new_sb_update(d);
        {   /* the library's drive without sparse files: the disk becomes disk.vdi (create_vm) */
            wchar_t lib[WPATH];
            char note[200];
            u2w(g_set.library, lib, WPATH);
            sparse_note(lib, note, sizeof note);
            set_text8(d, IDC_DISK_SPARSE, note);
        }
        SendDlgItemMessageW(d, IDC_NAME, EM_LIMITTEXT, MGR_NAME / 2, 0);
        CheckRadioButton(d, IDC_DISK_KEEP, IDC_DISK_MOVE, IDC_DISK_KEEP);
        ShowWindow(GetDlgItem(d, IDC_DISK_KEEP), SW_HIDE);
        ShowWindow(GetDlgItem(d, IDC_DISK_MOVE), SW_HIDE);
        ShowWindow(GetDlgItem(d, IDC_DISK_MOVE_WHY), SW_HIDE);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_OS:
            if (HIWORD(w) == CBN_SELCHANGE) {
                int k = (int)SendDlgItemMessageW(d, IDC_OS, CB_GETCURSEL, 0, 0);
                SetDlgItemInt(d, IDC_DISK_GB, k == MGR_OS_WIN11 ? 64 : k == MGR_OS_LINUX || k == MGR_OS_SECURE ? 32 : 2, FALSE);
                new_sb_update(d);
                new_move_update(d);
            }
            return TRUE;
        case IDC_DISK_NEW:
        case IDC_DISK_OLD:
        case IDC_DISK_NONE:
            new_move_update(d);
            return TRUE;
        case IDC_DISK_PATH:
            if (HIWORD(w) == EN_CHANGE) new_move_update(d);
            return TRUE;
        case IDC_DISK_BROWSE:
            if (browse_file(d, IDC_DISK_PATH, L"Disk images (*.img;*.vdi;*.vhd;*.vhdx;*.raw;*.vbox)\0*.img;*.vdi;*.vhd;*.vhdx;*.raw;*.vbox\0All files\0*.*\0", 0)) {
                CheckRadioButton(d, IDC_DISK_NEW, IDC_DISK_NONE, IDC_DISK_OLD);
                new_move_update(d);
            }
            return TRUE;
        case IDC_ISO_BROWSE: browse_file(d, IDC_ISO, L"CD/DVD images (*.iso)\0*.iso\0All files\0*.*\0", 0); return TRUE;
        case IDC_OVMF_BROWSE:
            if (browse_file(d, IDC_OVMF, L"Firmware (*.fd)\0*.fd\0All files\0*.*\0", 0)) new_sb_update(d);
            return TRUE;
        case IDC_OVMF:
            if (HIWORD(w) == EN_CHANGE) new_sb_update(d);
            return TRUE;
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
            nv->secure_boot = IsDlgButtonChecked(d, IDC_SECUREBOOT) == BST_CHECKED;
            if (nv->secure_boot && !(g_fw_vars_ms[0] && fw_split_active(nv->ovmf[0] ? nv->ovmf : g_set.ovmf))) {
                ask(d, MB_OK | MB_ICONWARNING, "Secure Boot needs the bundled OVMF_CODE.fd + OVMF_VARS_4M.ms.fd next to vslop-manager.exe, which were not found.\n\nUncheck Secure Boot to create the VM without it; it is not dropped silently.");
                return TRUE;
            }
            /* enforce at OK: Move only when it is possible right now. A .vbox
             * is always kept in place; anything else that cannot be moved now
             * (snapshots beside the disk, in use, another drive, unsafe VDI)
             * shows the actual reason and the owner chooses Keep explicitly */
            nv->disk_move = 0;
            if (nv->disk == 1 && IsDlgButtonChecked(d, IDC_DISK_MOVE) == BST_CHECKED) {
                MgrVm base, out;
                ImpPlan pl;
                char w[700];
                memset(&base, 0, sizeof base);
                snprintf(base.hda, sizeof base.hda, "%s", nv->disk_path);
                if (nv->os != MGR_OS_OTHER || nv->ovmf[0]) snprintf(base.bios, sizeof base.bios, "OVMF.fd");
                if (nv_move_why(nv->disk_path, &base, 1, &out, &pl, w, sizeof w)) nv->disk_move = 1;
                else if (!nv_is_vbox(nv->disk_path) &&
                         ask(d, MB_YESNO | MB_ICONWARNING, "%s cannot be moved into the VM's folder now: %s\n\nKeep it in its current location instead?",
                             imp_base(nv->disk_path), w) != IDYES) return TRUE;
            }
            if (!mgr_name_ok(nv->name, why, sizeof why)) { ask(d, MB_OK | MB_ICONWARNING, "%s", why); SetFocus(GetDlgItem(d, IDC_NAME)); return TRUE; }
            if (nv->disk == 0 && (!okn || nv->disk_gb < 1 || nv->disk_gb > 65536)) { ask(d, MB_OK | MB_ICONWARNING, "The disk size must be 1 to 65536 GB."); SetFocus(GetDlgItem(d, IDC_DISK_GB)); return TRUE; }
            if (nv->disk == 1 && !nv->disk_path[0]) { ask(d, MB_OK | MB_ICONWARNING, "Choose the disk file."); SetFocus(GetDlgItem(d, IDC_DISK_PATH)); return TRUE; }
            if (!mgr_value_ok(nv->disk_path) || !mgr_value_ok(nv->iso) || !mgr_value_ok(nv->ovmf)) { ask(d, MB_OK | MB_ICONWARNING, "A path holds characters vslop cannot take."); return TRUE; }
            if (nv->os != MGR_OS_OTHER) {
                wchar_t f[WPATH];
                u2w(nv->ovmf, f, WPATH);
                /* the bundled CODE is recognized by path, not by the pair
                 * being complete: it has its own branch, so a stale selection
                 * is refused there and never reaches the generic not-found
                 * prompt (which could clear the firmware), never saved as a
                 * custom choice; the final revalidation is create_vm's */
                int is_bundled = g_fw_code[0] && nv->ovmf[0] && mgr_same_path(nv->ovmf, g_fw_code);
                if (is_bundled && !fw_split_active(nv->ovmf)) {
                    ask(d, MB_OK | MB_ICONWARNING, "The bundled firmware pair next to vslop-manager.exe (OVMF_CODE.fd + OVMF_VARS.fd) is no longer complete, so the selected %s cannot be used.\n\nChoose the firmware again; the VM is not created.", imp_base(nv->ovmf));
                    return TRUE;
                }
                if (!is_bundled && (!nv->ovmf[0] || !file_exists_w(f))) {
                    if (ask(d, MB_YESNO | MB_ICONWARNING, "%s needs OVMF.fd, which was not found%s%s.\n\n%s\n\nCreate the VM anyway (choose the firmware later in Settings)?",
                            mgr_os_names[nv->os], nv->ovmf[0] ? " at " : "", nv->ovmf, ovmf_help) != IDYES) return TRUE;
                    nv->ovmf[0] = 0;
                } else if (!is_bundled && strcmp(nv->ovmf, g_set.ovmf)) {
                    /* a firmware the user picked is remembered; the bundled
                     * OVMF_CODE.fd shown by default is not written to the
                     * settings (Settings and imports keep the legacy field) */
                    snprintf(g_set.ovmf, sizeof g_set.ovmf, "%s", nv->ovmf);
                    settings_save();
                    g_ovmf_saved = 1;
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
    if (!create_vm(&nv, dir, err, sizeof err)) {
        if (strcmp(err, MGR_NEW_CANCELLED)) ask(g_main, MB_OK | MB_ICONERROR, "%s", err);
        update_buttons();
        return;
    }
    list_refresh(dir);
}

#include "manager_usb_win.h"   /* the Settings window's USB devices page */
/* ------------------------------------------------------- settings */
static const int dbg_ids[] = { IDC_DBG_STAT, IDC_DBG_NET, IDC_DBG_KEYS, IDC_DBG_INTR, IDC_DBG_AHCI, IDC_DBG_XHCI,
                               IDC_DBG_EXITS, IDC_DBG_VPCOUNT, IDC_DBG_GPUFLUSH, IDC_DBG_BOOT };
static const char *const dbg_names[] = { "stat", "net", "keys", "intr", "ahci", "xhci", "exits", "vpcount", "gpuflush", "boot" };
#define DBG_N ((int)(sizeof dbg_ids / sizeof dbg_ids[0]))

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
/* Settings > Engine: the page's choices, and what they grey
 * (manager_engine.h: engine_caps() and which engine reads an option).
 * g_set_vm: the dialog's VM as it was read (its "guest-os" and "tpm"). */
static const MgrVm *g_set_vm;
static const VmItem *g_set_it;   /* and its item: ui_disk_size_state() (manager_disk_win.h) */
#include "manager_cpu.h"
static void mgd_cpu_note(HWND d, const VmItem *it);   /* manager_cpu_win.h */
static int mgd_cpu_apply(const VmItem *it, const MgrVm *was, char *out, size_t n);
static void mgd_cpu_box(HWND d, int note);
static int mgd_cpu_box_value(HWND d);
static int mgd_cpu_snaps_ok(HWND d, const VmItem *it, int max);
/* An engine switch of a VM whose Windows uses BitLocker (manager_engine.h
 * "BitLocker and engines"): its disks read, read-only and never while the
 * VM runs; a dialog when one has a BitLocker volume or one could not be
 * checked, "No" (stay) the default. 1 = go on with the switch. The engines'
 * TPM states (the TPM file, .vmgs, .vmrs, .vsenc) are never touched here. */
typedef struct { HANDLE h; } FveFile;
static int fve_pread(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    OVERLAPPED o;
    memset(&o, 0, sizeof o);
    o.Offset = (DWORD)off; o.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    return ReadFile(((FveFile *)ctx)->h, buf, n, &got, &o) && got == n;
}
/* FVE_* for one disk file (path absolute, UTF-8); -2: no such file */
static int fve_file(const char *path, char *why, size_t whyn)
{
    wchar_t w[MAX_PATH * 2];
    u2w(path, w, MAX_PATH * 2);
    if (GetFileAttributesW(w) == INVALID_FILE_ATTRIBUTES) return -2;
    /* FILE_SHARE_READ only: a disk someone has open for writing (a VM) is not opened */
    FveFile f = { CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL) };
    if (f.h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        snprintf(why, whyn, e == ERROR_SHARING_VIOLATION ? "it is in use" : "it cannot be opened (error %lu)", (unsigned long)e);
        return FVE_UNKNOWN;
    }
    LARGE_INTEGER sz;
    int k;
    if (!GetFileSizeEx(f.h, &sz)) { snprintf(why, whyn, "its size cannot be read"); k = FVE_UNKNOWN; }
    else {
        ImgSrc src = { fve_pread, &f, (uint64_t)sz.QuadPart };
        k = mgr_fve_image(&src, why, whyn);
    }
    CloseHandle(f.h);
    return k;
}
static int engine_switch_ok(HWND d, const VmItem *it, int to)
{
    int from = mgr_vm_engine(&it->vm);
    char dir8[MGR_PATH * 3], list[MGR_DISKS + 2][MGR_PATH * 3], why[400] = "", bad[MGR_PATH * 3] = "", text[2048];
    int n = 0, found = 0, unknown = 0;
    w2u(it->dir, dir8, sizeof dir8);
    if (run_find(it->dir) >= 0 || (svc_query(it) >= 0 && svc_query(it) != SERVICE_STOPPED)) {
        unknown = 1;
        snprintf(why, sizeof why, "the VM is running");
        snprintf(bad, sizeof bad, "%s", it->vm.hda[0] ? it->vm.hda : "(none)");
    } else {
        const char *names[MGR_DISKS + 1];
        int k = 0;
        if (it->vm.hda[0]) names[k++] = it->vm.hda;
        for (int i = 0; i < it->vm.ndisk && k < MGR_DISKS + 1; i++) if (!it->vm.disk[i].cdrom) names[k++] = it->vm.disk[i].file;
        for (int i = 0; i < k; i++)
            if (mgr_path_abs(names[i]) ? mgr_copy(list[n], sizeof list[n], names[i]) : mgr_join(dir8, names[i], list[n], sizeof list[n])) n++;
        char src[MGR_PATH * 3], vhd[MGR_PATH * 3], e[300];
        /* the HCS engine's own copy of a VDI or raw disk (hcs_disk_plan()) holds what Windows last wrote under HCS */
        if (from == ENGINE_HCS && n < MGR_DISKS + 2 && mgr_hcs_disk(&it->vm, dir8, src, sizeof src, vhd, sizeof vhd, e, sizeof e) == HCS_DISK_CONVERT)
            mgr_copy(list[n++], sizeof list[0], vhd);
        for (int i = 0; i < n && !found; i++) {
            char w1[300] = "";
            int r = fve_file(list[i], w1, sizeof w1);
            if (r == FVE_FOUND) { found = 1; snprintf(bad, sizeof bad, "%s", list[i]); }
            else if (r == FVE_UNKNOWN && !unknown) { unknown = 1; snprintf(why, sizeof why, "%s", w1); snprintf(bad, sizeof bad, "%s", list[i]); }
        }
    }
    if (!found && !unknown) return 1;
    mgr_fve_text(found, bad, why, engine_desc(from), engine_desc(to), text, sizeof text);
    return ask(d, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2, "%s", text) == IDYES;
}

static void settings_engine_cfg(HWND d, EngineCfg *c)
{
    int os = (int)SendDlgItemMessageW(d, IDC_GEN_OS, CB_GETCURSEL, 0, 0);
    c->engine = SendDlgItemMessageW(d, IDC_ENGINE, CB_GETCURSEL, 0, 0) == 1 ? ENGINE_HCS : ENGINE_NATIVE;
    c->gpu = SendDlgItemMessageW(d, IDC_GPU, CB_GETCURSEL, 0, 0) == 1 ? GPU_PARTITION : GPU_NONE;
    c->guest_os = mgr_guest_os_of(g_set_vm ? mgr_other_get(g_set_vm, "guest-os") : NULL, os >= 0 && os < MGR_OS_N ? mgr_os_ids[os] : "");
}
/* engine_changed: the Engine box was changed, so the TPM box shows that
 * engine's answer for the VM's "tpm" line */
static void settings_engine(HWND d, int engine_changed)
{
    EngineCfg c;
    MgrEngineUi u;
    settings_engine_cfg(d, &c);
    mgr_engine_ui(&c, &u);
    if (!u.on[MUI_GPU] && c.gpu == GPU_PARTITION) { SendDlgItemMessageW(d, IDC_GPU, CB_SETCURSEL, 0, 0); c.gpu = GPU_NONE; mgr_engine_ui(&c, &u); }
    EnableWindow(GetDlgItem(d, IDC_GPU), u.on[MUI_GPU]);
    ShowWindow(GetDlgItem(d, IDC_GPU_SHIELD), u.on[MUI_GPU] && IsWindowVisible(GetDlgItem(d, IDC_GPU)) ? SW_SHOWNA : SW_HIDE);
    char t[400];
    if (u.on[MUI_GPU]) snprintf(t, sizeof t, "A partition of this computer's GPU needs administrator rights: Windows asks once at each start of "
                                             "this VM, and the manager itself stays as it is.");
    else snprintf(t, sizeof t, "GPU partition: %s.", u.why[MUI_GPU]);
    set_text8(d, IDC_GPU_NOTE, t);
    EnableWindow(GetDlgItem(d, IDC_HCS_SB), u.on[MUI_SECURE_BOOT]);
    set_text8(d, IDC_HCS_SB_WHY, u.why[MUI_SECURE_BOOT] ? u.why[MUI_SECURE_BOOT] : "");
    if (engine_changed && g_set_vm) {
        char tb[MGR_PATH];
        int on = c.engine == ENGINE_HCS ? hcs_tpm_wanted(g_set_vm->tpm[0] != 0, !strcmp(g_set_vm->tpm, "none"), c.guest_os)
                                        : mgr_tpm_file(g_set_vm, tb, sizeof tb) != NULL;
        CheckDlgButton(d, IDC_TPM, on ? BST_CHECKED : BST_UNCHECKED);
    }
    int tpm = IsDlgButtonChecked(d, IDC_TPM) == BST_CHECKED;
    EnableWindow(GetDlgItem(d, IDC_TPMFILE), tpm && u.on[MUI_TPM_FILE]);
    EnableWindow(GetDlgItem(d, IDC_TPMPROTECT), tpm && u.on[MUI_TPM_FILE]);
    set_text8(d, IDC_TPM_WHY, u.why[MUI_TPM_FILE] ? u.why[MUI_TPM_FILE] : "");
    static const int native_ids[] = { IDC_GPU3D, IDC_SHARELIST, IDC_SHARE_ADD, IDC_USBLIST, IDC_USB_ADD };
    for (size_t i = 0; i < sizeof native_ids / sizeof native_ids[0]; i++)
        EnableWindow(GetDlgItem(d, native_ids[i]), u.on[MUI_NATIVE_DEVICES]);   /* their values stay as they are */
    EnableWindow(GetDlgItem(d, IDC_AUDIO), u.on[MUI_AUDIO]);
    EnableWindow(GetDlgItem(d, IDC_MIC), u.on[MUI_AUDIO] && IsDlgButtonChecked(d, IDC_AUDIO));   /* the sound card's input */
    EnableWindow(GetDlgItem(d, IDC_MONITORS), u.on[MUI_NATIVE_DEVICES] && SendDlgItemMessageW(d, IDC_VGA, CB_GETCURSEL, 0, 0) != 1);   /* Standard VGA has one */
    static char lim[2048];
    if (!mgr_engine_limits(&c, lim, sizeof lim)) lim[0] = 0;
    if (u.why[MUI_NATIVE_DEVICES]) {
        size_t l = strlen(lim);
        snprintf(lim + l, sizeof lim - l, "%s%s", l ? "\r\n" : "", u.why[MUI_NATIVE_DEVICES]);
    }
    if (u.why[MUI_NET]) {
        size_t l = strlen(lim);
        snprintf(lim + l, sizeof lim - l, "%s%s", l ? "\r\n" : "", u.why[MUI_NET]);
    }
    set_text8(d, IDC_ENGINE_LIMITS, lim[0] ? lim : "(nothing)");
    /* the Network page's note: the engine's own network */
    static char net_native[700];
    if (!net_native[0]) GetDlgItemTextA(d, 3400, net_native, sizeof net_native);
    set_text8(d, 3400, u.why[MUI_NET] ? u.why[MUI_NET] : net_native);
    mgd_cpu_box(d, 0);
}
static void settings_enable(HWND d)
{
    int uefi = SendDlgItemMessageW(d, IDC_FIRMWARE, CB_GETCURSEL, 0, 0) == 1;
    EnableWindow(GetDlgItem(d, IDC_OVMF), uefi);
    EnableWindow(GetDlgItem(d, IDC_OVMF_BROWSE), uefi);
    int keep = uefi && IsDlgButtonChecked(d, IDC_KEEPVARS) == BST_CHECKED;
    EnableWindow(GetDlgItem(d, IDC_KEEPVARS), uefi);
    EnableWindow(GetDlgItem(d, IDC_BIOSVARS), keep);
    EnableWindow(GetDlgItem(d, IDC_BIOSVARS_BROWSE), keep);
    settings_engine(d, 0);   /* the TPM's file and encryption: the native engine's */
    EnableWindow(GetDlgItem(d, IDC_TOOLSFILE), IsDlgButtonChecked(d, IDC_TOOLS));
    EnableWindow(GetDlgItem(d, IDC_TOOLS_BROWSE), IsDlgButtonChecked(d, IDC_TOOLS));
    EnableWindow(GetDlgItem(d, IDC_AGENTDIR), IsDlgButtonChecked(d, IDC_AGENTFILES));
    EnableWindow(GetDlgItem(d, IDC_AGENTDIR_BROWSE), IsDlgButtonChecked(d, IDC_AGENTFILES));
    int ctl = IsDlgButtonChecked(d, IDC_CONTROL);
    EnableWindow(GetDlgItem(d, IDC_CTL_PORT), ctl);
    EnableWindow(GetDlgItem(d, IDC_CTL_TOKEN), ctl);
    EnableWindow(GetDlgItem(d, IDC_CTL_NEW), ctl);
    ui_vnc_enable(d);
}

/* Settings' "Host key" (vslop -host-key, 0.4.3): ui_vmwin.h's keys; the
 * first, Right Ctrl, is the default and not written */
#include "ui_vmwin.h"

/* Settings' "Closing the window" (vslop -close): the first is the default, not written */
static const char *const close_values[4] = { "ask", "background", "shutdown", "poweroff" };
static const wchar_t *const close_labels[4] = {
    L"Ask (default)", L"Keep the VM running in the background", L"Shut down the guest (power button)", L"Turn the VM off at once" };

/* Settings' "Boot disk controller" (vslop -hd-bus): the first is the default, not written */
/* System > Guest CPU priority: vm.cfg "priority" (vslop -priority,
 * src/core/cpu_prio.h). Automatic writes no line (vslop's default); a value
 * this manager does not know (a newer vslop's) is shown as it is and kept. */
#define PRIO_N 7
static const char *const prio_values[PRIO_N] = { NULL, "normal", "above", "highest", "critical", "mmcss", "high" };
static const wchar_t *const prio_labels[PRIO_N] = {
    L"Automatic (default)", L"Normal", L"Above normal", L"Highest", L"Time critical", L"Multimedia (MMCSS)", L"High (whole process)" };
#define HDBUS_N 5
static const char *const hdbus_values[HDBUS_N] = { NULL, "ide", "ahci", "virtio", "nvme" };
static const wchar_t *const hdbus_labels[HDBUS_N] = {
    L"Default (SATA with UEFI, else IDE)", L"IDE", L"SATA (AHCI)", L"virtio-blk (fastest; Windows: viostor first)",
    L"NVMe (Windows 10/11 and Linux have the driver)" };

/* Settings' "On a crash" (vslop -on-crash): the first is vslop's default
 * (stop with a window or control port, else exit), not written */
static const char *const oncrash_values[3] = { NULL, "stop", "exit" };
static const wchar_t *const oncrash_labels[3] = {
    L"Default", L"Stop: keep it for inspection", L"Exit vslop" };

/* vslop -create for a new disk at full (UTF-8 path), gb GB, its window
 * over owner. 1 = made; 0 = not (err says why, "" after Cancel) */
static int create_disk_file(HWND owner, const char *full8, unsigned gb, char *err, size_t errn)
{
    char mb[32], exe8[WPATH];
    wchar_t wf[WPATH];
    u2w(full8, wf, WPATH);
    if (file_exists_w(wf)) { snprintf(err, errn, "%s exists already.", full8); return 0; }
    snprintf(mb, sizeof mb, "%u", gb * 1024u);
    w2u(g_vslop, exe8, sizeof exe8);
    const char *args[] = { exe8, "-create", full8, mb };
    static wchar_t cmd[8192];
    static char out[4096];
    long code = build_cmdline(args, 4, cmd, 8192) ? create_disk_run(owner, cmd, gb, out, sizeof out) : -1;
    if (code != 0 || !file_exists_w(wf)) {
        if (code == MGR_JOB_CANCELLED) err[0] = 0;
        else snprintf(err, errn, "Creating the disk failed (vslop -create, exit code %ld):\n%s", code, out);
        DeleteFileW(wf);
        return 0;
    }
    return 1;
}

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

static void disk_size_dialog(HWND d, const VmItem *it, const char *file);   /* manager_vmops_win.h */
/* Settings > Storage removed a disk the VM's snapshots hold (0.7): ask
 * whether its snapshots go (merged into the disk's file, which then holds
 * the disk as it is now) or stay set aside in snapshots.cfg, and run
 * `vslop -snapshot DIR detach-disk PATH merge|keep` before vm.cfg is saved
 * - so the two always agree. 0 = cancelled or refused: nothing is saved
 * (a disk detached before a later one was refused stays detached; vm.cfg
 * still names it, and vslop starts it read-only until it is removed). */
static wchar_t g_sn_vslop[WPATH];   /* (tentative: manager_snap_win.h defines it) */
#define MGR_SNAP_DISKS 9            /* disk/disk_snap.h DSNAP_MAX_DISKS */
static int g_st_detach_answer;   /* --selftest: IDYES = merge; 0: the default button (keep) */
static wchar_t g_st_detach_cmd[8192];
static int settings_detach_disks(HWND d, const VmItem *it, const MgrVm *nv)
{
    wchar_t sp[WPATH];
    join_w(sp, it->dir, L"snapshots.cfg");
    size_t n = 0;
    char *b = read_file_w(sp, 512 * 1024, &n);
    if (!b) return 1;   /* no snapshots */
    static char sd[MGR_SNAP_DISKS][MGR_PATH];
    int ns = mgr_snap_disks(b, n, sd, MGR_SNAP_DISKS);
    free(b);
    const char *was[MGR_DISKS + 1], *now[MGR_DISKS + 1];
    int nw = mgr_rw_disks(&it->vm, was, MGR_DISKS + 1), nn = mgr_rw_disks(nv, now, MGR_DISKS + 1);
    for (int i = 0; i < nw; i++) {
        char fw[MGR_PATH], f2[MGR_PATH];
        if (!full_path8(it->dir8, was[i], fw, sizeof fw)) continue;
        int kept = 0, snap = 0;
        for (int k = 0; k < nn && !kept; k++) kept = full_path8(it->dir8, now[k], f2, sizeof f2) && !_stricmp(fw, f2);
        for (int k = 0; k < ns && !snap && !kept; k++) snap = full_path8(it->dir8, sd[k], f2, sizeof f2) && !_stricmp(fw, f2);
        if (kept || !snap) continue;
        int r = g_selftest && g_st_detach_answer ? g_st_detach_answer :
                ask(d, MB_YESNOCANCEL | MB_DEFBUTTON2 | MB_ICONQUESTION,
                    "The disk %s is in this VM's snapshots.\n\n"
                    "Yes: delete its snapshots. Its layers are merged into %s, which then holds the disk as it is now; "
                    "the other disks keep their snapshots. This can take a while for a large disk.\n\n"
                    "No: keep its snapshots, set aside in snapshots.cfg. The other disks keep running and restoring as before; "
                    "%s stays as it was at its first snapshot (vslop -snapshot can merge them later).\n\n"
                    "Cancel: do not remove the disk.", imp_base(was[i]), imp_base(was[i]), imp_base(was[i]));
        if (r == IDCANCEL) return 0;
        int merge = r == IDYES;
        char exe8[WPATH], dir8[WPATH], out[8192];
        static wchar_t cmd[8192];
        w2u(g_sn_vslop[0] ? g_sn_vslop : g_vslop, exe8, sizeof exe8);
        w2u(it->dir, dir8, sizeof dir8);
        const char *a[] = { exe8, "-snapshot", dir8, "detach-disk", fw, merge ? "merge" : "keep" };
        if (!build_cmdline(a, 6, cmd, 8192)) { ask(d, MB_OK | MB_ICONERROR, "The command line is too long."); return 0; }
        wcscpy(g_st_detach_cmd, cmd);
        wchar_t exe[WPATH];
        wcscpy(exe, g_sn_vslop[0] ? g_sn_vslop : g_vslop);
        long code = mgr_job_run(d, exe, cmd, merge ? "Merging the disk's snapshots into it..." : "Setting the disk's snapshots aside...", out, sizeof out);
        if (code != 0) {
            ask(d, MB_OK | MB_ICONWARNING, "The disk was not removed: its snapshots could not be %s.\n\n%s", merge ? "merged" : "set aside",
                code == MGR_JOB_CANCELLED ? "Cancelled (vslop -snapshot VM repair finishes an interrupted merge)." : out[0] ? out : "vslop -snapshot failed.");
            return 0;
        }
    }
    return 1;
}
static void mem_now_fresh(const VmItem *it, MgrVm *v);
static INT_PTR CALLBACK settings_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    /* it = &item, the window's own copy: g_vms is freed by every list_refresh(),
     * which can run while the window is open (WM_ACTIVATEAPP, the self-test) */
    static VmItem item, *it = &item;
    switch (m) {
    case WM_INITDIALOG: {
        item = *(const VmItem *)l;
        MgrVm *vm = &it->vm;
        wchar_t title[MGR_NAME + 32], nm[MGR_NAME];
        u2w(vm->name[0] ? vm->name : "VM", nm, MGR_NAME);
        _snwprintf(title, MGR_NAME + 32, L"Settings: %ls", nm);
        title[MGR_NAME + 31] = 0;
        SetWindowTextW(d, title);
        ui_pages_init(d);
        /* General */
        set_text8(d, IDC_GEN_NAME, vm->name[0] ? vm->name : it->dir8);
        for (int i = 0; i < MGR_OS_N; i++) { wchar_t t[64]; u2w(mgr_os_names[i], t, 64); SendDlgItemMessageW(d, IDC_GEN_OS, CB_ADDSTRING, 0, (LPARAM)t); }
        SendDlgItemMessageW(d, IDC_GEN_OS, CB_SETCURSEL, (WPARAM)mgr_os_index(vm->os), 0);
        set_text8(d, IDC_GEN_NOTE, vm->desc);
        lbl_settings_init(d, vm);
        /* System */
        if (vm->ram_mb) SetDlgItemInt(d, IDC_RAM, vm->ram_mb, FALSE);
        { const char *mx = mgr_other_get(vm, "mem-max"); set_text8(d, IDC_MEM_MAX, mx ? mx : ""); }
        SetDlgItemInt(d, IDC_CPUS, vm->cpus ? (UINT)vm->cpus : 1, FALSE);
        SendDlgItemMessageW(d, IDC_FIRMWARE, CB_ADDSTRING, 0, (LPARAM)L"Built-in BIOS");
        SendDlgItemMessageW(d, IDC_FIRMWARE, CB_ADDSTRING, 0, (LPARAM)L"UEFI (OVMF firmware)");
        SendDlgItemMessageW(d, IDC_FIRMWARE, CB_SETCURSEL, vm->bios[0] ? 1 : 0, 0);
        set_text8(d, IDC_OVMF, vm->bios[0] ? vm->bios : g_set.ovmf);
        set_text8(d, IDC_BOOT, vm->boot);
        CheckDlgButton(d, IDC_USB, vm->usb ? BST_CHECKED : BST_UNCHECKED);
        g_set_vm = vm;
        g_set_it = it;
        {   /* Engine (0.7.0): engine_desc() names them; the GPU's shield (an elevation prompt at start) */
            MgrEngineSel es;
            mgr_engine_sel(vm, &es);
            wchar_t t[96];
            _snwprintf(t, 95, L"%hs (default)", engine_desc(ENGINE_NATIVE)); t[95] = 0;
            SendDlgItemMessageW(d, IDC_ENGINE, CB_ADDSTRING, 0, (LPARAM)t);
            _snwprintf(t, 95, L"%hs", engine_desc(ENGINE_HCS)); t[95] = 0;
            SendDlgItemMessageW(d, IDC_ENGINE, CB_ADDSTRING, 0, (LPARAM)t);
            SendDlgItemMessageW(d, IDC_ENGINE, CB_SETCURSEL, es.engine == ENGINE_HCS, 0);
            SendDlgItemMessageW(d, IDC_GPU, CB_ADDSTRING, 0, (LPARAM)L"None (default)");
            SendDlgItemMessageW(d, IDC_GPU, CB_ADDSTRING, 0, (LPARAM)L"A partition of this computer's GPU (needs administrator)");
            SendDlgItemMessageW(d, IDC_GPU, CB_SETCURSEL, es.gpu == GPU_PARTITION, 0);
            CheckDlgButton(d, IDC_HCS_SB, es.secure_boot ? BST_CHECKED : BST_UNCHECKED);
            HICON sh = (HICON)LoadImageW(NULL, IDI_SHIELD, IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED);
            if (sh) SendDlgItemMessageW(d, IDC_GPU_SHIELD, STM_SETICON, (WPARAM)sh, 0);
            SendDlgItemMessageW(d, IDC_HCS_CERT_CREATE, BCM_SETSHIELD, 0, TRUE);
        }
        {   /* the TPM vslop gives it: "tpm =", or the default DISK.tpm (UEFI and a disk); HCS: its vTPM */
            char tb[MGR_PATH];
            const char *tf = mgr_tpm_file(vm, tb, sizeof tb);
            CheckDlgButton(d, IDC_TPM, tf ? BST_CHECKED : BST_UNCHECKED);
            if (mgr_vm_engine(vm) == ENGINE_HCS) { MgrEngineSel es; mgr_engine_sel(vm, &es); CheckDlgButton(d, IDC_TPM, es.tpm ? BST_CHECKED : BST_UNCHECKED); }
            set_text8(d, IDC_TPMFILE, tf ? tf : "tpm.state");
            const char *tp = mgr_other_get(vm, "tpm-protect");   /* -tpm-protect user: ticked; none or absent: not */
            CheckDlgButton(d, IDC_TPMPROTECT, tp && !strcmp(tp, "user") ? BST_CHECKED : BST_UNCHECKED);
        }
        CheckDlgButton(d, IDC_NESTED, vm->nested ? BST_CHECKED : BST_UNCHECKED);
        SendDlgItemMessageW(d, IDC_KBD, CB_ADDSTRING, 0, (LPARAM)L"US");
        SendDlgItemMessageW(d, IDC_KBD, CB_ADDSTRING, 0, (LPARAM)L"Finnish / Swedish");
        SendDlgItemMessageW(d, IDC_KBD, CB_SETCURSEL, strcmp(vm->kbd, "us") != 0, 0);   /* empty: vslop's default, fi */
        CheckDlgButton(d, IDC_CONTROL, vm->control_port ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemInt(d, IDC_CTL_PORT, vm->control_port ? (UINT)vm->control_port : 5555, FALSE);
        if (vm->control_token[0]) set_text8(d, IDC_CTL_TOKEN, vm->control_token);
        else { char t[40]; new_token(t, sizeof t); set_text8(d, IDC_CTL_TOKEN, t); }
        /* Storage, Network, Shared folders: lists edited in place, written back on OK */
        {
            static const wchar_t *const dn[] = { L"Drive", L"File", L"Controller", L"Access" };
            static const int dw[] = { 52, 150, 62, 46 };
            ui_lv_columns(d, IDC_DISKS, dn, dw, 4);
            ui_drives_load(vm);
            static const wchar_t *const nn[] = { L"Card", L"Model", L"Guest address", L"This computer", L"Network" };
            static const int nw[] = { 26, 60, 58, 64, 70 };
            ui_lv_columns(d, IDC_NICS, nn, nw, 5);
            g_nnic = 0;
            if (vm->net[0]) { snprintf(g_nic[g_nnic++], MGR_NET, "%s", vm->net); for (int i = 0; i < vm->nnic; i++) snprintf(g_nic[g_nnic++], MGR_NET, "%s", vm->nic[i]); }
            static const wchar_t *const sn[] = { L"Name", L"Folder", L"Access", L"Owner (Linux)" };
            static const int sw[] = { 56, 150, 50, 50 };
            ui_lv_columns(d, IDC_SHARELIST, sn, sw, 4);
            g_nshr = 0;
            for (int i = 0; i < vm->nshare; i++) if (mgr_share_parse(vm->share[i], &g_shr[g_nshr])) g_nshr++;
            ui_usb_init(d, it);
        }
        for (int i = 0; i < DBG_N; i++) {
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
            for (int k = 0; k < HDBUS_N; k++) SendDlgItemMessageW(d, IDC_HDBUS, CB_ADDSTRING, 0, (LPARAM)hdbus_labels[k]);
            int hk = 0;
            for (int k = 1; k < HDBUS_N; k++) if (hb && (!strcmp(hb, hdbus_values[k]) || (k == 2 && !strcmp(hb, "sata")))) hk = k;
            SendDlgItemMessageW(d, IDC_HDBUS, CB_SETCURSEL, hk, 0);
            const char *oc = mgr_other_get(vm, "on-crash");
            for (int k = 0; k < 3; k++) SendDlgItemMessageW(d, IDC_ONCRASH, CB_ADDSTRING, 0, (LPARAM)oncrash_labels[k]);
            int ok_ = 0;
            for (int k = 1; k < 3; k++) if (oc && !strcmp(oc, oncrash_values[k])) ok_ = k;
            SendDlgItemMessageW(d, IDC_ONCRASH, CB_SETCURSEL, ok_, 0);
            CheckDlgButton(d, IDC_VINPUT, mgr_other_get(vm, "virtio-input") ? BST_CHECKED : BST_UNCHECKED);
            { const char *g3 = mgr_other_get(vm, "gpu3d");      /* -gpu3d on: ticked; off (the default) or absent: not */
              CheckDlgButton(d, IDC_GPU3D, g3 && !strcmp(g3, "on") ? BST_CHECKED : BST_UNCHECKED); }
            { const char *au = mgr_other_get(vm, "audio");
              CheckDlgButton(d, IDC_AUDIO, au && strcmp(au, "off") ? BST_CHECKED : BST_UNCHECKED);
              const char *mi = mgr_other_get(vm, "mic");          /* on or tone: ticked; off or absent: not */
              CheckDlgButton(d, IDC_MIC, mi && strcmp(mi, "off") ? BST_CHECKED : BST_UNCHECKED); }
            { const char *mp = mgr_other_get(vm, "mem-pages");   /* -mem-pages: large or auto = on */
              CheckDlgButton(d, IDC_MEMPAGES, mp && (!strcmp(mp, "large") || !strcmp(mp, "auto")) ? BST_CHECKED : BST_UNCHECKED); }
            { const char *rt = mgr_other_get(vm, "rtc");          /* -rtc local; anything else is vslop's UTC */
              CheckDlgButton(d, IDC_RTC_LOCAL, rt && !strcmp(rt, "local") ? BST_CHECKED : BST_UNCHECKED); }
            { const char *hv = mgr_other_get(vm, "hyperv");      /* -hyperv: on or a list = ticked; off by default */
              CheckDlgButton(d, IDC_HYPERV, hv && strcmp(hv, "off") ? BST_CHECKED : BST_UNCHECKED); }
            CheckDlgButton(d, IDC_AGENTFILES, mgr_agent_files_on(mgr_other_get(vm, "agent-files")) ? BST_CHECKED : BST_UNCHECKED);
            { const char *ad = mgr_other_get(vm, "agent-dir"); set_text8(d, IDC_AGENTDIR, ad ? ad : ""); }
            CheckDlgButton(d, IDC_X2APIC, mgr_x2apic_on(vm) ? BST_CHECKED : BST_UNCHECKED);   /* on by default */
            {   /* priority: one of prio_values[]; another value shown as it is (kept on save) */
                const char *pv = mgr_other_get(vm, "priority");
                for (int k = 0; k < PRIO_N; k++) SendDlgItemMessageW(d, IDC_PRIORITY, CB_ADDSTRING, 0, (LPARAM)prio_labels[k]);
                int pk = 0;
                for (int k = 1; k < PRIO_N; k++) if (pv && !strcmp(pv, prio_values[k])) pk = k;
                if (pv && !pk && strcmp(pv, "auto")) {
                    wchar_t w[64];
                    if (!MultiByteToWideChar(CP_UTF8, 0, pv, -1, w, 64)) wcscpy(w, L"?");
                    SendDlgItemMessageW(d, IDC_PRIORITY, CB_ADDSTRING, 0, (LPARAM)w);
                    pk = PRIO_N;
                }
                SendDlgItemMessageW(d, IDC_PRIORITY, CB_SETCURSEL, pk, 0);
                const char *cl = mgr_other_get(vm, "cpu-limit");
                set_text8(d, IDC_CPULIMIT, cl ? cl : "");
                CheckDlgButton(d, IDC_CPUMAX, mgr_other_get(vm, "max-cpus") ? BST_CHECKED : BST_UNCHECKED);
                mgd_cpu_note(d, it);
            }
            SendDlgItemMessageW(d, IDC_VGA, CB_ADDSTRING, 0, (LPARAM)L"virtio-vga (default)");
            SendDlgItemMessageW(d, IDC_VGA, CB_ADDSTRING, 0, (LPARAM)L"Standard VGA only");
            SendDlgItemMessageW(d, IDC_VGA, CB_SETCURSEL, vga && !strcmp(vga, "std"), 0);
            {   /* -monitors: 1-4; with Standard VGA there is one (greyed) */
                static const wchar_t *const ml[4] = { L"1", L"2", L"3", L"4" };
                for (int k = 0; k < 4; k++) SendDlgItemMessageW(d, IDC_MONITORS, CB_ADDSTRING, 0, (LPARAM)ml[k]);
                SendDlgItemMessageW(d, IDC_MONITORS, CB_SETCURSEL, mgr_monitors_sel(mgr_other_get(vm, "monitors")), 0);
            }
            CheckDlgButton(d, IDC_HEADLESS, disp && !strcmp(disp, "none") ? BST_CHECKED : BST_UNCHECKED);
            { const char *mn = mgr_other_get(vm, "menu");   /* -menu always: the VM window's menu bar stays */
              CheckDlgButton(d, IDC_MENU_ALWAYS, mn && !strcmp(mn, "always") ? BST_CHECKED : BST_UNCHECKED); }
            {   /* host-key: one of ui_hostkey_defs[]; another value (a newer vslop's) shown as it is, and kept */
                const char *hkv = mgr_other_get(vm, "host-key");
                int hsel = 0, nh = 0;
                for (int k = 0; k < UI_HOSTKEY_NDEFS; k++, nh++) {
                    wchar_t lb[96];
                    const char *o = ui_hostkey_defs[k].opt;
                    _snwprintf(lb, 95, L"%hs%ls", ui_hostkey_defs[k].name,
                               k == 0 ? L" (default)" : !strcmp(o, "menu") ? L" (the context-menu key)"
                               : !strcmp(o, "ralt") ? L" (AltGr)" : !strcmp(o, "win") ? L" (no laptop Right Ctrl needed)"
                               : ui_hostkey_defs[k].sdl2 ? L" (both held)"
                               : ui_hostkey_defs[k].typing ? L" (not advised: capitals run shortcuts)" : L"");
                    lb[95] = 0;
                    SendDlgItemMessageW(d, IDC_HOSTKEY, CB_ADDSTRING, 0, (LPARAM)lb);
                    if (hkv && !_stricmp(hkv, ui_hostkey_defs[k].opt)) hsel = k;
                }
                if (hkv && *hkv && !hsel && _stricmp(hkv, ui_hostkey_defs[0].opt)) {
                    wchar_t lb[80];
                    _snwprintf(lb, 79, L"%hs", hkv);
                    lb[79] = 0;
                    SendDlgItemMessageW(d, IDC_HOSTKEY, CB_ADDSTRING, 0, (LPARAM)lb);
                    hsel = nh;
                }
                SendDlgItemMessageW(d, IDC_HOSTKEY, CB_SETCURSEL, hsel, 0);
            }
            set_text8(d, IDC_UUID, uu ? uu : "");
            CheckDlgButton(d, IDC_TOOLS, gt ? BST_CHECKED : BST_UNCHECKED);
            char td[MGR_PATH];
            tools_default(td, sizeof td);
            set_text8(d, IDC_TOOLSFILE, gt && *gt ? gt : td);
            const char *bv = mgr_other_get(vm, "bios-vars");   /* 0.6.5: off = none, the file name offered */
            CheckDlgButton(d, IDC_KEEPVARS, bv && *bv ? BST_CHECKED : BST_UNCHECKED);
            set_text8(d, IDC_BIOSVARS, bv && *bv ? bv : MGR_VARS_FILE);
        }
        {   /* VNC */
            MgrVnc x;
            int on = vm->vnc[0] && mgr_vnc_parse(vm->vnc, &x);
            CheckDlgButton(d, IDC_VNC, on ? BST_CHECKED : BST_UNCHECKED);
            SetDlgItemInt(d, IDC_VNC_PORT, on ? (UINT)x.port : 5901, FALSE);
            CheckDlgButton(d, IDC_VNC_ALL, on && x.addr[0] && strncmp(x.addr, "127.", 4) ? BST_CHECKED : BST_UNCHECKED);
            set_text8(d, IDC_VNC_PW, on ? x.password : "");
        }
        ui_drives_show(d);
        ui_nics_show(d);
        ui_shares_show(d);
        settings_enable(d);
        ui_set_page(d, PG_GENERAL);
        return TRUE;
    }
    case WM_MEASUREITEM:
        if (w == IDC_PAGES) { ui_pages_measure(d, (MEASUREITEMSTRUCT *)l); SetWindowLongPtrW(d, DWLP_MSGRESULT, TRUE); return TRUE; }
        break;
    case WM_DRAWITEM:
        if (w == IDC_PAGES) { ui_pages_draw((DRAWITEMSTRUCT *)l); SetWindowLongPtrW(d, DWLP_MSGRESULT, TRUE); return TRUE; }
        break;
    case WM_CTLCOLORSTATIC:
        if ((HWND)l == GetDlgItem(d, IDC_PAGE_TITLE)) { SetTextColor((HDC)w, RGB(0x1E, 0x24, 0x2C)); SetBkMode((HDC)w, TRANSPARENT); return (INT_PTR)GetSysColorBrush(COLOR_BTNFACE); }
        break;
    case WM_NOTIFY: {
        NMHDR *h = (NMHDR *)l;
        if (h->code == LVN_ITEMCHANGED) {
            if (h->idFrom == IDC_DISKS) {
                int s = ui_lv_sel(d, IDC_DISKS);
                EnableWindow(GetDlgItem(d, IDC_DISK_EDIT), s >= 0);
                EnableWindow(GetDlgItem(d, IDC_DISK_REMOVE), s >= 0);
                ui_disk_size_state(d, s);
            }
            if (h->idFrom == IDC_NICS) { int s = ui_lv_sel(d, IDC_NICS); EnableWindow(GetDlgItem(d, IDC_NIC_EDIT), s >= 0); EnableWindow(GetDlgItem(d, IDC_NIC_REMOVE), s >= 0); }
            if (h->idFrom == IDC_SHARELIST) { int s = ui_lv_sel(d, IDC_SHARELIST); EnableWindow(GetDlgItem(d, IDC_SHARE_EDIT), s >= 0); EnableWindow(GetDlgItem(d, IDC_SHARE_REMOVE), s >= 0); }
            if (h->idFrom == IDC_USBLIST || h->idFrom == IDC_USBHOST) ui_usb_buttons(d);
        } else if (h->code == NM_DBLCLK) {
            int id = h->idFrom == IDC_DISKS ? IDC_DISK_EDIT : h->idFrom == IDC_NICS ? IDC_NIC_EDIT : h->idFrom == IDC_SHARELIST ? IDC_SHARE_EDIT : 0;
            if (id) SendMessageW(d, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), 0);
        }
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_PAGES:
            if (HIWORD(w) == LBN_SELCHANGE) {
                int pg = (int)SendDlgItemMessageW(d, IDC_PAGES, LB_GETCURSEL, 0, 0);
                ui_set_page(d, pg);
                if (pg == PG_USB && !g_usbh_read) ui_usb_refresh(d);   /* usbipd runs only when the page is looked at */
                if (pg == PG_ENGINE) settings_engine(d, 0);   /* the shield follows the page */
            }
            return TRUE;
        case IDC_USB_REFRESH: case IDC_USB_REMOVE: case IDC_USB_ADD: case IDC_USB_BIND: case IDC_USB_ATTACH: case IDC_USB_DETACH: case IDC_USB_INSTALL: case IDC_USB_MANUAL:
            ui_usb_command(d, LOWORD(w));
            return TRUE;
        case IDC_FIRMWARE: if (HIWORD(w) == CBN_SELCHANGE) settings_enable(d); return TRUE;
        case IDC_CPUMAX: mgd_cpu_box(d, 1); return TRUE;
        case IDC_CPUS: if (HIWORD(w) == EN_CHANGE) mgd_cpu_box(d, 0); return TRUE;
        case IDC_ENGINE: if (HIWORD(w) == CBN_SELCHANGE) settings_engine(d, 1); return TRUE;
        case IDC_GPU: case IDC_GEN_OS: if (HIWORD(w) == CBN_SELCHANGE) settings_engine(d, 0); return TRUE;
        case IDC_HCS_CERT_CHECK: hcs_cert_check(d); return TRUE;
        case IDC_HCS_CERT_CREATE: hcs_cert_create(d); return TRUE;
        case IDC_HDBUS: if (HIWORD(w) == CBN_SELCHANGE) ui_drives_show(d); return TRUE;
        case IDC_VGA: if (HIWORD(w) == CBN_SELCHANGE) settings_enable(d); return TRUE;   /* Standard VGA has one monitor: the Monitors box greys out */
        case IDC_TPM: case IDC_CONTROL: case IDC_TOOLS: case IDC_VNC: case IDC_KEEPVARS: case IDC_AGENTFILES: case IDC_AUDIO: settings_enable(d); return TRUE;
        case IDC_AGENTDIR_BROWSE: browse_folder(d, IDC_AGENTDIR, L"The folder for files from the guest"); return TRUE;
        case IDC_MEMPAGES_HELP: mempages_help(d); return TRUE;
        case IDC_UUID_NEW: { char u[40]; new_uuid(u, sizeof u); set_text8(d, IDC_UUID, u); return TRUE; }
        case IDC_TOOLS_BROWSE: browse_file(d, IDC_TOOLSFILE, L"CD/DVD images (*.iso)\0*.iso\0All files\0*.*\0", 0); return TRUE;
        case IDC_OVMF_BROWSE: browse_file(d, IDC_OVMF, L"Firmware (*.fd)\0*.fd\0All files\0*.*\0", 0); return TRUE;
        case IDC_BIOSVARS_BROWSE: browse_file(d, IDC_BIOSVARS, L"UEFI variables (*.fd;*.vars)\0*.fd;*.vars\0All files\0*.*\0", 1); return TRUE;
        case IDC_VNC_PW_BROWSE: browse_file(d, IDC_VNC_PW, L"Text files (*.txt)\0*.txt\0All files\0*.*\0", 0); return TRUE;
        case IDC_CTL_NEW: { char t[40]; new_token(t, sizeof t); set_text8(d, IDC_CTL_TOKEN, t); return TRUE; }
        /* Storage */
        case IDC_DISK_ADD: case IDC_CD_ADD: case IDC_DISK_CREATE: {
            int cd = LOWORD(w) == IDC_CD_ADD, create = LOWORD(w) == IDC_DISK_CREATE;
            int have_hda = 0, have_cd = 0;
            for (int i = 0; i < g_ndrv; i++) { have_hda |= g_drv[i].role == DR_HDA; have_cd |= g_drv[i].role == DR_CD; }
            UiDiskEdit e;
            memset(&e, 0, sizeof e);
            e.mode = cd ? 1 : create ? 2 : 0;
            e.role = cd ? (have_cd ? DR_EXTRA : DR_CD) : (have_hda ? DR_EXTRA : DR_HDA);
            e.hdbus = (int)SendDlgItemMessageW(d, IDC_HDBUS, CB_GETCURSEL, 0, 0);
            e.gb = 32;
            if (cd) snprintf(e.d.bus, sizeof e.d.bus, "%s", SendDlgItemMessageW(d, IDC_FIRMWARE, CB_GETCURSEL, 0, 0) == 1 ? "ahci" : "ide");
            e.d.cdrom = cd;
            static char create_help[300];
            if (create) {   /* disk.img, disk2.img, ... : the first name free in the VM's folder (.vdi without sparse files) */
                char note[200];
                sparse_note(it->dir, note, sizeof note);
                const char *ext = note[0] ? "vdi" : "img";
                snprintf(create_help, sizeof create_help, "%s", note[0] ? note : "A sparse raw image in the VM's folder: it grows as the guest writes.");
                e.create_help = create_help;
                for (int k = have_hda ? 2 : 1; k < 100; k++) {
                    char n[32], full[MGR_PATH];
                    wchar_t wf[WPATH];
                    if (k == 1) snprintf(n, sizeof n, "disk.%s", ext); else snprintf(n, sizeof n, "disk%d.%s", k, ext);
                    full_path8(it->dir8, n, full, sizeof full);
                    u2w(full, wf, WPATH);
                    int used = file_exists_w(wf);
                    for (int i = 0; i < g_ndrv; i++) used |= !strcmp(g_drv[i].d.file, n);
                    if (!used) { snprintf(e.d.file, sizeof e.d.file, "%s", n); break; }
                }
            }
            if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_DISK), d, ui_disk_proc, (LPARAM)&e) != IDOK) return TRUE;
            if (create) {
                char full[MGR_PATH], err[4500] = "";
                int have = full_path8(it->dir8, e.d.file, full, sizeof full);
                if (!have || !create_disk_file(d, full, e.gb, err, sizeof err)) {
                    if (!have || err[0]) ask(d, MB_OK | MB_ICONERROR, "%s", have ? err : "The path is too long.");
                    return TRUE;
                }
            }
            if (e.role == DR_HDA) SendDlgItemMessageW(d, IDC_HDBUS, CB_SETCURSEL, (WPARAM)e.hdbus, 0);
            UiDrive *x = &g_drv[g_ndrv++];
            x->role = e.role;
            x->d = e.d;
            if (x->role != DR_EXTRA) x->d.bus[0] = 0;
            /* the boot disk and CD first, as vslop numbers them */
            for (int i = g_ndrv - 1; i > 0 && g_drv[i].role < g_drv[i - 1].role; i--) { UiDrive t = g_drv[i]; g_drv[i] = g_drv[i - 1]; g_drv[i - 1] = t; }
            ui_drives_show(d);
            return TRUE;
        }
        case IDC_DISK_EDIT: {
            int s = ui_lv_sel(d, IDC_DISKS);
            if (s < 0 || s >= g_ndrv) return TRUE;
            UiDiskEdit e;
            memset(&e, 0, sizeof e);
            e.role = g_drv[s].role;
            e.mode = g_drv[s].d.cdrom ? 1 : 0;
            e.d = g_drv[s].d;
            e.hdbus = (int)SendDlgItemMessageW(d, IDC_HDBUS, CB_GETCURSEL, 0, 0);
            if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_DISK), d, ui_disk_proc, (LPARAM)&e) != IDOK) return TRUE;
            g_drv[s].d = e.d;
            if (e.role != DR_EXTRA) g_drv[s].d.bus[0] = 0;
            if (e.role == DR_HDA) SendDlgItemMessageW(d, IDC_HDBUS, CB_SETCURSEL, (WPARAM)e.hdbus, 0);
            ui_drives_show(d);
            return TRUE;
        }
        case IDC_DISK_SIZE: {
            int s = ui_lv_sel(d, IDC_DISKS);
            if (s >= 0 && s < g_ndrv && !g_drv[s].d.cdrom) disk_size_dialog(d, it, g_drv[s].d.file);
            return TRUE;
        }
        case IDC_DISK_REMOVE: {
            int s = ui_lv_sel(d, IDC_DISKS);
            if (s < 0 || s >= g_ndrv) return TRUE;
            memmove(&g_drv[s], &g_drv[s + 1], (size_t)(g_ndrv - s - 1) * sizeof g_drv[0]);
            g_ndrv--;
            ui_drives_show(d);
            return TRUE;
        }
        /* Network */
        case IDC_NIC_ADD: case IDC_NIC_EDIT: {
            int add = LOWORD(w) == IDC_NIC_ADD, s = add ? g_nnic : ui_lv_sel(d, IDC_NICS);
            if (s < 0 || s > MGR_NICS || (!add && s >= g_nnic)) return TRUE;
            UiNicEdit e;
            snprintf(e.net, sizeof e.net, "%s", add ? "user" : g_nic[s]);
            e.index = s;
            e.dir = it->dir;
            if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_NIC), d, ui_nic_proc, (LPARAM)&e) != IDOK) return TRUE;
            snprintf(g_nic[s], MGR_NET, "%s", e.net);
            if (add) g_nnic++;
            ui_nics_show(d);
            return TRUE;
        }
        case IDC_NIC_REMOVE: {
            int s = ui_lv_sel(d, IDC_NICS);
            if (s < 0 || s >= g_nnic) return TRUE;
            memmove(g_nic[s], g_nic[s + 1], (size_t)(g_nnic - s - 1) * sizeof g_nic[0]);
            g_nnic--;
            ui_nics_show(d);
            return TRUE;
        }
        /* Shared folders */
        case IDC_SHARE_ADD: case IDC_SHARE_EDIT: {
            int add = LOWORD(w) == IDC_SHARE_ADD, s = add ? g_nshr : ui_lv_sel(d, IDC_SHARELIST);
            if (s < 0 || s >= MGR_SHARES || (!add && s >= g_nshr)) return TRUE;
            UiShareEdit e;
            memset(&e, 0, sizeof e);
            if (add) { e.s.uid = e.s.gid = -1; } else e.s = g_shr[s];
            e.index = s;
            if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_SHARE), d, ui_share_proc, (LPARAM)&e) != IDOK) return TRUE;
            g_shr[s] = e.s;
            if (add) g_nshr++;
            ui_shares_show(d);
            return TRUE;
        }
        case IDC_SHARE_REMOVE: {
            int s = ui_lv_sel(d, IDC_SHARELIST);
            if (s < 0 || s >= g_nshr) return TRUE;
            memmove(&g_shr[s], &g_shr[s + 1], (size_t)(g_nshr - s - 1) * sizeof g_shr[0]);
            g_nshr--;
            ui_shares_show(d);
            return TRUE;
        }
        case IDOK: {
            MgrVm v = it->vm;    /* keeps name, other options and the note */
            ui_usb_store(&v);
            char why[300];
            BOOL ok1, ok2;
#define PAGE_FOCUS(pg, id) do { ui_set_page(d, (pg)); SetFocus(GetDlgItem(d, (id))); } while (0)
            UINT mb = GetDlgItemInt(d, IDC_RAM, &ok1, FALSE), cpus = GetDlgItemInt(d, IDC_CPUS, &ok2, FALSE);
            if (!ok1 || mb < MGR_RAM_MIN || mb > MGR_RAM_MAX) { ask(d, MB_OK | MB_ICONWARNING, "Memory: %d to %d MB.", MGR_RAM_MIN, MGR_RAM_MAX); PAGE_FOCUS(PG_SYSTEM, IDC_RAM); return TRUE; }
            if (!ok2 || cpus < 1 || cpus > MGR_CPUS_MAX) { ask(d, MB_OK | MB_ICONWARNING, "CPUs: 1 to %d.", MGR_CPUS_MAX); PAGE_FOCUS(PG_SYSTEM, IDC_CPUS); return TRUE; }
            v.ram_mb = mb;
            v.cpus = (int)cpus;
            {
                char mx[32];
                get_text8(d, IDC_MEM_MAX, mx, sizeof mx);
                mem_now_fresh(it, &v);
                if (!mgr_mem_max_set(&v, mx, why, sizeof why)) { ask(d, MB_OK | MB_ICONWARNING, "%s", why); PAGE_FOCUS(PG_SYSTEM, IDC_MEM_MAX); return TRUE; }
            }
            {
                int os = (int)SendDlgItemMessageW(d, IDC_GEN_OS, CB_GETCURSEL, 0, 0);
                if (os >= 0 && os < MGR_OS_N && (v.os[0] || os != mgr_os_index(""))) snprintf(v.os, sizeof v.os, "%s", mgr_os_ids[os]);
                get_text8(d, IDC_GEN_NOTE, v.desc, sizeof v.desc);
                if (v.desc[0] && !mgr_value_ok(v.desc)) { ask(d, MB_OK | MB_ICONWARNING, "Description: one line of text."); PAGE_FOCUS(PG_GENERAL, IDC_GEN_NOTE); return TRUE; }
            }
            if (SendDlgItemMessageW(d, IDC_FIRMWARE, CB_GETCURSEL, 0, 0) == 1) {
                get_text8(d, IDC_OVMF, v.bios, sizeof v.bios);
                if (!v.bios[0]) { ask(d, MB_OK | MB_ICONWARNING, "UEFI needs the OVMF.fd file.\n\n%s", ovmf_help); PAGE_FOCUS(PG_SYSTEM, IDC_OVMF); return TRUE; }
            } else v.bios[0] = 0;
            ui_drives_store(&v);
            get_text8(d, IDC_BOOT, v.boot, sizeof v.boot);
            if (v.boot[0] && !mgr_boot_ok(v.boot)) { ask(d, MB_OK | MB_ICONWARNING, "Boot order: the letters a, c and d only."); PAGE_FOCUS(PG_SYSTEM, IDC_BOOT); return TRUE; }
            v.net[0] = 0;
            v.nnic = 0;
            for (int i = 0; i < g_nnic; i++) {
                if (!i) snprintf(v.net, sizeof v.net, "%s", g_nic[0]);
                else snprintf(v.nic[v.nnic++], sizeof v.nic[0], "%s", g_nic[i]);
            }
            v.nshare = 0;
            for (int i = 0; i < g_nshr; i++) if (mgr_share_format(&g_shr[i], v.share[v.nshare], MGR_PATH)) v.nshare++;
            v.usb = IsDlgButtonChecked(d, IDC_USB) == BST_CHECKED;
            v.nested = IsDlgButtonChecked(d, IDC_NESTED) == BST_CHECKED;
            char cpulim[16];
            get_text8(d, IDC_CPULIMIT, cpulim, sizeof cpulim);
            {
                int n = 0, okl = cpulim[0] && strlen(cpulim) <= 3;
                for (const char *c = cpulim; okl && *c; c++) { if (*c < '0' || *c > '9') okl = 0; else n = n * 10 + (*c - '0'); }
                if (cpulim[0] && (!okl || n < 1 || n > 100)) {
                    ask(d, MB_OK | MB_ICONWARNING, "CPU limit: 1 to 100 (percent of this computer's processors), or empty for none.");
                    PAGE_FOCUS(PG_SYSTEM, IDC_CPULIMIT);
                    return TRUE;
                }
                if (cpulim[0]) snprintf(cpulim, sizeof cpulim, "%d", n);   /* "050" saved as 50 */
            }
            char cpumax[16] = "";
            {
                int n = mgd_cpu_box_value(d);
                if (!mgd_cpu_snaps_ok(d, it, n)) { PAGE_FOCUS(PG_SYSTEM, IDC_CPUMAX); return TRUE; }
                if (n) snprintf(cpumax, sizeof cpumax, "%d", n);
            }
            char agdir[MGR_PATH];   /* -agent-dir: a folder the owner names (trusted), one line */
            get_text8(d, IDC_AGENTDIR, agdir, sizeof agdir);
            if (agdir[0] && !mgr_value_ok(agdir)) {
                ask(d, MB_OK | MB_ICONWARNING, "The folder for files from the guest: one line of text, or empty for the VM's vslop-transfer folder.");
                PAGE_FOCUS(PG_SHARE, IDC_AGENTDIR);
                return TRUE;
            }
            MgrEngineSel es;   /* Engine: written by mgr_engine_apply() below; the HCS engine's TPM is its vTPM */
            {
                EngineCfg ec;
                settings_engine_cfg(d, &ec);
                es.engine = ec.engine; es.gpu = ec.gpu;
                es.secure_boot = IsDlgButtonChecked(d, IDC_HCS_SB) == BST_CHECKED;
                es.tpm = IsDlgButtonChecked(d, IDC_TPM) == BST_CHECKED;
            }
            if (es.engine != mgr_vm_engine(&it->vm) && !engine_switch_ok(d, it, es.engine)) { PAGE_FOCUS(PG_ENGINE, IDC_ENGINE); return TRUE; }
            if (es.engine == ENGINE_HCS) ;   /* "tpm" as it was, for mgr_engine_apply() */
            else if (IsDlgButtonChecked(d, IDC_TPM)) {
                get_text8(d, IDC_TPMFILE, v.tpm, sizeof v.tpm);
                if (!v.tpm[0] || !strcmp(v.tpm, "none") || !strcmp(v.tpm, "on")) snprintf(v.tpm, sizeof v.tpm, "tpm.state");   /* on: HCS's word, no file */
            } else {   /* "none" where vslop would give it the default one */
                char tb[MGR_PATH];
                v.tpm[0] = 0;
                if (mgr_tpm_file(&v, tb, sizeof tb)) snprintf(v.tpm, sizeof v.tpm, "none");
            }
            snprintf(v.kbd, sizeof v.kbd, "%s", SendDlgItemMessageW(d, IDC_KBD, CB_GETCURSEL, 0, 0) == 1 ? "fi" : "us");
            if (IsDlgButtonChecked(d, IDC_CONTROL)) {
                UINT port = GetDlgItemInt(d, IDC_CTL_PORT, &ok1, FALSE);
                if (!ok1 || port < 1 || port > 65535) { ask(d, MB_OK | MB_ICONWARNING, "Control port: 1 to 65535."); PAGE_FOCUS(PG_REMOTE, IDC_CTL_PORT); return TRUE; }
                v.control_port = (int)port;
                get_text8(d, IDC_CTL_TOKEN, v.control_token, sizeof v.control_token);
                if (strlen(v.control_token) < MGR_TOKEN_MIN) new_token(v.control_token, sizeof v.control_token);
            } else { v.control_port = 0; v.control_token[0] = 0; }
            v.vnc[0] = 0;
            if (IsDlgButtonChecked(d, IDC_VNC)) {
                MgrVnc x;
                memset(&x, 0, sizeof x);
                UINT port = GetDlgItemInt(d, IDC_VNC_PORT, &ok1, FALSE);
                if (!ok1 || port < 1 || port > 65535) { ask(d, MB_OK | MB_ICONWARNING, "VNC port: 1 to 65535 (5900 + N is display :N)."); PAGE_FOCUS(PG_REMOTE, IDC_VNC_PORT); return TRUE; }
                if (v.control_port == (int)port) { ask(d, MB_OK | MB_ICONWARNING, "VNC and the control port need different ports."); PAGE_FOCUS(PG_REMOTE, IDC_VNC_PORT); return TRUE; }
                x.port = (int)port;
                if (IsDlgButtonChecked(d, IDC_VNC_ALL)) snprintf(x.addr, sizeof x.addr, "0.0.0.0");
                get_text8(d, IDC_VNC_PW, x.password, sizeof x.password);
                if (!mgr_vnc_ok(&x)) {
                    ask(d, MB_OK | MB_ICONWARNING, "Other computers may connect only with a password: choose a password file (its first line, 1-8 characters).");
                    PAGE_FOCUS(PG_REMOTE, IDC_VNC_PW);
                    return TRUE;
                }
                if (x.password[0]) {
                    char full[MGR_PATH];
                    wchar_t wf[WPATH];
                    full_path8(it->dir8, x.password, full, sizeof full);
                    u2w(full, wf, WPATH);
                    if (!file_exists_w(wf)) { ask(d, MB_OK | MB_ICONWARNING, "The password file %s does not exist.", full); PAGE_FOCUS(PG_REMOTE, IDC_VNC_PW); return TRUE; }
                }
                if (!mgr_vnc_format(&x, v.vnc, sizeof v.vnc) || !mgr_value_ok(v.vnc)) { ask(d, MB_OK | MB_ICONWARNING, "VNC: the password file's path is too long."); return TRUE; }
            }
            {
                unsigned on = 0;
                for (int i = 0; i < DBG_N; i++) if (IsDlgButtonChecked(d, dbg_ids[i])) on |= 1u << i;
                mgr_debug_set(v.debug, sizeof v.debug, it->vm.debug, dbg_names, DBG_N, on);
            }
            get_text8(d, IDC_EXTRA, v.extra, sizeof v.extra);
            if (!mgr_extra_ok(v.extra, why, sizeof why)) { ask(d, MB_OK | MB_ICONWARNING, "%s", why); PAGE_FOCUS(PG_GENERAL, IDC_EXTRA); return TRUE; }
            if (!lbl_settings_store(d, &v)) return TRUE;
            {
                char uu[MGR_PATH], gt[MGR_PATH], bv[MGR_PATH];
                get_text8(d, IDC_UUID, uu, sizeof uu);
                if (uu[0] && !mgr_uuid_ok(uu)) { ask(d, MB_OK | MB_ICONWARNING, "SMBIOS UUID: xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx (hex digits), or empty."); PAGE_FOCUS(PG_SYSTEM, IDC_UUID); return TRUE; }
                /* -tpm-protect user: the encrypted state is bound to the VM's UUID (src/dev/tpm_file.h) */
                int tprot = IsDlgButtonChecked(d, IDC_TPM) && IsDlgButtonChecked(d, IDC_TPMPROTECT) == BST_CHECKED;
                const char *was_tp = mgr_other_get(&it->vm, "tpm-protect"), *was_uu = mgr_other_get(&it->vm, "uuid");
                if (es.engine == ENGINE_HCS) tprot = was_tp && !strcmp(was_tp, "user");   /* the native engine's, kept as it was */
                if (tprot && (!uu[0] || strspn(uu, "0-") == strlen(uu))) {
                    ask(d, MB_OK | MB_ICONWARNING, "Encrypting the TPM's state binds it to the VM's SMBIOS UUID, and this VM has none: make one (System > UUID, Generate) first.");
                    PAGE_FOCUS(PG_SYSTEM, IDC_UUID);
                    return TRUE;
                }
                if (_stricmp(was_uu ? was_uu : "", uu)) {   /* what the state file holds now decides (mgr_uuid_change_ok()) */
                    char tb[MGR_PATH], tp8[MGR_PATH], uwhy[600];
                    const char *tf = mgr_tpm_file(&it->vm, tb, sizeof tb);
                    int ts = MGR_TPMS_NONE;
                    wchar_t tw[WPATH];
                    if (tf && (!full_path8(it->dir8, tf, tp8, sizeof tp8) || !u2w(tp8, tw, WPATH))) ts = MGR_TPMS_UNKNOWN;
                    else if (tf && file_exists_w(tw)) {
                        size_t tn = 0;
                        char *tbuf = read_file_w(tw, 32u << 20, &tn);
                        ts = mgr_tpm_state_of(tbuf, tn);
                        free(tbuf);
                    }
                    static MgrVm nu;
                    nu = it->vm;
                    if (!mgr_other_set(&nu, "uuid", uu[0] ? uu : NULL)) ts = MGR_TPMS_UNKNOWN;
                    if (!mgr_uuid_change_ok(&it->vm, &nu, ts, uwhy, sizeof uwhy)) {
                        ask(d, MB_OK | MB_ICONWARNING, "The UUID cannot change now: %s.\n\nTo change it: untick the TPM's encryption (Security), "
                            "start the VM once, then change the UUID.", uwhy);
                        PAGE_FOCUS(PG_SYSTEM, IDC_UUID);
                        return TRUE;
                    }
                }
                /* turning encryption on: the recovery key first (a lost DPAPI key loses the TPM's keys) */
                if (tprot && !(was_tp && !strcmp(was_tp, "user")) && (g_st_tpm_warned = 1) &&
                    ask(d, MB_OKCANCEL | MB_ICONWARNING,
                        "Save the guest's BitLocker recovery key first.\n\n"
                        "The encrypted TPM opens only for this Windows user on this computer. If that ever fails - Windows "
                        "reinstalled, this user's password reset by an administrator, the VM moved to another user or computer - "
                        "the TPM's keys are gone: Windows in the VM then asks for its BitLocker recovery key, and Windows Hello "
                        "PINs and other TPM keys are lost.\n\n"
                        "In the VM's Windows: Settings > Privacy & security > Device encryption > BitLocker recovery key, "
                        "or \"manage-bde -protectors -get C:\" as administrator. Keep the key outside the VM.\n\n"
                        "Encrypt the TPM's state now?") != IDOK) {
                    PAGE_FOCUS(PG_SECURITY, IDC_TPMPROTECT);
                    return TRUE;
                }
                get_text8(d, IDC_TOOLSFILE, gt, sizeof gt);
                if (IsDlgButtonChecked(d, IDC_TOOLS) && !gt[0]) tools_default(gt, sizeof gt);
                get_text8(d, IDC_BIOSVARS, bv, sizeof bv);
                if (!v.bios[0] || IsDlgButtonChecked(d, IDC_KEEPVARS) != BST_CHECKED) bv[0] = 0;   /* only with UEFI firmware, and kept */
                else if (!bv[0]) snprintf(bv, sizeof bv, "%s", MGR_VARS_FILE);
                const char *bvf = mgr_other_get(&it->vm, "bios-vars-from");
                char bvf_new[MGR_PATH] = "";
                if (bv[0] && !(bvf && *bvf) && !fw_one_image(v.bios)) {
                    /* a code-only firmware: the store's first contents come from its template */
                    char bvp[MGR_PATH];
                    if (fw_split_active(v.bios)) snprintf(bvf_new, sizeof bvf_new, "%s", g_fw_vars);
                    else if (!mgr_other_get(&it->vm, "bios-vars") && !(full_path8(it->dir8, bv, bvp, sizeof bvp) && fw_file(bvp))) {
                        ask(d, MB_OK | MB_ICONWARNING, "This firmware (%s) has no UEFI variable store of its own, so vslop cannot make the file from it.\n\n"
                            "Use the OVMF.fd or OVMF_CODE.fd that comes with vslop, or copy the OVMF_VARS file that belongs with this firmware into the VM's folder as %s.",
                            imp_base(v.bios), bv);
                        PAGE_FOCUS(PG_SECURITY, IDC_KEEPVARS);
                        return TRUE;
                    }
                }
                int std = SendDlgItemMessageW(d, IDC_VGA, CB_GETCURSEL, 0, 0) == 1;
                int close_sel = (int)SendDlgItemMessageW(d, IDC_CLOSE, CB_GETCURSEL, 0, 0);
                int hb_sel = (int)SendDlgItemMessageW(d, IDC_HDBUS, CB_GETCURSEL, 0, 0);
                int oc_sel = (int)SendDlgItemMessageW(d, IDC_ONCRASH, CB_GETCURSEL, 0, 0);
                int hk_sel = (int)SendDlgItemMessageW(d, IDC_HOSTKEY, CB_GETCURSEL, 0, 0);
                char hk_keep[64] = "";   /* a value this manager does not know: kept as it was */
                { const char *o = mgr_other_get(&v, "host-key"); if (o) snprintf(hk_keep, sizeof hk_keep, "%s", o); }
                const char *hk_val = hk_sel > 0 && hk_sel < UI_HOSTKEY_NDEFS ? ui_hostkey_defs[hk_sel].opt
                                   : hk_sel >= UI_HOSTKEY_NDEFS && *hk_keep ? hk_keep : NULL;
                int pr_sel = (int)SendDlgItemMessageW(d, IDC_PRIORITY, CB_GETCURSEL, 0, 0);
                char pr_keep[MGR_PATH] = "";   /* a value this manager does not know: kept as it was, whole */
                { const char *o = mgr_other_get(&v, "priority"); if (o) snprintf(pr_keep, sizeof pr_keep, "%s", o); }
                const char *pr_val = pr_sel > 0 && pr_sel < PRIO_N ? prio_values[pr_sel]
                                   : pr_sel >= PRIO_N && *pr_keep ? pr_keep : NULL;
                const char *was = mgr_other_get(&v, "vga");
                if (!mgr_other_set(&v, "vga", std ? "std" : (was ? "virtio" : NULL)) ||
                    !mgr_other_set(&v, "display", IsDlgButtonChecked(d, IDC_HEADLESS) ? "none" : NULL) ||
                    !mgr_other_set(&v, "menu", IsDlgButtonChecked(d, IDC_MENU_ALWAYS) == BST_CHECKED ? "always" : NULL) ||
                    !mgr_other_set(&v, "host-key", hk_val) ||
                    !mgr_other_set(&v, "close", close_sel > 0 && close_sel < 4 ? close_values[close_sel] : NULL) ||
                    !mgr_other_set(&v, "hd-bus", hb_sel > 0 && hb_sel < HDBUS_N ? hdbus_values[hb_sel] : NULL) ||
                    !mgr_other_set(&v, "on-crash", oc_sel > 0 && oc_sel < 3 ? oncrash_values[oc_sel] : NULL) ||
                    !mgr_other_flag(&v, "virtio-input", IsDlgButtonChecked(d, IDC_VINPUT) == BST_CHECKED) ||
                    !mgr_other_set(&v, "gpu3d", IsDlgButtonChecked(d, IDC_GPU3D) == BST_CHECKED ? "on" : NULL) ||
                    !mgr_other_set(&v, "monitors", std ? NULL : mgr_monitors_value((int)SendDlgItemMessageW(d, IDC_MONITORS, CB_GETCURSEL, 0, 0))) ||
                    !mgr_audio_set(&v, IsDlgButtonChecked(d, IDC_AUDIO) == BST_CHECKED) ||
                    !mgr_mic_set(&v, IsDlgButtonChecked(d, IDC_AUDIO) == BST_CHECKED, IsDlgButtonChecked(d, IDC_MIC) == BST_CHECKED) ||
                    !mgr_other_set(&v, "mem-pages", IsDlgButtonChecked(d, IDC_MEMPAGES) != BST_CHECKED ? NULL :
                                   (mgr_other_get(&it->vm, "mem-pages") && !strcmp(mgr_other_get(&it->vm, "mem-pages"), "auto") ? "auto" : "large")) ||
                    !mgr_other_set(&v, "rtc", IsDlgButtonChecked(d, IDC_RTC_LOCAL) == BST_CHECKED ? "local" :
                                   (mgr_other_get(&it->vm, "rtc") && strcmp(mgr_other_get(&it->vm, "rtc"), "local") ? mgr_other_get(&it->vm, "rtc") : NULL)) ||
                    !mgr_other_set(&v, "hyperv", mgr_hyperv_value(mgr_other_get(&it->vm, "hyperv"),
                                                                  IsDlgButtonChecked(d, IDC_HYPERV) == BST_CHECKED)) ||
                    !mgr_other_set(&v, "x2apic", IsDlgButtonChecked(d, IDC_X2APIC) == BST_CHECKED ? NULL : "off") ||
                    !mgr_other_set(&v, "agent-files", mgr_agent_files_value(mgr_other_get(&it->vm, "agent-files"),
                                                                            IsDlgButtonChecked(d, IDC_AGENTFILES) == BST_CHECKED)) ||
                    !mgr_other_set(&v, "agent-dir", agdir[0] ? agdir : NULL) ||
                    !mgr_other_set(&v, "priority", pr_val) ||
                    !mgr_other_set(&v, "cpu-limit", cpulim[0] ? cpulim : NULL) ||
                    !mgr_other_set(&v, "max-cpus", cpumax[0] ? cpumax : NULL) ||
                    !mgr_other_set(&v, "uuid", uu[0] ? uu : NULL) ||
                    !mgr_other_set(&v, "tpm-protect", tprot ? "user" : NULL) ||
                    !mgr_other_set(&v, "bios-vars", bv[0] ? bv : NULL) ||
                    (bvf_new[0] && !mgr_other_set(&v, "bios-vars-from", bvf_new)) ||
                    !mgr_other_set(&v, "guest-tools", IsDlgButtonChecked(d, IDC_TOOLS) ? gt : NULL)) {
                    ask(d, MB_OK | MB_ICONWARNING, "Too many other options in vm.cfg.");
                    return TRUE;
                }
            }
            if (!mgr_engine_apply(&v, &es, why, sizeof why)) { ask(d, MB_OK | MB_ICONWARNING, "%s", why); PAGE_FOCUS(PG_ENGINE, IDC_ENGINE); return TRUE; }
#undef PAGE_FOCUS
            if (!settings_detach_disks(d, it, &v)) return TRUE;   /* a removed disk's snapshots first (0.7) */
            char err[300];
            if (!vm_save(it->dir, &v, err, sizeof err)) { ask(d, MB_OK | MB_ICONERROR, "Cannot save: %s", err); return TRUE; }
            it->vm = v;
            for (int k = 0; k < g_nvms; k++)   /* the list's entry too, until its next list_refresh() */
                if (!_wcsicmp(g_vms[k].dir, it->dir)) g_vms[k].vm = v;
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
    if (run_find(g_vms[i].dir) < 0 && vo_saved_dir(g_vms[i].dir) &&
        ask(g_main, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2,
            "This VM has a saved state, taken with its settings as they are. A changed setting can keep it from "
            "resuming (the VM then stops as crashed, and Reset starts it fresh).\n\nChange the settings anyway?") != IDYES) return;
    static MgrVm was;   /* large */
    was = g_vms[i].vm;
    if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), g_main, settings_proc, (LPARAM)&g_vms[i]) == IDOK) {
        char now[3000];
        if (run_find(g_vms[i].dir) >= 0 && mgd_cpu_apply(&g_vms[i], &was, now, sizeof now))
            ask(g_main, MB_OK | MB_ICONINFORMATION, "Saved.\n\n%s\nEvery other change takes effect at the VM's next start.", now);
        else if (run_find(g_vms[i].dir) >= 0) ask(g_main, MB_OK | MB_ICONINFORMATION, "Saved. The VM is running: the changes take effect at its next start.");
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
        get_text8(d, IDC_OVMF, g_ovmf_shown, sizeof g_ovmf_shown);
        set_text8(d, IDC_OVMF_HELP, ovmf_help);
        upd_prefs_init(d);
        return TRUE;
    case WM_DESTROY:
        if (g_upd_prefs == d) g_upd_prefs = NULL;
        break;
    case WM_COMMAND:
        if (upd_prefs_command(d, w)) return TRUE;
        switch (LOWORD(w)) {
        case IDC_LIB_BROWSE: browse_folder(d, IDC_LIBRARY, L"The folder for your VMs"); return TRUE;
        case IDC_OVMF_BROWSE: browse_file(d, IDC_OVMF, L"Firmware (*.fd)\0*.fd\0All files\0*.*\0", 0); return TRUE;
        case IDOK: {
            MgrSettings s = g_set;
            char fo[MGR_PATH];
            get_text8(d, IDC_LIBRARY, s.library, sizeof s.library);
            get_text8(d, IDC_OVMF, fo, sizeof fo);
            if (!s.library[0] || !mgr_value_ok(s.library) || !mgr_value_ok(fo)) { ask(d, MB_OK | MB_ICONWARNING, "Choose a library folder."); return TRUE; }
            /* an unchanged automatic legacy fallback is not persisted as an
             * explicit choice; clearing the field resets the explicit state */
            if (!g_ovmf_saved && !strcmp(fo, g_ovmf_shown)) s.ovmf[0] = 0;
            else snprintf(s.ovmf, sizeof s.ovmf, "%s", fo);
            g_set = s;
            if (!settings_save()) ask(d, MB_OK | MB_ICONWARNING, "The settings could not be saved.");
            g_ovmf_saved = s.ovmf[0] != 0;
            if (!g_set.ovmf[0]) fw_default_ovmf();   /* keep the automatic fallback in memory for Settings/Import */
            upd_prefs_done(d, 1);
            EndDialog(d, IDOK);
            return TRUE;
        }
        case IDCANCEL: upd_prefs_done(d, 0); EndDialog(d, IDCANCEL); return TRUE;
        }
        break;
    }
    return FALSE;
}

/* ------------------------------------------------------- delete, import */
/* 1 = no linked clone builds on the VM in dir (its linked-clones.cfg,
 * read as untrusted: disk/linked_clones.h); else msg names them. A record
 * counts while the folder next to dir it names has a vm.cfg; a file that
 * does not read refuses (fail closed: the clones' disks are this VM's) */
static int vm_links_ok(const wchar_t *dir, const char *dir8, char *msg, size_t msgn)
{
    wchar_t f[WPATH], up[WPATH];
    join_w(f, dir, L"" DSNAP_LINKS);
    if (GetFileAttributesW(f) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND) return 1;
    size_t n = 0;
    char *b = read_file_w(f, DSNAP_LINKS_FILE, &n), err[300];
    static DsLink L[DSNAP_LINKS_MAX];
    int recs = b ? dsnap_links_parse(b, n, L, err, sizeof err) : -1;
    if (!b) snprintf(err, sizeof err, "%s cannot be read or is larger than %u KB", DSNAP_LINKS, DSNAP_LINKS_FILE >> 10);
    free(b);
    if (recs < 0) {
        snprintf(msg, msgn, "%s holds linked clones' disks, but %s; fix or remove that file before deleting the VM.", dir8, err);
        return 0;
    }
    wcscpy(up, dir);
    wchar_t *sl = wcsrchr(up, L'\\');
    if (sl) *sl = 0;
    size_t o = 0;
    int live = 0;
    msg[0] = 0;
    for (int i = 0; i < recs; i++) {
        wchar_t nw[256], cd[WPATH], cf[WPATH];
        if (!sl || !u2w(L[i].name, nw, 256)) continue;
        join_w(cd, up, nw);
        join_w(cf, cd, L"vm.cfg");
        if (!file_exists_w(cf)) continue;   /* stale: the clone was deleted */
        live++;
        if (o < msgn) o += (size_t)snprintf(msg + o, msgn - o, "%s\"%s\"", live > 1 ? ", " : "", L[i].name);
    }
    if (!live) return 1;
    char names[1000];
    snprintf(names, sizeof names, "%s", msg);
    snprintf(msg, msgn, "The linked clone%s %s build%s on this VM's snapshots, so it cannot be deleted. Delete %s first, or "
             "make %s full copies (Clone... of a linked clone copies its disks as they are now) and delete the linked ones.",
             live > 1 ? "s" : "", names, live > 1 ? "" : "s", live > 1 ? "them" : "it", live > 1 ? "them" : "it");
    return 0;
}
static int vm_delete(int idx, int disks, char *msg, size_t msgn)
{
    VmItem *it = &g_vms[idx];
    if (run_find(it->dir) >= 0) { snprintf(msg, msgn, "Stop the VM first."); return 0; }
    if (!vm_links_ok(it->dir, it->dir8, msg, msgn)) return 0;
    static const wchar_t *const mine[] = { L"vm.cfg", L"vm.cfg.bak", L"manager.cfg", L"console.log", L"console.old.log", L"running.pid", L"vm.cfg.new", L"manager.cfg.new",
                                           L"" MGR_LABELS_FILE, L"" MGR_LABELS_FILE ".new" };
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

/* A .vbox file read into x (VirtualBox's files are only read). 1 = ok, else msg */
static int vbox_read(const wchar_t *path, MgrVbox *x, char *msg, size_t msgn)
{
    size_t n;
    char *b = read_file_w(path, VBOX_MAX_FILE, &n);
    char p8[WPATH], dir8[WPATH], err[600];
    w2u(path, p8, sizeof p8);
    if (!b) { snprintf(msg, msgn, "Cannot read %s (or larger than 4 MB).", p8); return 0; }
    mgr_dirname(p8, dir8, sizeof dir8);
    int ok = mgr_vbox_parse(b, n, dir8, x, err, sizeof err);
    free(b);
    if (!ok) { snprintf(msg, msgn, "Cannot import %s:\n%s", p8, err); return 0; }
    if (x->use_vbox) snprintf(x->hda, sizeof x->hda, "%s", p8);   /* vslop opens the chain from the .vbox */
    return 1;
}
/* the disk files an import may copy (not CDs, not a .vbox chain) and their total size */
static int vbox_copyable(const MgrVbox *x, const char **files, int max, unsigned long long *bytes)
{
    int n = 0;
    *bytes = 0;
    if (x->hda[0] && !x->use_vbox && n < max) files[n++] = x->hda;
    for (int i = 0; i < x->ndisk && n < max; i++) if (!x->disk[i].cdrom) files[n++] = x->disk[i].file;
    for (int i = 0; i < n; i++) {
        WIN32_FILE_ATTRIBUTE_DATA fa;
        wchar_t w[WPATH];
        u2w(files[i], w, WPATH);
        if (GetFileAttributesExW(w, GetFileExInfoStandard, &fa)) *bytes += (unsigned long long)fa.nFileSizeHigh << 32 | fa.nFileSizeLow;
    }
    return n;
}
#define IMPORT_RESERVE (2ULL << 30)   /* what a copy must leave free on the library's drive (as vslop's -disk-reserve) */
static unsigned long long lib_free_bytes(void)
{
    wchar_t lib[WPATH];
    ULARGE_INTEGER fr;
    u2w(g_set.library, lib, WPATH);
    mkdirs_w(lib);
    return GetDiskFreeSpaceExW(lib, &fr, NULL, NULL) ? fr.QuadPart : 0;
}

/* Import x (read from path) as a new VM: its disks used where they are, or
 * with copy, copied into the new folder (only when they fit with
 * IMPORT_RESERVE to spare). VirtualBox's files are never written. */
static int import_from(const wchar_t *path, MgrVbox *x, int copy, wchar_t *dirout, char *msg, size_t msgn)
{
    char p8[WPATH], err[600];
    w2u(path, p8, sizeof p8);
    MgrVm vm;
    mgr_vbox_to_vm(x, g_set.ovmf, &vm);
    /* the folder name: the VM's, made valid and unused */
    char name[MGR_NAME], why[200];
    snprintf(name, sizeof name, "%s", x->name[0] ? x->name : "Imported VM");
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
    const char *files[1 + MGR_DISKS];
    unsigned long long need = 0;
    int nf = copy ? vbox_copyable(x, files, 1 + MGR_DISKS, &need) : 0;
    if (copy && !nf) { snprintf(msg, msgn, "There is no disk to copy (a disk with snapshots is always used in place)."); return 0; }
    if (copy && need + IMPORT_RESERVE > lib_free_bytes()) {
        snprintf(msg, msgn, "Not enough free space for a copy: the disks take %.1f GB, the library's drive has %.1f GB free "
                 "(and keeps 2 GB to spare). Import them in place instead.", need / 1073741824.0, lib_free_bytes() / 1073741824.0);
        return 0;
    }
    if (!CreateDirectoryW(dir, NULL)) { snprintf(msg, msgn, "Cannot create the VM's folder (error %lu).", GetLastError()); return 0; }
    vm_dir_private(dir);
    char copied[1 + MGR_DISKS][MGR_PATH];
    int ncopied = 0;
    for (int i = 0; i < nf; i++) {   /* each file into the folder, by its own name (made unique) */
        const char *bn = ui_base(files[i]);
        char rel[MGR_PATH];
        wchar_t src[WPATH], dst[WPATH], wrel[MGR_PATH];
        snprintf(rel, sizeof rel, "%s", bn);
        for (int k = 2; ; k++) {
            int clash = 0;
            for (int j = 0; j < ncopied; j++) if (!_stricmp(copied[j], rel)) clash = 1;
            if (!clash) break;
            snprintf(rel, sizeof rel, "%d-%s", k, bn);
        }
        u2w(files[i], src, WPATH);
        u2w(rel, wrel, MGR_PATH);
        join_w(dst, dir, wrel);
        HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
        BOOL ok = CopyFileExW(src, dst, NULL, NULL, NULL, COPY_FILE_FAIL_IF_EXISTS);
        SetCursor(old);
        if (!ok) {
            DWORD e = GetLastError();
            for (int j = 0; j < ncopied; j++) { wchar_t wc[MGR_PATH], p[WPATH]; u2w(copied[j], wc, MGR_PATH); join_w(p, dir, wc); DeleteFileW(p); }
            DeleteFileW(dst);
            RemoveDirectoryW(dir);
            snprintf(msg, msgn, "Copying %s failed (error %lu). Nothing was imported.", files[i], e);
            return 0;
        }
        snprintf(copied[ncopied++], MGR_PATH, "%s", rel);
        /* the VM uses the copy */
        if (files[i] == x->hda) snprintf(vm.hda, sizeof vm.hda, "%s", rel);
        for (int j = 0; j < vm.ndisk; j++) if (!strcmp(vm.disk[j].file, files[i])) snprintf(vm.disk[j].file, sizeof vm.disk[j].file, "%s", rel);
    }
    if (copy)
        snprintf(vm.note, sizeof vm.note, "# Imported from VirtualBox (%s); its disks were copied into this folder.\n", p8);
    if (!vm_save(dir, &vm, err, sizeof err)) {
        for (int j = 0; j < ncopied; j++) { wchar_t wc[MGR_PATH], p[WPATH]; u2w(copied[j], wc, MGR_PATH); join_w(p, dir, wc); DeleteFileW(p); }
        RemoveDirectoryW(dir);
        snprintf(msg, msgn, "%s", err);
        return 0;
    }
    int o = snprintf(msg, msgn, "Imported \"%s\".\n\n", name);
    if (copy) o += snprintf(msg + o, msgn - (size_t)o, "Its disks were copied into %s.", g_set.library);
    else o += snprintf(msg + o, msgn - (size_t)o, "Its disks are used where they are:\n%s%s\nNever run this VM in VirtualBox and in vslop at the same time.",
                       vm.hda[0] ? vm.hda : "(none)", vm.ndisk ? " and more" : "");
    if (x->efi && !g_set.ovmf[0] && o > 0 && (size_t)o < msgn) o += snprintf(msg + o, msgn - (size_t)o, "\n\nIt uses UEFI: choose OVMF.fd in Settings.");
    if (x->warn[0] && o > 0 && (size_t)o < msgn) snprintf(msg + o, msgn - (size_t)o, "\n\nNot imported, or imported differently:\n%s", x->warn);
    wcscpy(dirout, dir);
    return 1;
}
static int import_vbox(const wchar_t *path, wchar_t *dirout, char *msg, size_t msgn)
{
    static MgrVbox x;
    return vbox_read(path, &x, msg, msgn) && import_from(path, &x, 0, dirout, msg, msgn);
}

/* the import dialog: what will be imported, in place or copied, what is left out */
typedef struct { MgrVbox *x; int copy; } ImportAsk;
static INT_PTR CALLBACK import_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    static ImportAsk *a;
    switch (m) {
    case WM_INITDIALOG: {
        a = (ImportAsk *)l;
        MgrVbox *x = a->x;
        static char s[3000];
        int o = snprintf(s, sizeof s, "%s: %u MB, %d CPU%s, %s%s%s, %d network card%s%s.\n", x->name[0] ? x->name : "(no name)", x->ram_mb ? x->ram_mb : 512,
                         x->cpus, x->cpus > 1 ? "s" : "", x->efi ? "UEFI" : "BIOS", x->tpm ? ", TPM 2.0" : "", x->usb ? ", USB" : "",
                         x->nic, x->nic == 1 ? "" : "s", x->audio ? ", sound" : "");
        static const char outside_tag[] = " [OUTSIDE the VM's folder]";
        if (x->hda[0]) o += snprintf(s + o, sizeof s - (size_t)o, "Boot disk: %s%s%s\n", x->hda, x->use_vbox ? " (with snapshots: vslop reads the chain)" : "",
                                     x->hda_outside ? outside_tag : "");
        if (x->cdrom[0] && o < (int)sizeof s) o += snprintf(s + o, sizeof s - (size_t)o, "CD/DVD: %s%s\n", x->cdrom, x->cdrom_outside ? outside_tag : "");
        for (int i = 0; i < x->ndisk && o < (int)sizeof s; i++)
            o += snprintf(s + o, sizeof s - (size_t)o, "%s: %s%s\n", x->disk[i].cdrom ? "CD/DVD" : "Disk", x->disk[i].file, x->disk_outside[i] ? outside_tag : "");
        for (int i = 0; i < x->nshare && o < (int)sizeof s; i++) o += snprintf(s + o, sizeof s - (size_t)o, "Shared folder %s: %s\n", x->share[i].tag, x->share[i].dir);
        set_text8(d, IDC_IMP_SUMMARY, s);
        const char *files[1 + MGR_DISKS];
        unsigned long long need = 0, fr = lib_free_bytes();
        int nf = vbox_copyable(x, files, 1 + MGR_DISKS, &need);
        int fits = nf && need + IMPORT_RESERVE <= fr;
        if (!nf) snprintf(s, sizeof s, "Nothing to copy%s.", x->use_vbox ? ": a disk with snapshots is always used in place" : "");
        else snprintf(s, sizeof s, "%d disk file%s, %.1f GB; the library's drive has %.1f GB free%s.", nf, nf > 1 ? "s" : "",
                      need / 1073741824.0, fr / 1073741824.0, fits ? "" : ": not enough (2 GB must stay free)");
        set_text8(d, IDC_IMP_SPACE, s);
        EnableWindow(GetDlgItem(d, IDC_IMP_COPY), fits);
        CheckRadioButton(d, IDC_IMP_INPLACE, IDC_IMP_COPY, IDC_IMP_INPLACE);
        /* one sentence a line */
        size_t k = 0;
        for (const char *p = x->warn; *p && k + 3 < sizeof s; p++) {
            s[k++] = *p;
            if (*p == '.' && p[1] == ' ') { s[k++] = '\r'; s[k++] = '\n'; p++; }
        }
        s[k] = 0;
        set_text8(d, IDC_IMP_NOTMAPPED, k ? s : "Nothing: every setting vslop has was taken over.");
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            a->copy = IsDlgButtonChecked(d, IDC_IMP_COPY) == BST_CHECKED;
            /* SECURITY.md AUD-15: a hard disk the .vbox names outside its own
             * folder is used read-write only when the owner says so */
            if (a->x->noutside) {
                char l[1400];
                int k = 0;
                if (a->x->hda_outside) k += snprintf(l + k, sizeof l - (size_t)k, "\n  %.300s", a->x->hda);
                for (int i = 0; i < a->x->ndisk && k < (int)sizeof l; i++)
                    if (a->x->disk_outside[i] && !a->x->disk[i].cdrom) k += snprintf(l + k, sizeof l - (size_t)k, "\n  %.300s", a->x->disk[i].file);
                if (ask(d, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2,
                        "The .vbox file names %d disk%s outside its own folder:%s\n\n"
                        "The VM will read and write %s (in place, or %s copy). That is normal for your own VirtualBox VM with a\n"
                        "disk on another drive; a .vbox file from someone else could name any file this way.\n\nUse %s?",
                        a->x->noutside, a->x->noutside > 1 ? "s" : "", l, a->x->noutside > 1 ? "them" : "it",
                        a->x->noutside > 1 ? "their" : "its", a->x->noutside > 1 ? "them" : "it") != IDYES)
                    return TRUE;   /* back to the dialog */
            }
            EndDialog(d, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(d, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}

/* ------------------------------------------- import a vslop command line
 * The dialog around manager_import.h: the text is split as cmd.exe would,
 * vslop.exe -check-args checks every option with vslop's own table, and the
 * dialog shows what is wrong or left out, the vm.cfg it will write and the
 * command the manager will run for it. The disks stay where they are, are
 * moved (a rename on the library's drive, only while no program has them
 * open) or copied (with 2 GB to spare). */
typedef struct {
    char init[IMP_TEXT];          /* the text to start with (self-test) */
    char batdir[MGR_PATH];        /* the opened .bat's folder */
    int name_set, cwd_set, rtc_set, busy, img_guess, dsk_guess;
    ImpCmd cmd;
    ImpCheck chk;
    ImpResult res;
    MgrVm final;                  /* res.vm as the chosen mode writes it */
    ImpPlan plan;
    int mode, ok;
    char checked[IMP_TEXT];       /* the words -check-args last saw (its answer is reused) */
    wchar_t dir[WPATH];           /* the VM's folder, after Import */
    char msg[3000];
} IcDlg;
static IcDlg g_ic;

static const char *ic_env(void *ctx, const char *name)
{
    static char out[MGR_PATH];
    wchar_t wn[128], wv[MGR_PATH];
    (void)ctx;
    if (!u2w(name, wn, 128)) return NULL;
    DWORD n = GetEnvironmentVariableW(wn, wv, MGR_PATH);
    if (!n || n >= MGR_PATH) return NULL;
    return w2u(wv, out, sizeof out) ? out : NULL;
}
static int ic_exists(void *ctx, const char *p)
{
    wchar_t w[WPATH];
    (void)ctx;
    if (!u2w(p, w, WPATH)) return 0;
    DWORD a = GetFileAttributesW(w);
    return a == INVALID_FILE_ATTRIBUTES ? 0 : (a & FILE_ATTRIBUTE_DIRECTORY) ? 2 : 1;
}
static unsigned long long ic_size(const char *p)
{
    WIN32_FILE_ATTRIBUTE_DATA fa;
    wchar_t w[WPATH];
    if (!u2w(p, w, WPATH) || !GetFileAttributesExW(w, GetFileExInfoStandard, &fa)) return 0;
    return (unsigned long long)fa.nFileSizeHigh << 32 | fa.nFileSizeLow;
}
/* A file a running VM of this manager uses, or that some program (another
 * vslop) holds open: 1 and who says which. */
static int ic_busy(const char *p, char *who, size_t whon)
{
    static char files[1 + MGR_DISKS][MGR_PATH];
    char full[MGR_PATH];
    if (!full_path8("", p, full, sizeof full)) snprintf(full, sizeof full, "%s", p);
    for (int r = 0; r < MAX_RUN; r++) {
        if (!g_run[r].used) continue;
        for (int j = 0; j < g_nvms; j++) {
            if (_wcsicmp(g_vms[j].dir, g_run[r].dir)) continue;
            int n = vm_disk_files(&g_vms[j], files);
            for (int k = 0; k < n; k++)
                if (mgr_same_path(files[k], full)) { snprintf(who, whon, "%s is in use by the running VM %s", p, g_vms[j].dir8); return 1; }
        }
    }
    wchar_t w[WPATH];
    if (!u2w(full, w, WPATH)) return 0;
    HANDLE h = CreateFileW(w, GENERIC_READ, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);   /* nobody else may have it open */
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION) { snprintf(who, whon, "%s is open in another program (a running vslop?)", p); return 1; }
        return 0;
    }
    CloseHandle(h);
    return 0;
}
/* a dialog field's whole text as UTF-8 (malloc'ed) */
static char *ic_text(HWND d, int id)
{
    HWND e = GetDlgItem(d, id);
    int n = GetWindowTextLengthW(e);
    wchar_t *w = (wchar_t *)calloc((size_t)n + 1, sizeof *w);
    char *u = (char *)calloc((size_t)n * 3 + 1, 1);
    if (w && u) { GetWindowTextW(e, w, n + 1); WideCharToMultiByte(CP_UTF8, 0, w, -1, u, n * 3 + 1, NULL, NULL); }
    free(w);
    return u;
}
/* UTF-8 text into a multi-line edit (LF -> CRLF) */
static void ic_set_lines(HWND d, int id, const char *s)
{
    size_t n = strlen(s), o = 0;
    char *t = (char *)malloc(n * 2 + 1);
    if (!t) return;
    for (size_t i = 0; i < n; i++) { if (s[i] == '\n' && (!i || s[i - 1] != '\r')) t[o++] = '\r'; t[o++] = s[i]; }
    t[o] = 0;
    wchar_t *w = (wchar_t *)malloc((o + 1) * sizeof *w);
    if (w && MultiByteToWideChar(CP_UTF8, 0, t, -1, w, (int)o + 1)) SetDlgItemTextW(d, id, w);
    free(w); free(t);
}
static void ic_field(HWND d, int id, const char *s)   /* set by the dialog, not the user */
{
    g_ic.busy++;
    set_text8(d, id, s);
    g_ic.busy--;
}

/* split, check, build, plan; the dialog shows all of it */
static void ic_recheck(HWND d)
{
    IcDlg *g = &g_ic;
    char *text = ic_text(d, IDC_IC_TEXT);
    if (!text) return;
    imp_split(text, g->batdir, ic_env, NULL, &g->cmd);
    free(text);
    ImpEnv env;
    memset(&env, 0, sizeof env);
    if (!g->cwd_set) {   /* a cd line's folder, the .bat's, or the program's */
        char c[MGR_PATH] = "";
        if (g->cmd.cwd[0]) snprintf(c, sizeof c, "%s", g->cmd.cwd);
        else if (g->batdir[0]) snprintf(c, sizeof c, "%s", g->batdir);
        else if (cfg_is_abs(g->cmd.prog)) mgr_dirname(g->cmd.prog, c, sizeof c);
        ic_field(d, IDC_IC_CWD, c);
    }
    get_text8(d, IDC_IC_CWD, env.cwd, sizeof env.cwd);
    if (g->name_set) get_text8(d, IDC_IC_NAME, env.name, sizeof env.name);
    get_text8(d, IDC_IC_IMAGES, env.images, sizeof env.images);
    get_text8(d, IDC_IC_DISKS, env.disks, sizeof env.disks);
    /* images: / disks: and the test bench's folders, as a guess when they exist */
    for (int k = 0; k < g->cmd.argc; k++) {
        static const char *const guess[2] = { "D:\\vslop-bench\\iso", "D:\\vslop-bench\\disks" };
        int img = !strncmp(g->cmd.argv[k], "images:", 7) || strstr(g->cmd.argv[k], "=images:");
        int dsk = !strncmp(g->cmd.argv[k], "disks:", 6) || strstr(g->cmd.argv[k], "=disks:");
        if (img && !env.images[0] && ic_exists(NULL, guess[0]) == 2) { ic_field(d, IDC_IC_IMAGES, guess[0]); snprintf(env.images, sizeof env.images, "%s", guess[0]); g->img_guess = 1; }
        if (dsk && !env.disks[0] && ic_exists(NULL, guess[1]) == 2) { ic_field(d, IDC_IC_DISKS, guess[1]); snprintf(env.disks, sizeof env.disks, "%s", guess[1]); g->dsk_guess = 1; }
    }
    env.rtc_local = IsDlgButtonChecked(d, IDC_IC_RTC) == BST_CHECKED;
    env.exists = ic_exists;
    /* vslop.exe -check-args, again only when the words changed */
    if (g->cmd.found && g->cmd.argc) {
        static char key[IMP_TEXT];
        size_t o = 0;
        for (int k = 0; k < g->cmd.argc && o + MGR_PATH + 2 < sizeof key; k++) o += (size_t)snprintf(key + o, sizeof key - o, "%s\x01", g->cmd.argv[k]);
        key[o] = 0;
        if (strcmp(key, g->checked)) {
            static char out[1 << 16];
            static wchar_t cl[32768];
            const char *args[IMP_ARGS + 2];
            char exe8[WPATH];
            w2u(g_vslop_check, exe8, sizeof exe8);
            args[0] = exe8; args[1] = "-check-args";
            for (int k = 0; k < g->cmd.argc; k++) args[2 + k] = g->cmd.argv[k];
            out[0] = 0;
            HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
            if (build_cmdline(args, g->cmd.argc + 2, cl, 32768)) run_capture_exe(g_vslop_check, cl, out, sizeof out);
            SetCursor(old);
            imp_check_parse(out, g->cmd.argc, &g->chk);
            snprintf(g->checked, sizeof g->checked, "%s", g->chk.ended ? key : "");
        }
    } else memset(&g->chk, 0, sizeof g->chk);
    imp_build(&g->cmd, &g->chk, &env, &g->res);
    if (g->res.windows && !g->res.has_rtc && !g->rtc_set && !env.rtc_local) {   /* a Windows guest: rtc = local, unless the user says no */
        CheckDlgButton(d, IDC_IC_RTC, BST_CHECKED);
        env.rtc_local = 1;
        imp_build(&g->cmd, &g->chk, &env, &g->res);
    }
    EnableWindow(GetDlgItem(d, IDC_IC_RTC), !g->res.has_rtc);
    ImpResult *r = &g->res;
    if (g->img_guess && r->need_images) imp_say(&r->msgs, IMP_WARN, "images: taken as %s (a guess: the test bench's folder exists); change it above if it is another", env.images);
    if (g->dsk_guess && r->need_disks) imp_say(&r->msgs, IMP_WARN, "disks: taken as %s (a guess: the test bench's folder exists); change it above if it is another", env.disks);
    if (!g->name_set) ic_field(d, IDC_IC_NAME, r->name);
    wchar_t lib[WPATH], wn[MGR_NAME], dir[WPATH];
    u2w(g_set.library, lib, WPATH);
    u2w(r->name, wn, MGR_NAME);
    join_w(dir, lib, wn);
    if (r->name[0] && (dir_exists_w(dir) || file_exists_w(dir))) imp_say(&r->msgs, IMP_ERROR, "a VM named \"%s\" is in the library already: choose another name", r->name);
    if (r->vm.debug[0]) imp_say(&r->msgs, IMP_NOTE, "VSLOP_DEBUG=%s kept (Settings, Debug)", r->vm.debug);
    if (!g->chk.ok && g->cmd.found && g->cmd.argc) {
        char v[WPATH];
        w2u(g_vslop_check, v, sizeof v);
        imp_say(&r->msgs, IMP_ERROR, "%s did not answer: it must be in the manager's folder, and as new as the manager", v);
    }
    /* the disks: where they go */
    char why[700] = "", files[1200] = "", cfg8[WPATH], name8[MGR_NAME];
    static MgrVm fin;
    static ImpPlan pl;
    int can[3];
    for (int m = IMP_INPLACE; m <= IMP_COPY; m++) {
        char w2[700];
        can[m] = imp_plan(&r->vm, m, g_set.library, ic_exists, NULL, NULL, &fin, &pl, w2, sizeof w2);
        if (can[m] && m == IMP_COPY) {
            unsigned long long need = 0, fr = lib_free_bytes();
            for (int i = 0; i < pl.n; i++) if (pl.f[i].exists) need += ic_size(pl.f[i].src);
            if (need + IMPORT_RESERVE > fr) { can[m] = 0; snprintf(w2, sizeof w2, "not enough space for a copy: %.1f GB, the library's drive has %.1f GB free (2 GB must stay free)", need / 1073741824.0, fr / 1073741824.0); }
        }
        if (can[m] && m == IMP_MOVE && g->mode == IMP_MOVE)
            for (int i = 0; i < pl.n && can[m]; i++) if (pl.f[i].exists && ic_busy(pl.f[i].src, w2, sizeof w2)) can[m] = 0;
        if (m == g->mode) snprintf(why, sizeof why, "%s", w2);
    }
    EnableWindow(GetDlgItem(d, IDC_IC_MOVE), can[IMP_MOVE] || g->mode == IMP_MOVE);
    EnableWindow(GetDlgItem(d, IDC_IC_COPY), can[IMP_COPY] || g->mode == IMP_COPY);
    int mode_ok = can[g->mode];
    imp_plan(&r->vm, mode_ok ? g->mode : IMP_INPLACE, g_set.library, ic_exists, NULL, NULL, &g->final, &g->plan, files, sizeof files);
    files[0] = 0;
    if (!mode_ok) snprintf(files, sizeof files, "Not possible: %s.", why);
    else if (g->mode == IMP_INPLACE) snprintf(files, sizeof files, "Nothing is moved or copied: vm.cfg names the files where they are (never run them in two VMs at once).");
    else {
        size_t o = (size_t)snprintf(files, sizeof files, "%s into the VM's folder: ", g->mode == IMP_MOVE ? "Moved (renamed, on the same drive; nothing is copied)" : "Copied");
        for (int i = 0; i < g->plan.n && o < sizeof files; i++)
            o += (size_t)snprintf(files + o, sizeof files - o, "%s%s%s", i ? ", " : "", imp_base(g->plan.f[i].src), g->plan.f[i].exists ? "" : " (made there by vslop)");
    }
    set_text8(d, IDC_IC_FILES, files);
    /* vm.cfg, with where it came from on top */
    {
        SYSTEMTIME t;
        GetLocalTime(&t);
        static char line[8192];
        const char *wp[IMP_ARGS + 1];
        int n = 0;
        if (g->cmd.prog[0]) wp[n++] = g->cmd.prog;
        for (int k = 0; k < g->cmd.argc; k++) wp[n++] = g->cmd.argv[k];
        if (!mgr_cmdline(wp, n, line, sizeof line)) line[0] = 0;
        snprintf(g->final.note, sizeof g->final.note, "# Imported from a command line on %04d-%02d-%02d:\n# %.900s%s\n",
                 t.wYear, t.wMonth, t.wDay, line, strlen(line) > 900 ? "..." : "");
    }
    static char cfgt[CFG_MAX_FILE + 2000];
    char err[300];
    if (!mgr_vm_write(&g->final, cfgt, CFG_MAX_FILE, err, sizeof err)) { imp_say(&r->msgs, IMP_ERROR, "vm.cfg: %s", err); cfgt[0] = 0; }
    if (g->final.extra[0] || g->final.debug[0]) {
        size_t l = strlen(cfgt);
        snprintf(cfgt + l, sizeof cfgt - l, "\n# manager.cfg (the manager's own, beside it):\n%s%s%s%s%s%s",
                 g->final.extra[0] ? "extra = " : "", g->final.extra, g->final.extra[0] ? "\n" : "",
                 g->final.debug[0] ? "debug = " : "", g->final.debug, g->final.debug[0] ? "\n" : "");
    }
    ic_set_lines(d, IDC_IC_CFG, cfgt);
    /* the command, as vm_start() builds it */
    {
        static char store[MGR_RUN_ARGS][MGR_PATH], line[32768];
        const char *args[MGR_RUN_ARGS];
        char exe8[WPATH];
        wchar_t cfgw[WPATH];
        join_w(cfgw, dir, L"vm.cfg");
        w2u(cfgw, cfg8, sizeof cfg8);
        w2u(g_vslop, exe8, sizeof exe8);
        snprintf(name8, sizeof name8, "%s", r->name);
        int na = mgr_run_args(&g->final, name8, exe8, cfg8, args, store, MGR_RUN_ARGS);
        if (na < 0 || !mgr_cmdline(args, na, line, sizeof line)) snprintf(line, sizeof line, "(the extra options do not split)");
        if (g->final.debug[0]) { size_t l = strlen(line); snprintf(line + l, sizeof line - l, "\n\n(with VSLOP_DEBUG=%s in its environment)", g->final.debug); }
        ic_set_lines(d, IDC_IC_CMD, line);
    }
    static char mt[1 << 15];
    imp_msgs_text(&r->msgs, "\r\n", mt, sizeof mt);
    if (!mt[0]) snprintf(mt, sizeof mt, "Paste a command above.");
    ic_set_lines(d, IDC_IC_MSGS, mt);
    g->ok = mode_ok && g->cmd.found && imp_count(&r->msgs, IMP_ERROR) == 0;
    EnableWindow(GetDlgItem(d, IDOK), g->ok);
}

/* make the VM: its folder, the disks moved or copied, vm.cfg. 1 = done (msg says what) */
static int ic_import(HWND d)
{
    IcDlg *g = &g_ic;
    ic_recheck(d);
    if (!g->ok) { snprintf(g->msg, sizeof g->msg, "The command cannot be imported yet: see the list."); return 0; }
    wchar_t lib[WPATH], wn[MGR_NAME], dir[WPATH];
    u2w(g_set.library, lib, WPATH);
    mkdirs_w(lib);
    u2w(g->res.name, wn, MGR_NAME);
    join_w(dir, lib, wn);
    if (!CreateDirectoryW(dir, NULL)) { snprintf(g->msg, sizeof g->msg, "Cannot create the VM's folder (error %lu).", GetLastError()); return 0; }
    vm_dir_private(dir);
    int done = 0, ok = 1;
    DWORD e = 0;
    char who[700] = "";
    HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
    for (; done < g->plan.n; done++) {
        ImpFile *f = &g->plan.f[done];
        if (!f->exists) continue;
        wchar_t src[WPATH], rel[MGR_PATH], dst[WPATH];
        u2w(f->src, src, WPATH); u2w(f->rel, rel, MGR_PATH);
        join_w(dst, dir, rel);
        if (g->mode == IMP_MOVE) {
            if (ic_busy(f->src, who, sizeof who)) { ok = 0; break; }
            if (!MoveFileExW(src, dst, 0)) { e = GetLastError(); ok = 0; break; }   /* no MOVEFILE_COPY_ALLOWED: a rename or nothing */
        } else if (!CopyFileExW(src, dst, NULL, NULL, NULL, COPY_FILE_FAIL_IF_EXISTS)) { e = GetLastError(); ok = 0; break; }
    }
    SetCursor(old);
    char err[300] = "";
    if (ok) ok = vm_save(dir, &g->final, err, sizeof err);
    else if (who[0]) snprintf(err, sizeof err, "%s", who);
    else snprintf(err, sizeof err, "%s %s failed (error %lu)", g->mode == IMP_MOVE ? "Moving" : "Copying", g->plan.f[done].src, e);
    if (!ok) {   /* everything back as it was */
        for (int i = done < g->plan.n ? done - 1 : g->plan.n - 1; i >= 0; i--) {
            ImpFile *f = &g->plan.f[i];
            if (!f->exists) continue;
            wchar_t src[WPATH], rel[MGR_PATH], dst[WPATH];
            u2w(f->src, src, WPATH); u2w(f->rel, rel, MGR_PATH);
            join_w(dst, dir, rel);
            if (g->mode == IMP_MOVE) MoveFileExW(dst, src, 0); else DeleteFileW(dst);
        }
        wchar_t p[WPATH];
        join_w(p, dir, L"vm.cfg"); DeleteFileW(p);
        join_w(p, dir, L"manager.cfg"); DeleteFileW(p);
        RemoveDirectoryW(dir);
        snprintf(g->msg, sizeof g->msg, "%s. Nothing was imported.", err);
        return 0;
    }
    wcscpy(g->dir, dir);
    int o = snprintf(g->msg, sizeof g->msg, "Imported \"%s\".\n\n", g->res.name);
    if (g->mode == IMP_INPLACE) snprintf(g->msg + o, sizeof g->msg - (size_t)o, "Its disks are used where they are. Never run them in two VMs at once.");
    else snprintf(g->msg + o, sizeof g->msg - (size_t)o, "Its disks were %s into %s.", g->mode == IMP_MOVE ? "moved" : "copied", g->dir[0] ? "the VM's folder" : "");
    return 1;
}

static INT_PTR CALLBACK importcmd_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    IcDlg *g = &g_ic;
    (void)l;
    switch (m) {
    case WM_INITDIALOG:
        SendDlgItemMessageW(d, IDC_IC_TEXT, EM_SETLIMITTEXT, IMP_TEXT, 0);
        CheckRadioButton(d, IDC_IC_INPLACE, IDC_IC_COPY, IDC_IC_INPLACE);
        g->mode = IMP_INPLACE;
        g->busy++;
        ic_set_lines(d, IDC_IC_TEXT, g->init);
        g->busy--;
        ic_recheck(d);
        return TRUE;
    case WM_TIMER:
        KillTimer(d, 1);
        ic_recheck(d);
        return TRUE;
    case WM_COMMAND: {
        int id = LOWORD(w), code = HIWORD(w);
        if (code == EN_CHANGE) {
            if (g->busy) return TRUE;
            if (id == IDC_IC_NAME) g->name_set = 1;
            if (id == IDC_IC_CWD) g->cwd_set = 1;
            if (id == IDC_IC_IMAGES) g->img_guess = 0;
            if (id == IDC_IC_DISKS) g->dsk_guess = 0;
            SetTimer(d, 1, 400, NULL);
            return TRUE;
        }
        if (code != BN_CLICKED) break;
        switch (id) {
        case IDC_IC_RTC: g->rtc_set = 1; ic_recheck(d); return TRUE;
        case IDC_IC_INPLACE: case IDC_IC_MOVE: case IDC_IC_COPY:
            g->mode = id == IDC_IC_MOVE ? IMP_MOVE : id == IDC_IC_COPY ? IMP_COPY : IMP_INPLACE;
            ic_recheck(d);
            return TRUE;
        case IDC_IC_CWD_B: if (browse_folder(d, IDC_IC_CWD, L"The folder the command was run in")) { g->cwd_set = 1; ic_recheck(d); } return TRUE;
        case IDC_IC_IMAGES_B: if (browse_folder(d, IDC_IC_IMAGES, L"The folder images: stands for")) ic_recheck(d); return TRUE;
        case IDC_IC_DISKS_B: if (browse_folder(d, IDC_IC_DISKS, L"The folder disks: stands for")) ic_recheck(d); return TRUE;
        case IDC_IC_OPEN: {
            wchar_t f[WPATH] = L"";
            OPENFILENAMEW o;
            memset(&o, 0, sizeof o);
            o.lStructSize = sizeof o;
            o.hwndOwner = d;
            o.lpstrFilter = L"Batch files (*.bat, *.cmd)\0*.bat;*.cmd\0Text files (*.txt)\0*.txt\0All files\0*.*\0";
            o.lpstrFile = f;
            o.nMaxFile = WPATH;
            o.lpstrTitle = L"Open a .bat or .cmd file that starts vslop";
            o.Flags = OFN_EXPLORER | OFN_HIDEREADONLY | OFN_NOCHANGEDIR | OFN_FILEMUSTEXIST;
            if (!GetOpenFileNameW(&o)) return TRUE;
            size_t n;
            char *b = read_file_w(f, IMP_TEXT, &n);
            if (!b) { ask(d, MB_OK | MB_ICONERROR, "Cannot read the file (or it is larger than 64 KB)."); return TRUE; }
            int utf8 = 1;
            for (size_t i = 0; i < n && utf8; ) { size_t k = cfg_utf8_len((const unsigned char *)b + i, n - i); if (!k) utf8 = 0; else i += k; }
            if (!utf8) {   /* a .bat in the console's code page */
                int wn = MultiByteToWideChar(CP_OEMCP, 0, b, (int)n, NULL, 0);
                wchar_t *wt = (wchar_t *)calloc((size_t)wn + 1, sizeof *wt);
                char *u = (char *)calloc((size_t)wn * 3 + 1, 1);
                if (wt && u) { MultiByteToWideChar(CP_OEMCP, 0, b, (int)n, wt, wn); WideCharToMultiByte(CP_UTF8, 0, wt, -1, u, wn * 3 + 1, NULL, NULL); free(b); b = u; u = NULL; }
                free(wt); free(u);
            }
            char f8[WPATH];
            w2u(f, f8, sizeof f8);
            mgr_dirname(f8, g->batdir, sizeof g->batdir);
            g->cwd_set = 0;
            g->busy++;
            ic_set_lines(d, IDC_IC_TEXT, b);
            g->busy--;
            free(b);
            ic_recheck(d);
            return TRUE;
        }
        case IDOK:
            if (ic_import(d)) EndDialog(d, IDOK);
            else ask(d, MB_OK | MB_ICONERROR, "%s", g->msg);
            return TRUE;
        case IDCANCEL: EndDialog(d, IDCANCEL); return TRUE;
        }
        break;
    }
    }
    return FALSE;
}
static void do_import(void);
static void do_import_cmd(void)
{
    memset(&g_ic, 0, sizeof g_ic);
    if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_IMPORTCMD), g_main, importcmd_proc, 0) != IDOK) return;
    list_refresh(g_ic.dir);
    ask(g_main, MB_OK | MB_ICONINFORMATION, "%s", g_ic.msg);
}
static void do_import_ova(void);   /* manager_ova_win.h */
/* the toolbar's Import: a small menu, VirtualBox, an appliance or a command line */
static void do_import_menu(void)
{
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_IMPORT_VBOX, L"&VirtualBox VM (.vbox)...");
    AppendMenuW(m, MF_STRING, IDM_IMPORT_OVA, L"&Appliance (OVA/OVF)...");
    AppendMenuW(m, MF_STRING, IDM_IMPORT_CMD, L"vslop &command line...");
    POINT pt;
    RECT r;
    LRESULT idx = g_tb ? SendMessageW(g_tb, TB_COMMANDTOINDEX, IDC_IMPORT, 0) : -1;
    if (idx >= 0 && SendMessageW(g_tb, TB_GETITEMRECT, (WPARAM)idx, (LPARAM)&r)) {
        pt.x = r.left; pt.y = r.bottom;
        ClientToScreen(g_tb, &pt);
    } else GetCursorPos(&pt);
    int c = (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_main, NULL);
    DestroyMenu(m);
    if (c == IDM_IMPORT_VBOX) do_import();
    else if (c == IDM_IMPORT_OVA) do_import_ova();
    else if (c == IDM_IMPORT_CMD) do_import_cmd();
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

/* Pause / Resume (0.5) the selected running VM through its control
 * pipe's pause/resume; the list says "paused". */
static void do_pause(void)
{
    int i = selected(), r = i >= 0 ? run_find(g_vms[i].dir) : -1;
    if (r < 0 || g_run[r].stopping) return;
    char id[MGR_ID_MAX + 1], fname[MGR_NAME * 3], msg[1400] = "";
    w2u(vm_folder_name(&g_vms[i]), fname, sizeof fname);
    mgr_attach_id(g_vms[i].vm.name[0] ? g_vms[i].vm.name : fname, id, sizeof id);
    int on = !g_run[r].paused;
    HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
    int k = ctl_pipe_ask(id, on ? "pause" : "resume", msg, sizeof msg, msg, sizeof msg);
    SetCursor(old);
    if (k < 0) snprintf(msg, sizeof msg, "The VM has no control pipe (started by an older vslop-manager?): restart it.");
    if (k > 0) g_run[r].paused = on;
    else if (strstr(msg, "still pausing")) g_run[r].paused = 1;   /* it goes on pausing */
    list_state(i);
    update_buttons();
    if (k <= 0) { ask(g_main, MB_OK | MB_ICONERROR, "%s %s: %s", on ? "Pause" : "Resume", "failed", msg); return; }
    SetDlgItemTextW(g_main, IDC_STATUS, on ? L"Paused: the VM's CPUs are stopped until Resume" : L"Resumed");
}

/* ------------------------------------------------------- main window */
static void layout_main(void)
{
    RECT rc, u = { 7, 7, 0, 10 };
    GetClientRect(g_main, &rc);
    MapDialogRect(g_main, &u);
    int m = u.left, sth = u.bottom;
    if (g_tb) {
        RECT old;
        GetClientRect(g_tb, &old);
        if (old.right != rc.right) MoveWindow(g_tb, 0, 0, rc.right, old.bottom, FALSE);
    }
    int tbh = g_tb ? ui_tb_height() : 0;
    if (g_tb) MoveWindow(g_tb, 0, 0, rc.right, tbh, TRUE);
    int top = tbh + m / 2, bottom = rc.bottom - m - sth - m / 2;
    top = lbl_layout(top, m, rc.right);   /* the "Show:" filter row */
    int dw = rc.right * 2 / 5;                                   /* the details pane: 40%, within limits */
    if (dw < ui_px(g_main, 260)) dw = ui_px(g_main, 260);
    if (dw > ui_px(g_main, 420)) dw = ui_px(g_main, 420);
    if (rc.right - dw < ui_px(g_main, 300)) dw = rc.right / 2;
    MoveWindow(g_list, m, top, rc.right - dw - 2 * m, bottom - top, TRUE);
    ListView_SetColumnWidth(g_list, LCOL_STATE, LVSCW_AUTOSIZE_USEHEADER);   /* State takes the rest */
    if (g_details) MoveWindow(g_details, rc.right - dw - m / 2, top, dw, bottom - top, TRUE);
    MoveWindow(GetDlgItem(g_main, IDC_STATUS), m, rc.bottom - m - sth, rc.right - 2 * m, sth, TRUE);
}
static void list_columns(void)
{
    static const wchar_t *const names[] = { L"Name", L"Group", L"Type", L"Memory", L"CPUs", L"State" };
    static const int du[] = { 104, 0, 62, 40, 24, 64 };   /* Group: lbl_group_column() */
    ListView_SetExtendedListViewStyle(g_list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP | LVS_EX_SUBITEMIMAGES);
    ui_explorer_theme(g_list);
    for (int i = 0; i <= LCOL_STATE; i++) {
        RECT r = { 0, 0, du[i], 0 };
        MapDialogRect(g_main, &r);
        LVCOLUMNW c;
        memset(&c, 0, sizeof c);
        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;
        c.fmt = i == 3 || i == 4 ? LVCFMT_RIGHT : LVCFMT_LEFT;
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
    if (!vm_start(i, err, sizeof err)) { if (err[0]) ask(g_main, MB_OK | MB_ICONERROR, "Cannot start: %s", err); list_refresh(NULL); return; }
    list_refresh(NULL);
    if (g_path_notes[0]) ask(g_main, MB_OK | MB_ICONINFORMATION, "%s", g_path_notes);
    if (g_usb_notes[0]) ask(g_main, MB_OK | MB_ICONWARNING, "The VM started, but:\n\n%s", g_usb_notes);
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
    static char msg[4000];
    static MgrVbox x;
    if (!vbox_read(f, &x, msg, sizeof msg)) { ask(g_main, MB_OK | MB_ICONERROR, "%s", msg); return; }
    ImportAsk ia = { &x, 0 };
    if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_IMPORT), g_main, import_proc, (LPARAM)&ia) != IDOK) return;
    if (!import_from(f, &x, ia.copy, dir, msg, sizeof msg)) { ask(g_main, MB_OK | MB_ICONERROR, "%s", msg); return; }
    list_refresh(dir);
    ask(g_main, MB_OK | MB_ICONINFORMATION, "%s", msg);
}

#include "manager_service_win.h"   /* services, Open screen, Shut down */
#include "manager_snap_win.h"      /* the Snapshots window */
#include "manager_capt.h"          /* the Captures window: names, folder, sorting */
#include "manager_capt_win.h"      /* the Captures window */
#include "manager_cmdline_win.h"   /* Show command line... */
#include "manager_vmops_win.h"     /* right-click menu, Save state, Clone..., Size... */
#include "manager_ova_win.h"       /* Import > Appliance (OVA/OVF)... */
#include "manager_ovx_win.h"       /* a VM's Export as appliance (OVA)... */

static INT_PTR CALLBACK main_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    if (upd_main_msg(d, m, w, l)) return TRUE;
    switch (m) {
    case WM_INITDIALOG: {
        g_main = d;
        g_list = GetDlgItem(d, IDC_LIST);
        SetWindowTextA(d, "VirtualSlop VM Manager " VSLOP_VERSION);
        HICON ic = LoadIconW(g_inst, MAKEINTRESOURCEW(IDI_APP));
        if (!ic) ic = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
        SendMessageW(d, WM_SETICON, ICON_BIG, (LPARAM)ic);
        HICON sm = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                     GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
        SendMessageW(d, WM_SETICON, ICON_SMALL, (LPARAM)(sm ? sm : ic));
        ui_tb_create();
        ui_details_create();
        lbl_filter_create();
        SetTimer(d, TIMER_GUEST_IP, GUEST_IP_MS, NULL);
        list_columns();
        ui_list_images();
        layout_main();
        return TRUE;
    }
    case WM_SIZE: layout_main(); return TRUE;
    case WM_DPICHANGED: {
        RECT *r = (RECT *)l;
        SetWindowPos(d, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        ui_tb_images();
        ui_list_images();
        ui_details_fonts();
        list_columns();
        layout_main();
        ui_details_update();
        return TRUE;
    }
    case WM_GETMINMAXINFO: {
        RECT r = { 0, 0, 420, 260 };   /* the toolbar's buttons and some of the list */
        if (g_main) { MapDialogRect(d, &r); ((MINMAXINFO *)l)->ptMinTrackSize.x = r.right; ((MINMAXINFO *)l)->ptMinTrackSize.y = r.bottom; }
        return TRUE;
    }
    case WM_ACTIVATEAPP:   /* back from a terminal: vslop start/stop may have changed states (not under a modal dialog, which holds a VM) */
        /* posted: this one is also sent while a dialog closes, in the middle
         * of a function that still holds a VM of the list read before */
        if (w && g_list && IsWindowEnabled(d)) PostMessageW(d, WM_APP_REREAD, 0, 0);
        return FALSE;
    case WM_APP_REREAD:
        if (g_list && IsWindowEnabled(d)) list_refresh(NULL);
        return TRUE;
    case WM_APP_EXITED: on_exited((int)w); return TRUE;
    case WM_APP_VMOPDONE: vo_save_done((VoJob *)l); return TRUE;
    case WM_APP_CLPROG: free((void *)l); return TRUE;   /* Save state's lines: only the end is shown */
    case WM_TIMER:
        if (w >= 100 && w < 100 + MAX_RUN) on_stop_timeout((int)w - 100);
        else if (w == TIMER_GUEST_IP) guest_ip_poll(1);
        return TRUE;
    case WM_NOTIFY: {
        NMHDR *h = (NMHDR *)l;
        if (ui_tb_tooltip(h)) return TRUE;
        if (h->idFrom == IDC_LIST) {
            if (h->code == LVN_ITEMCHANGED) update_buttons();
            else if (h->code == NM_DBLCLK && selected() >= 0) {
                if (run_find(g_vms[selected()].dir) < 0) do_start();
            } else if (h->code == LVN_KEYDOWN && ((NMLVKEYDOWN *)l)->wVKey == VK_DELETE) do_delete();
            else if (h->code == NM_RCLICK) do_vm_menu();
            else if (h->code == LVN_COLUMNCLICK) lbl_column_click(((NMLISTVIEW *)l)->iSubItem);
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
        case IDC_TAGFILTER: if (HIWORD(w) == CBN_SELCHANGE) lbl_filter_pick(); return TRUE;
        case IDM_VM_CMDLINE: do_cmdline(); return TRUE;   /* the details pane's link */
        case IDC_SETTINGS: do_settings(); return TRUE;
        case IDC_START: do_start(); return TRUE;
        case IDC_STOP: {
            int i = selected(), r = i >= 0 ? run_find(g_vms[i].dir) : -1;
            if (r >= 0 && ask(g_main, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2,
                              "Turn \"%s\" off now?\n\nThis is pulling the plug: the guest is not asked to shut down, and anything "
                              "it has not saved is lost. Use Shut down to let it close itself.", g_vms[i].vm.name) == IDYES)
                vm_stop(r);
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
        case IDC_PAUSE: do_pause(); return TRUE;
        case IDC_REC: do_media(1); return TRUE;
        case IDC_DELETE: do_delete(); return TRUE;
        case IDC_IMPORT: do_import_menu(); return TRUE;
        case IDC_FOLDER: { int i = selected(); if (i >= 0) ShellExecuteW(d, L"open", g_vms[i].dir, NULL, NULL, SW_SHOWNORMAL); return TRUE; }
        case IDC_LOG: { int i = selected(); if (i >= 0) show_log(g_vms[i].dir); return TRUE; }
        case IDC_SNAPS: do_snapshots(); return TRUE;
        case IDC_CAPTS: do_captures(); return TRUE;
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
static volatile int g_st_line;   /* the last check reached, for the watchdog */
#define ST(c, ...) do { g_st_checks++; g_st_line = __LINE__; if (!(c)) { g_st_fail++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } } while (0)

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

/* Set the access list of a file or folder as Explorer and icacls do:
 * "D:P" is cut from the folder above, "D:" goes on inheriting from it
 * beside the entries given. 0 or a Win32 error. */
static DWORD st_set_list(const wchar_t *path, const wchar_t *sddl)
{
    PSECURITY_DESCRIPTOR sd = NULL;
    PACL d = NULL;
    BOOL has = FALSE, def = FALSE;
    DWORD e = 0;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, NULL)) return GetLastError();
    if (!GetSecurityDescriptorDacl(sd, &has, &d, &def)) e = GetLastError();
    else if (!has || !d) e = ERROR_INVALID_ACL;
    else e = SetNamedSecurityInfoW((LPWSTR)path, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION |
                                   (wcsncmp(sddl, L"D:P", 3) ? UNPROTECTED_DACL_SECURITY_INFORMATION : PROTECTED_DACL_SECURITY_INFORMATION),
                                   NULL, NULL, d, NULL);
    LocalFree(sd);
    return e;
}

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
    if ((GetWindowLongPtrW(h, GWL_STYLE) & WS_CAPTION) == WS_CAPTION) {
        /* the title bar with the window's icon, drawn by Windows itself
         * (WM_PRINT leaves it out for a hidden window under Wine) */
        RECT cr;
        POINT o = { 0, 0 };
        GetClientRect(h, &cr);
        ClientToScreen(h, &o);
        int bx = o.x - r.left, top = o.y - r.top;
        RECT cap = { bx, bx, wd - bx, top };
        if (cap.bottom > cap.top) DrawCaption(h, mdc, &cap, DC_ACTIVE | DC_ICON | DC_TEXT | DC_GRADIENT);
    }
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
/* --selftest: one ustar member (a plain file) of n bytes appended at *at
 * in out (room checked by the caller), for a small .ova */
static void st_tar_add(uint8_t *out, size_t *at, const char *name, const void *data, size_t n)
{
    uint8_t *h = out + *at;
    memset(h, 0, 512);
    snprintf((char *)h, 100, "%s", name);
    snprintf((char *)h + 100, 8, "%07o", 0644u);
    snprintf((char *)h + 108, 8, "%07o", 0u);
    snprintf((char *)h + 116, 8, "%07o", 0u);
    snprintf((char *)h + 124, 12, "%011llo", (unsigned long long)n);
    snprintf((char *)h + 136, 12, "%011o", 0u);
    h[156] = '0';
    memcpy(h + 257, "ustar\0" "00", 8);
    memset(h + 148, ' ', 8);
    unsigned sum = 0;
    for (int i = 0; i < 512; i++) sum += h[i];
    snprintf((char *)h + 148, 8, "%06o", sum);
    memcpy(out + *at + 512, data, n);
    *at += 512 + (n + 511) / 512 * 512;
    memset(out + *at - ((512 - n % 512) % 512), 0, (512 - n % 512) % 512);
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

/* a stand-in TCP control port for one connection: what came in, and the
 * greeting it answers the first line with */
typedef struct { SOCKET l; const char *greet; char got[256]; int ngot; } StCtl;
static DWORD WINAPI st_ctl_srv(LPVOID p)
{
    StCtl *c = (StCtl *)p;
    SOCKET s = accept(c->l, NULL, NULL);
    if (s == INVALID_SOCKET) return 0;
    DWORD tmo = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
    int lines = 0;
    char ch;
    while (c->ngot < (int)sizeof c->got - 1 && recv(s, &ch, 1, 0) == 1) {
        c->got[c->ngot++] = ch;
        if (ch != '\n') continue;
        lines++;
        char r[128];
        snprintf(r, sizeof r, "%s\n", lines == 1 ? c->greet : "OK reset");
        if (lines <= 2) send(s, r, (int)strlen(r), 0);
        else break;
    }
    closesocket(s);
    return 0;
}

/* --selftest's watchdog: a step that blocks (a dialog nobody answers, a
 * shell call that waits) ends the run with where it stopped, instead of
 * CI's job running into its own time limit with nothing printed */
/* --selftest: processes it started (stand-in VMs, vslop.exe) that are still
 * running at its end, and their children: named, stopped and counted as a
 * failure. A runner's "Start-Process -Wait" waits for every one of them,
 * so a leftover would hold CI's job until its time limit with nothing
 * printed. Returns how many were left. */
static int st_reap(void)
{
    DWORD mine[64];
    int nm = 0, left = 0;
    mine[nm++] = GetCurrentProcessId();
    for (int round = 0; round < 8; round++) {   /* children, then theirs */
        HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (sn == INVALID_HANDLE_VALUE) break;
        PROCESSENTRY32W pe;
        pe.dwSize = sizeof pe;
        int added = 0;
        for (BOOL ok = Process32FirstW(sn, &pe); ok; ok = Process32NextW(sn, &pe)) {
            int parent = 0, known = 0;
            for (int i = 0; i < nm; i++) {
                if (pe.th32ParentProcessID == mine[i]) parent = 1;
                if (pe.th32ProcessID == mine[i]) known = 1;
            }
            if (!parent || known || nm >= 64) continue;
            mine[nm++] = pe.th32ProcessID;
            added++;
            char name[MAX_PATH];
            w2u(pe.szExeFile, name, sizeof name);
            printf("selftest: FAIL a process the self-test started was still running at its end: %s (pid %lu); stopped\n", name, (unsigned long)pe.th32ProcessID);
            HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
            if (h) { TerminateProcess(h, 1); CloseHandle(h); }
            left++;
        }
        CloseHandle(sn);
        if (!added) break;
    }
    fflush(stdout);
    return left;
}

/* --selftest crashed: what, where (offsets in vslop-manager.exe, for
 * addr2line with its image base added) and the last check that was reached;
 * else a runner's log has only the exit code */
static LONG WINAPI st_crashed(EXCEPTION_POINTERS *x)
{
    char *base = (char *)GetModuleHandleW(NULL);
    const EXCEPTION_RECORD *r = x->ExceptionRecord;
    void *f[40];
    int n = CaptureStackBackTrace(0, 40, f, NULL);
    printf("selftest: FAIL crashed: %08lX at %p (vslop-manager.exe+0x%llx), access %llu of %p, thread %lu; after the check at line %d, the last note: %s\n",
           (unsigned long)r->ExceptionCode, r->ExceptionAddress, (unsigned long long)((char *)r->ExceptionAddress - base),
           r->NumberParameters > 1 ? (unsigned long long)r->ExceptionInformation[0] : 0ull,
           r->NumberParameters > 1 ? (void *)r->ExceptionInformation[1] : NULL, (unsigned long)GetCurrentThreadId(), g_st_line, g_st_said);
    for (int i = 0; i < n; i++) {
        HMODULE m = NULL;
        wchar_t w[MAX_PATH] = L"?";
        char name[MAX_PATH * 3];
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)f[i], &m)) GetModuleFileNameW(m, w, MAX_PATH);
        const wchar_t *t = wcsrchr(w, L'\\');
        w2u(t ? t + 1 : w, name, sizeof name);
        printf("selftest: crash frame %d: %s+0x%llx\n", i, name, (unsigned long long)((char *)f[i] - (char *)m));
    }
    fflush(stdout);
    return EXCEPTION_EXECUTE_HANDLER;   /* ends the process with the exception's code */
}
static DWORD WINAPI st_watchdog(LPVOID arg)
{
    (void)arg;
    Sleep(15 * 60 * 1000);
    st_reap();
    printf("selftest: FAIL timed out after 15 minutes; the last check reached was at line %d, the last note: %s\n", g_st_line, g_st_said);
    fflush(stdout);
    ExitProcess(3);
    return 0;
}

/* --selftest: a VDI 1.1 header valid for the runtime parser's checks
 * (disk_vdi.c vdi_hdr) and the Move guard's mirror of them */
static void st_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void st_make_vdi(const wchar_t *p, uint32_t type, const uint8_t uuid[16], const uint8_t puuid[16])
{
    uint8_t h[0x2000];
    memset(h, 0, sizeof h);
    memcpy(h, "<<< Oracle VM VirtualBox Disk Image >>>\n", 40);
    st_wr32(h + 0x40, 0xBEDA107Fu);                                    /* signature */
    st_wr32(h + 0x44, 0x00010001u);                                    /* version 1.1 */
    st_wr32(h + 0x48, 0x180);                                          /* header size (UUIDs present) */
    st_wr32(h + 0x4C, type);                                           /* image type */
    st_wr32(h + 0x154, 0x200);                                         /* block map offset */
    st_wr32(h + 0x158, 0x1000);                                        /* data offset */
    st_wr32(h + 0x170, 0x100000);                                      /* disk size 1 MB */
    st_wr32(h + 0x178, 0x100000);                                      /* block size 1 MB */
    st_wr32(h + 0x180, 1);                                             /* 1 block */
    st_wr32(h + 0x184, 0);                                             /* none allocated */
    if (uuid) memcpy(h + 0x188, uuid, 16);
    if (puuid) memcpy(h + 0x1A8, puuid, 16);
    write_file_w(p, (const char *)h, sizeof h);
}
/* --selftest, 0.6: the command line shown (manager_cmdline_win.h) for a VM
 * with a control token and a token in its extra options - never shown, and
 * the cmd.exe form splits (CommandLineToArgvW) into exactly what vm_start()
 * runs; then groups and tags (manager_labels_win.h): Settings writes
 * labels.cfg, the list's Group column, order and filter, a hostile file */
static int st_split_back(const char *line, char back[][MGR_PATH], int max)
{
    wchar_t *w = (wchar_t *)malloc(40000 * sizeof(wchar_t));
    int argc = 0;
    if (!w || !u2w(line, w, 40000)) { free(w); return -1; }
    wchar_t **argv = CommandLineToArgvW(w, &argc);
    for (int i = 0; argv && i < argc && i < max; i++) w2u(argv[i], back[i], MGR_PATH);
    if (argv) LocalFree(argv);
    free(w);
    return argv ? argc : -1;
}
static int st_rows(void) { return ListView_GetItemCount(g_list); }
static int st_pick_filter(const wchar_t *text)
{
    int at = (int)SendMessageW(g_lbl_combo, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)text);
    if (at < 0) return 0;
    SendMessageW(g_lbl_combo, CB_SETCURSEL, (WPARAM)at, 0);
    SendMessageW(g_main, WM_COMMAND, MAKEWPARAM(IDC_TAGFILTER, CBN_SELCHANGE), (LPARAM)g_lbl_combo);
    return 1;
}
static void st_labels_cmdline(HWND mw, const wchar_t *lib, const char *name1, const wchar_t *dir1)
{
    static char line[40000], back[600][MGR_PATH], err[600], t8[WPATH], notes[2000];
    static char store[MGR_RUN_ARGS][MGR_PATH];
    const char *args[MGR_RUN_ARGS];
    wchar_t p[WPATH];
    unsigned fl;
    list_refresh(dir1);
    int i = find_vm(name1);
    ST(i >= 0, "the first VM for the command line");
    if (i < 0) return;
    /* the secrets: vm.cfg's control token, a token in manager.cfg's extra options */
    MgrVm sv = g_vms[i].vm;
    sv.control_port = 5601;
    snprintf(sv.control_token, sizeof sv.control_token, "STSECRETCFG");
    snprintf(sv.extra, sizeof sv.extra, "--echo -serial tcp:5602,token=STSECRETXTRA \"x y\"");
    ST(vm_save(g_vms[i].dir, &sv, err, sizeof err), "save the VM with tokens: %s", err);
    list_refresh(dir1);
    i = find_vm(name1);
    if (i < 0) return;
    char exe8[WPATH], cfg8[WPATH], fname[MGR_NAME * 3];
    vm_run_strings(&g_vms[i], exe8, cfg8, fname);
    int na = mgr_run_args(&g_vms[i].vm, fname, exe8, cfg8, args, store, MGR_RUN_ARGS);
    static wchar_t real[32768];
    ST(na > 3 && build_cmdline(args, na, real, 32768), "the command vm_start() runs");
    for (int sh = 0; sh < 2; sh++)
        for (int ex = 0; ex < 2; ex++) {
            int ok = cl_text_for(&g_vms[i], sh, ex, line, sizeof line, &fl, err, sizeof err);
            ST(ok, "command line %d %d: %s", sh, ex, err);
            ST(!strstr(line, "STSECRET") && (fl & MGR_SC_HIDDEN), "form %d %d: no secret, said hidden: %s", sh, ex, line);
            if (sh == MGR_SH_CMD && !ex) {   /* Windows' own split of the shown line = the started one, hidden */
                int m = st_split_back(line, back, 600), m2 = 0;
                static char rb[600][MGR_PATH];
                static char rl[40000];
                ST(w2u(real, rl, sizeof rl) && (m2 = st_split_back(rl, rb, 600)) == na, "the real line splits back: %d", m2);
                ST(m == na, "the shown line: %d arguments of %d: %s", m, na, line);
                for (int k = 0; k < m && k < na; k++) {
                    char want[MGR_PATH];
                    mgr_secret_hide(rb[k], want, sizeof want);
                    ST(!strcmp(back[k], want), "argument %d: shown [%s], started [%s] hidden [%s]", k, back[k], rb[k], want);
                }
            }
            if (sh == MGR_SH_CMD && ex) {
                int m = st_split_back(line, back, 600), ctl = 0, cfgarg = 0;
                for (int k = 0; k + 1 < m; k++) { ctl |= !strcmp(back[k], "-control") && !strcmp(back[k + 1], "5601,token=" MGR_HIDDEN); cfgarg |= !strcmp(back[k], "-config"); }
                ST(ctl && !cfgarg && (fl & MGR_SC_EXPANDED), "expanded: vm.cfg's -control with the token hidden, no -config: %s", line);
            }
            if (sh == MGR_SH_PS) ST(!strncmp(line, "& ", 2) && strstr(line, " -attach "), "PowerShell: %s", line);
        }
    /* the dialog */
    g_cl.it = &g_vms[i];
    g_cl.shell = MGR_SH_CMD;
    g_cl.expanded = 0;
    HWND cd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_CMDLINE), mw, cl_proc, 0);
    ST(cd != NULL, "the command line dialog");
    if (cd) {
        cl_text_for(&g_vms[i], MGR_SH_CMD, 0, line, sizeof line, &fl, err, sizeof err);
        get_text8(cd, IDC_CMD_TEXT, t8, sizeof t8);
        ST(!strcmp(t8, line), "the dialog shows the cmd.exe form: %s", t8);
        get_text8(cd, IDC_CMD_NOTE, notes, sizeof notes);
        ST(strstr(notes, MGR_HIDDEN) != NULL, "the dialog says what is hidden: %s", notes);
        get_text8(cd, IDC_CMD_INTRO, notes, sizeof notes);
        ST(strstr(notes, "vslop start") != NULL, "the dialog names vslop start: %s", notes);
        SendMessageW(cd, WM_COMMAND, MAKEWPARAM(IDC_CMD_COPY, BN_CLICKED), 0);
        wchar_t bt[32];
        GetDlgItemTextW(cd, IDC_CMD_COPY, bt, 32);
        if (!wcscmp(bt, L"Copied") && OpenClipboard(mw)) {
            HANDLE cb = GetClipboardData(CF_UNICODETEXT);
            const wchar_t *cw = cb ? (const wchar_t *)GlobalLock(cb) : NULL;
            char c8[WPATH] = "";
            if (cw) { w2u(cw, c8, sizeof c8); GlobalUnlock(cb); }
            CloseClipboard();
            ST(!strcmp(c8, line), "Copy put the line on the clipboard: %s", c8);
        } else say("selftest: no clipboard here, Copy not checked");
        ShowWindow(cd, SW_SHOW);
        join_w(p, lib, L"dialog-cmdline.bmp"); ST(save_bmp(cd, p), "command line dialog picture");
        CheckRadioButton(cd, IDC_CMD_SHCMD, IDC_CMD_SHPS, IDC_CMD_SHPS);
        CheckDlgButton(cd, IDC_CMD_EXPAND, BST_CHECKED);
        SendMessageW(cd, WM_COMMAND, MAKEWPARAM(IDC_CMD_EXPAND, BN_CLICKED), 0);
        get_text8(cd, IDC_CMD_TEXT, t8, sizeof t8);
        get_text8(cd, IDC_CMD_NOTE, notes, sizeof notes);
        ST(!strncmp(t8, "& ", 2) && !strstr(t8, "STSECRET") && !strstr(t8, " -config ") && strstr(notes, "For reading"), "PowerShell, expanded: %s / %s", t8, notes);
        join_w(p, lib, L"dialog-cmdline-expanded.bmp"); ST(save_bmp(cd, p), "command line dialog picture, expanded");
        DestroyWindow(cd);
    }

    /* groups and tags through Settings */
    HWND sd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), mw, settings_proc, (LPARAM)&g_vms[i]);
    ST(sd != NULL, "settings for the group");
    if (sd) {
        set_text8(sd, IDC_GEN_GROUP, "  Lab   VMs ");
        set_text8(sd, IDC_GEN_TAGS, "ci, Windows,ci , ");
        ui_set_page(sd, PG_GENERAL);
        ShowWindow(sd, SW_SHOW);
        join_w(p, lib, L"settings-1-general-labels.bmp"); ST(save_bmp(sd, p), "General page with a group picture");
        SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
        DestroyWindow(sd);
    }
    size_t n = 0;
    join_w(p, dir1, L"" MGR_LABELS_FILE);
    char *b = read_file_w(p, MGR_LABELS_MAX_FILE, &n);
    ST(b && strstr(b, "\nformat = 1\n") && strstr(b, "\ngroup = Lab VMs\n") && strstr(b, "\ntag = ci\ntag = Windows\n") && !strstr(b, "tag = ci\ntag = ci"),
       "labels.cfg written: %s", b ? b : "(none)");
    free(b);
    join_w(p, dir1, L"vm.cfg");
    b = read_file_w(p, CFG_MAX_FILE, &n);
    ST(b && !strstr(b, "Lab VMs") && !strstr(b, "group"), "vm.cfg has no group: older vslop reads it");
    free(b);
    sd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), mw, settings_proc, (LPARAM)&g_vms[i]);
    if (sd) {   /* a hidden character refused, nothing written */
        g_st_last_ask[0] = 0;
        set_text8(sd, IDC_GEN_TAGS, "ok, bad\xE2\x80\xAEgpj");
        SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
        ST(strstr(g_st_last_ask, "Tags:") != NULL, "a bidi override in a tag refused: %s", g_st_last_ask);
        DestroyWindow(sd);
    }
    /* a second VM in another group, by hand */
    wchar_t d2[WPATH];
    join_w(d2, lib, L"StLabels");
    mkdirs_w(d2);
    join_w(p, d2, L"vm.cfg"); write_file_w(p, "name = StLabels\nm = 64\n", 23);
    join_w(p, d2, L"" MGR_LABELS_FILE); write_file_w(p, "group = Alpha group\ntag = ci\nlater-key = 1\n", 43);
    list_refresh(dir1);
    i = find_vm(name1);
    int j = find_vm("StLabels");
    ST(i >= 0 && j >= 0 && !strcmp(g_vms[i].vm.lbl.group, "Lab VMs") && g_vms[i].vm.lbl.ntag == 2 && !strcmp(g_vms[j].vm.lbl.group, "Alpha group"),
       "both VMs' labels read");
    if (i < 0 || j < 0) return;
    wchar_t gt[64] = L"";
    ListView_GetItemText(g_list, lbl_row_of(i), LCOL_GROUP, gt, 64);
    ST(!wcscmp(gt, L"Lab VMs"), "the Group column");
    ST(lbl_row_of(j) < lbl_row_of(i), "ordered by group: Alpha group before Lab VMs (%d %d)", lbl_row_of(j), lbl_row_of(i));
    int all = st_rows();
    ST(st_pick_filter(L"Tag: Windows") && st_rows() == 1 && lbl_vm_of(0) == i && selected() == i, "filter Tag: Windows: one row (%d)", st_rows());
    ST(st_pick_filter(L"Tag: ci") && st_rows() == 2, "filter Tag: ci: two rows (%d)", st_rows());
    ST(st_pick_filter(L"Group: Alpha group") && st_rows() == 1 && lbl_vm_of(0) == j, "filter Group: Alpha group (%d)", st_rows());
    ST(st_pick_filter(L"Tag: ci"), "back to ci");
    {
        wchar_t ct[64] = L"";
        GetWindowTextW(g_lbl_combo, ct, 64);
        ST(!wcscmp(ct, L"Tag: ci"), "the filter shows its choice");
    }
    {
        wchar_t stt[600];
        list_refresh(NULL);
        ListView_SetItemState(g_list, -1, 0, LVIS_SELECTED);
        update_buttons();
        GetDlgItemTextW(g_main, IDC_STATUS, stt, 600);
        ST(wcsstr(stt, L"shown: tag ci") != NULL, "the status line says the filter");
        ListView_SetItemState(g_list, lbl_row_of(i), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
    join_w(p, lib, L"window-labels.bmp"); ST(save_bmp(mw, p), "main window with groups, filter and command line picture");
    ST(!IsRectEmpty(&g_ui_cl_link), "the details pane has the command line link");
    ST(st_pick_filter(L"All VMs") && st_rows() == all, "All VMs again: %d rows", st_rows());
    RECT fr, lr;
    GetWindowRect(g_lbl_label, &fr); GetWindowRect(g_list, &lr);
    ST(fr.bottom - fr.top < ui_px(g_main, 48) && lr.top - fr.top < ui_px(g_main, 60), "the filter row is one line high: %ld, the list %ld below",
       (long)(fr.bottom - fr.top), (long)(lr.top - fr.top));
    ST(lbl_row_h(24, 18) == 24 && lbl_row_h(200, 18) == 24 && lbl_row_h(300, 18) == 24 && lbl_row_h(48, 38) == 48 && lbl_row_h(10, 18) == 24,
       "the filter row's height with the combo box not shrunk yet");
    lbl_column_click(0);   /* by name: StLabels before "Test VM..." */
    ST(lbl_row_of(j) < lbl_row_of(i), "ordered by name");
    lbl_column_click(0);
    ST(lbl_row_of(j) > lbl_row_of(i), "by name, reversed");
    lbl_column_click(LCOL_GROUP);
    /* a hostile labels.cfg: not shown, said, never written over */
    static const char hostile[] = "group = a\xE2\x80\xAE" "b\ntag = x\n";
    join_w(p, d2, L"" MGR_LABELS_FILE); write_file_w(p, hostile, sizeof hostile - 1);
    list_refresh(NULL);
    j = find_vm("StLabels");
    ST(j >= 0 && g_vms[j].vm.lbl.ro && !g_vms[j].vm.lbl.group[0] && strstr(g_vms[j].vm.lbl.why, "line 1"), "a hostile labels.cfg: read-only, nothing shown");
    if (j >= 0) {
        sd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), mw, settings_proc, (LPARAM)&g_vms[j]);
        if (sd) {
            ST(!IsWindowEnabled(GetDlgItem(sd, IDC_GEN_GROUP)) && !IsWindowEnabled(GetDlgItem(sd, IDC_GEN_TAGS)), "read-only labels: the fields are off");
            SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
            DestroyWindow(sd);
        }
        b = read_file_w(p, MGR_LABELS_MAX_FILE, &n);
        ST(b && n == sizeof hostile - 1 && !memcmp(b, hostile, n), "the hostile file is left as it was");
        free(b);
    }
    /* clean up: the second VM gone, the first one's labels and tokens away (labels.cfg removed) */
    join_w(p, d2, L"vm.cfg"); DeleteFileW(p);
    join_w(p, d2, L"" MGR_LABELS_FILE); DeleteFileW(p);
    RemoveDirectoryW(d2);
    list_refresh(dir1);
    i = find_vm(name1);
    if (i < 0) return;
    sv = g_vms[i].vm;
    memset(&sv.lbl, 0, sizeof sv.lbl);
    sv.extra[0] = 0;
    ST(vm_save(g_vms[i].dir, &sv, err, sizeof err), "save without labels: %s", err);
    join_w(p, dir1, L"" MGR_LABELS_FILE);
    ST(!file_exists_w(p), "no labels: labels.cfg removed");
    list_refresh(dir1);
}

/* Settings open while the list is read again (list_refresh() frees g_vms; a
 * VM folder that sorts first moves the open VM's entry): OK still saves the
 * VM the window was opened for, and no other. The window once kept a pointer
 * into g_vms: this saved the other VM, or crashed on freed memory. */
static void st_settings_refresh(HWND mw, const wchar_t *lib, const char *name1, const wchar_t *dir1)
{
    static const char other[] = "name = AAA refresh\nm = 64\n";
    wchar_t d2[WPATH], p[WPATH];
    char err[300];
    list_refresh(dir1);
    int i = find_vm(name1);
    ST(i >= 0, "the first VM for Settings over a refresh");
    if (i < 0) return;
    MgrVm keep = g_vms[i].vm;
    HWND sd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), mw, settings_proc, (LPARAM)&g_vms[i]);
    ST(sd != NULL, "settings over a refresh");
    if (!sd) return;
    join_w(d2, lib, L"AAA refresh");
    mkdirs_w(d2);
    join_w(p, d2, L"vm.cfg");
    write_file_w(p, other, sizeof other - 1);
    list_refresh(NULL);
    set_text8(sd, IDC_GEN_NOTE, "saved after a refresh");
    SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
    DestroyWindow(sd);
    size_t n = 0;
    char *b = read_file_w(p, CFG_MAX_FILE, &n);
    ST(b && n == sizeof other - 1 && !memcmp(b, other, n), "Settings over a refresh: the VM that moved in is untouched: %s", b ? b : "(none)");
    free(b);
    join_w(p, dir1, L"vm.cfg");
    b = read_file_w(p, CFG_MAX_FILE, &n);
    ST(b && strstr(b, "saved after a refresh"), "Settings over a refresh: saved into its own VM");
    free(b);
    i = find_vm(name1);
    ST(i >= 0 && !strcmp(g_vms[i].vm.desc, "saved after a refresh"), "Settings over a refresh: the list's entry updated");
    /* clean up: the second VM gone, the first one as it was */
    join_w(p, d2, L"vm.cfg"); DeleteFileW(p);
    RemoveDirectoryW(d2);
    ST(vm_save(dir1, &keep, err, sizeof err), "Settings over a refresh: restored: %s", err);
    list_refresh(dir1);
}

/* 0.7.0: the HCS engine from the manager (manager_engine.h,
 * manager_hcs_win.h): Settings > Engine greys by engine_caps() and writes
 * vm.cfg; a start converts the disk first and goes through one elevation
 * prompt only for a GPU partition (declined: one message, nothing runs;
 * under --selftest "runas" is "open"); an elevated VM is switched off
 * through its pipe; vslop's log's requests shown once */
static wchar_t g_st_hcs_dir[WPATH];
static int st_hcs_gone(void) { return run_find(g_st_hcs_dir) < 0; }
static void st_hcs(HWND mw, const wchar_t *lib)
{
    wchar_t *d = g_st_hcs_dir, p[WPATH];
    char err[1200];
    join_w(d, lib, L"Hcs VM");
    mkdirs_w(d);
    vm_dir_private(d);
    {   /* a 3 MB raw disk with data in its first block */
        static char img[3 << 20];
        for (int k = 0; k < 4096; k++) img[k] = (char)(k * 7 + 1);
        join_w(p, d, L"disk.img");
        write_file_w(p, img, sizeof img);
    }
    static const char cfg[] = "format = 2\nname = Hcs VM\nos = windows11\nm = 2048\nhda = disk.img\nnet = user\n";
    join_w(p, d, L"vm.cfg");
    write_file_w(p, cfg, sizeof cfg - 1);
    list_refresh(d);
    int i = find_vm("Hcs VM");
    ST(i >= 0, "the HCS test VM is listed");
    if (i < 0) return;
    HWND sd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), mw, settings_proc, (LPARAM)&g_vms[i]);
    ST(sd != NULL, "settings of the HCS test VM");
    if (!sd) return;
    char t[3072];
    ui_set_page(sd, PG_ENGINE);
    settings_engine(sd, 0);
    char tw[300];
    get_text8(sd, IDC_GPU_NOTE, t, sizeof t);
    get_text8(sd, IDC_TPM_WHY, tw, sizeof tw);
    ST(!IsWindowEnabled(GetDlgItem(sd, IDC_GPU)) && strstr(t, "-engine hcs") && !IsWindowEnabled(GetDlgItem(sd, IDC_HCS_SB)) && !tw[0],
       "Engine: the native engine greys the GPU with engine_caps()'s reason (%s), and HCS's Secure Boot; its TPM file stays (%s)", t, tw);
    SendDlgItemMessageW(sd, IDC_ENGINE, CB_SETCURSEL, 1, 0);
    SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDC_ENGINE, CBN_SELCHANGE), (LPARAM)GetDlgItem(sd, IDC_ENGINE));
    get_text8(sd, IDC_ENGINE_LIMITS, t, sizeof t);
    ST(IsWindowEnabled(GetDlgItem(sd, IDC_GPU)) && IsWindowEnabled(GetDlgItem(sd, IDC_HCS_SB)) && IsDlgButtonChecked(sd, IDC_HCS_SB) &&
       IsDlgButtonChecked(sd, IDC_TPM) && !IsWindowEnabled(GetDlgItem(sd, IDC_TPMFILE)) && strstr(t, "snapshots: ") && strstr(t, "reset: ") &&
       strstr(t, "kept in vm.cfg") && !IsWindowEnabled(GetDlgItem(sd, IDC_GPU3D)) && IsWindowEnabled(GetDlgItem(sd, IDC_AUDIO)) &&
       strstr(t, "Default Switch (NAT; without it, vslop's own"),
       "Engine HCS: GPU and Secure Boot offered, the vTPM on for Windows, its file greyed, 3D greyed, sound offered, the limits listed: %s", t);
    get_text8(sd, 3400, t, sizeof t);
    ST(strstr(t, "Hyper-V's Default Switch") != NULL, "Network page with HCS: the Default Switch said: %s", t);
    SendDlgItemMessageW(sd, IDC_GPU, CB_SETCURSEL, 1, 0);
    SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDC_GPU, CBN_SELCHANGE), (LPARAM)GetDlgItem(sd, IDC_GPU));
    get_text8(sd, IDC_GPU_NOTE, t, sizeof t);
    ST(strstr(t, "administrator") != NULL, "Engine: the GPU partition says it needs administrator rights: %s", t);
    join_w(p, lib, L"settings-11-engine.bmp"); ST(save_bmp(sd, p), "Engine page picture");
    g_st_last_ask[0] = 0;
    SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDC_HCS_CERT_CHECK, BN_CLICKED), 0);
    ST(strstr(g_st_last_ask, "-hcs-cert") && strstr(g_st_last_ask, "check"), "Check runs vslop -hcs-cert check and shows it: %s", g_st_last_ask);
    g_st_runas_err = MGR_RUNAS_DECLINED;
    SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDC_HCS_CERT_CREATE, BN_CLICKED), 0);
    ST(!wcscmp(g_st_runas, L"-hcs-cert create") && strstr(g_st_last_ask, "declined") && strstr(g_st_last_ask, "no certificate"),
       "Add: vslop -hcs-cert create through one elevation prompt; declined: said once: %s", g_st_last_ask);
    {   /* the disk with a BitLocker volume: the switch asks first, "No" (the default) keeps the engine */
        static char img[3 << 20];
        for (int k = 0; k < 4096; k++) img[k] = (char)(k * 7 + 1);
        join_w(p, d, L"disk.img");
        memcpy(img + 3, "-FVE-FS-", 8);
        write_file_w(p, img, sizeof img);
        g_st_last_ask[0] = 0;
        SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
        size_t bn = 0;
        wchar_t cp[WPATH];
        join_w(cp, d, L"vm.cfg");
        char *cb = read_file_w(cp, CFG_MAX_FILE, &bn);
        ST(strstr(g_st_last_ask, "uses BitLocker") && strstr(g_st_last_ask, "recovery key") && strstr(g_st_last_ask, "No: stay on") &&
           cb && !strstr(cb, "engine"), "an engine switch of a BitLocker disk: asked, No kept the engine: %s", g_st_last_ask);
        free(cb);
        memcpy(img + 3, "\x16\x1d\x24\x2b\x32\x39\x40\x47", 8);   /* as it was (k * 7 + 1) */
        write_file_w(p, img, sizeof img);
    }
    g_st_last_ask[0] = 0;
    SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
    ST(!strstr(g_st_last_ask, "BitLocker"), "no BitLocker: no question: %s", g_st_last_ask);
    DestroyWindow(sd);
    size_t n = 0;
    join_w(p, d, L"vm.cfg");
    char *b = read_file_w(p, CFG_MAX_FILE, &n);
    ST(b && strstr(b, "\nengine = hcs\n") && strstr(b, "\ngpu = partition\n") && !strstr(b, "secure-boot") && !strstr(b, "\ntpm"),
       "Engine saved: engine = hcs, gpu = partition, Secure Boot and the vTPM by default:\n%s", b ? b : "(none)");
    free(b);
    list_refresh(d);
    i = find_vm("Hcs VM");
    if (i < 0) return;
    ListView_SetItemState(g_list, lbl_row_of(i), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    update_buttons();
    GetDlgItemTextA(g_main, IDC_STATUS, t, sizeof t);
    ST(strstr(t, "no snapshots or save state") && strstr(t, "Hyper-V cannot save a VM that has a GPU partition"),
       "the main window says why snapshots are greyed: %s", t);
    {   /* a guest tools disc of another build than the one next to the manager: asked, Yes puts the bundled one in */
        static char iso[40 * 2048];
        memset(iso, 0, sizeof iso);
        memcpy(iso + 16 * 2048, "\x01" "CD001" "\x01", 7);
        memset(iso + 16 * 2048 + 40, ' ', 32);
        memcpy(iso + 16 * 2048 + 40, "VSLOP_TOOLS", 11);
        char b8[MGR_PATH];
        wchar_t bw[WPATH], tw[WPATH], tp[WPATH];
        tools_default(b8, sizeof b8);
        u2w(b8, bw, WPATH);
        int made = !file_exists_w(bw) && write_file_w(bw, iso, sizeof iso);
        iso[39 * 2048] = 1;   /* the VM's: another build */
        join_w(tw, d, L"toolsvm");
        CreateDirectoryW(tw, NULL);
        join_w(tp, tw, L"old.iso");
        write_file_w(tp, iso, sizeof iso);
        join_w(tp, tw, L"vm.cfg");
        write_file_w(tp, "format = 2\nname = Tools VM\ncdrom = old.iso\n", 43);
        static VmItem tv;
        memset(&tv, 0, sizeof tv);
        wcscpy(tv.dir, tw);
        w2u(tw, tv.dir8, sizeof tv.dir8);
        g_st_last_ask[0] = 0;
        ST(vm_load(&tv) && tools_disc_offer(&tv) && strstr(g_st_last_ask, "guest tools disc of another version") &&
           strstr(g_st_last_ask, "Use the guest tools disc that came with this vslop"), "an old tools disc: asked: %s", g_st_last_ask);
        size_t tn = 0;
        char *tb = read_file_w(tp, 4096, &tn);
        ST(tb && !strstr(tb, "cdrom") && strstr(tb, "guest-tools = ") && strstr(tb, "vslop-tools.iso"),
           "Yes: the bundled disc in its place: %s", tb ? tb : "(none)");
        free(tb);
        g_st_last_ask[0] = 0;
        ST(vm_load(&tv) && tools_disc_offer(&tv) && !g_st_last_ask[0], "the bundled disc: no question: %s", g_st_last_ask);
        join_w(tp, tw, L"old.iso"); DeleteFileW(tp);
        join_w(tp, tw, L"vm.cfg"); DeleteFileW(tp);
        RemoveDirectoryW(tw);
        if (made) DeleteFileW(bw);
    }
    /* the start: the disk converted (asked first), then the elevation prompt, declined */
    g_st_admin = 0;
    g_st_runas[0] = 0;
    ST(!vm_start(i, err, sizeof err) && strstr(err, "declined") && run_find(d) < 0, "a declined prompt: not started, said once: %s", err);
    {
        char os[200], want[240];
        wchar_t ww[240];
        ST(user_sid(os, sizeof os), "this user's SID");
        snprintf(want, sizeof want, "-attach-owner %s ", os);
        u2w(want, ww, 240);
        ST(wcsstr(g_st_runas, ww) != NULL, "the elevated command says whose VM it is: %ls", g_st_runas);
    }
    ST(!wcsncmp(g_st_runas, L"-console-log ", 13) && wcsstr(g_st_runas, L"console.log") && wcsstr(g_st_runas, L"-config") &&
       wcsstr(g_st_runas, L"-control pipe:"), "the elevated command, its messages to console.log: %ls", g_st_runas);
    join_w(p, d, L"disk.vhd");
    b = read_file_w(p, 8u << 20, &n);
    ST(b && n > 1024 && !memcmp(b, "conectix", 8) && !memcmp(b + n - 512, "conectix", 8), "the disk converted into disk.vhd (%u bytes)", (unsigned)n);
    free(b);
    join_w(p, d, L"disk.vhd.part");
    ST(!file_exists_w(p), "no .part left");
    /* accepted: started that way, switched off through its control pipe */
    join_w(p, d, L"manager.cfg");
    write_file_w(p, "debug = hcs\nextra = --window\n", 29);
    g_st_runas_err = 0;
    g_st_last_ask[0] = 0;
    ST(vm_start(i, err, sizeof err), "the elevated start: %s", err);
    ST(wcsstr(g_st_runas, L"-console-debug hcs "), "Settings > Debug passed through the elevation: %ls", g_st_runas);
    ST(!strstr(g_st_last_ask, "Convert now"), "no second conversion: %s", g_st_last_ask);
    int slot = run_find(d);
    ST(slot >= 0 && g_run[slot].elevated, "running, marked elevated");
    join_w(p, d, L"console.log");
    b = read_file_w(p, 4096, &n);
    ST(b && strstr(b, "started as administrator"), "console.log says where its messages are: %s", b ? b : "(none)");
    free(b);
    if (slot >= 0) {
        g_st_pid = g_run[slot].pid;
        pump(20000, child_has_window);
        vm_stop(slot);
        pump(20000, st_hcs_gone);
        ST(run_find(d) < 0, "the elevated VM switched off through its control pipe");
    }
    /* an elevated run whose console.log holds only the manager's note: said, with where vslop's messages went */
    join_w(p, d, L"console.log");
    write_file_w(p, "vslop-manager: vslop.exe was started as administrator\r\n", 55);
    g_st_last_ask[0] = 0;
    ST(hcs_elevated_log_check(d) && strstr(g_st_last_ask, "wrote nothing to console.log") && strstr(g_st_last_ask, "-console.log"),
       "only the manager's note: said: %s", g_st_last_ask);
    {
        wchar_t fb[WPATH];
        const wchar_t *la = _wgetenv(L"LOCALAPPDATA"), *leaf = wcsrchr(d, L'\\');
        _snwprintf(fb, WPATH - 1, L"%ls\\VirtualSlop", la ? la : L".");
        fb[WPATH - 1] = 0;
        CreateDirectoryW(fb, NULL);
        _snwprintf(fb, WPATH - 1, L"%ls\\VirtualSlop\\%ls-console.log", la ? la : L".", leaf ? leaf + 1 : d);
        fb[WPATH - 1] = 0;
        write_file_w(fb, "vslop: x\r\n", 10);
        g_st_last_ask[0] = 0;
        ST(hcs_elevated_log_check(d) && strstr(g_st_last_ask, "They are in") && strstr(g_st_last_ask, "-console.log"),
           "the fallback file named: %s", g_st_last_ask);
        DeleteFileW(fb);
    }
    write_file_w(p, "vslop: y\r\n", 10);
    ST(!hcs_elevated_log_check(d), "a vslop line in console.log: nothing said");
    ST(!mgr_log_vslop_silent("vslop-manager: x\nvslop: y\n") && mgr_log_vslop_silent("vslop-manager: x\r\n") && mgr_log_vslop_silent(NULL),
       "a vslop line found");
    /* without a GPU partition: a prompt only while the user is not in "Hyper-V Administrators", explained first */
    join_w(p, d, L"vm.cfg");
    b = read_file_w(p, CFG_MAX_FILE, &n);
    char *gl = b ? strstr(b, "gpu = partition\n") : NULL;
    if (gl) { memmove(gl, gl + 16, strlen(gl + 16) + 1); write_file_w(p, b, strlen(b)); }
    free(b);
    ST(gl != NULL, "GPU partition taken out of vm.cfg");
    list_refresh(NULL);
    i = find_vm("Hcs VM");
    g_st_hvadmin = 1;
    g_st_runas[0] = 0;
    g_st_rights_shown = 0;
    ST(i >= 0 && vm_start(i, err, sizeof err), "in the group: started: %s", err);
    slot = run_find(d);
    ST(slot >= 0 && !g_run[slot].elevated && !g_st_runas[0] && !g_st_rights_shown, "in the group: no prompt, no explanation");
    join_w(p, d, L"vm.cfg");
    b = read_file_w(p, CFG_MAX_FILE, &n);
    ST(b && strstr(b, "\nhcs-mac = 00:15:5d:"), "the network adapter's MAC made once and kept in vm.cfg:\n%s", b ? b : "(none)");
    free(b);
    if (slot >= 0) {
        g_st_pid = g_run[slot].pid;
        pump(20000, child_has_window);
        vm_stop(slot);
        pump(20000, st_hcs_gone);
    }
    g_st_hvadmin = 0;
    g_st_hvadmin_pending = 0;
    g_st_rights_choice = 2;   /* Cancel */
    ST(!vm_start(i, err, sizeof err) && strstr(err, "you chose Cancel") && !g_st_runas[0] && g_st_rights_shown == 1 && run_find(d) < 0,
       "not in the group, the explanation cancelled: not started, no prompt: %s", err);
    ST(strstr(g_st_last_ask, MGR_HVADMINS_CMD) && strstr(g_st_last_ask, "all Hyper-V VMs"), "the explanation: %s", g_st_last_ask);
    g_st_rights_choice = 0;   /* Continue; the prompt declined */
    g_st_runas_err = MGR_RUNAS_DECLINED;
    ST(!vm_start(i, err, sizeof err) && strstr(err, "declined") && strstr(err, "Hyper-V Administrators") && g_st_rights_shown == 2 &&
       !wcsncmp(g_st_runas, L"-console-log ", 13) && run_find(d) < 0, "not in the group: explained, then the prompt (declined: cancelled): %s", err);
    g_st_runas[0] = 0;
    ST(!vm_start(i, err, sizeof err) && g_st_rights_shown == 2 && g_st_runas[0], "the explanation once per manager run, the prompt each start");
    g_hcs_rights_explained = 0;   /* as in a new manager run: "don't show again" */
    g_st_hvadmin_pending = 1;
    g_st_rights_choice = 1;
    ST(!vm_start(i, err, sizeof err) && g_st_rights_shown == 3 && strstr(g_st_last_ask, "Sign out") && g_set.hcs_rights_note_off,
       "pending: sign out and in; don't show again ticked: %s", g_st_last_ask);
    b = read_file_w(g_set_path, CFG_MAX_FILE, &n);
    ST(b && strstr(b, "\nhcs-rights-note = off\n"), "don't show again saved in the manager's settings");
    free(b);
    g_hcs_rights_explained = 0;
    memset(&g_set, 0, sizeof g_set);
    settings_load();
    ST(g_set.hcs_rights_note_off && !vm_start(i, err, sizeof err) && g_st_rights_shown == 3, "and read back: not shown again");
    g_set.hcs_rights_note_off = 0;
    settings_save();
    g_st_rights_choice = 0;
    g_st_hvadmin = 1;
    g_st_hvadmin_pending = -1;
    g_st_admin = -1;
    /* the requests in vslop's log, the group's once */
    static const char grp[] = "vslop: -engine hcs: Windows lets only administrators and members of the \"Hyper-V Administrators\" group use its\n"
                              "Host Compute Service. Add yourself once, from an elevated prompt, then sign out and in again:\n"
                              "    net localgroup \"Hyper-V Administrators\" %USERNAME% /add\n";
    join_w(p, d, L"console.log");
    write_file_w(p, grp, sizeof grp - 1);
    ST(hcs_exit_hint(d) && strstr(g_st_last_ask, MGR_HVADMINS_CMD) && strstr(g_st_last_ask, "sign out"), "the group's command shown: %s", g_st_last_ask);
    ST(!hcs_exit_hint(d), "the group's message only once");
    static const char cert[] = "vslop: -engine hcs: the VM's window needs the VM worker's TLS certificate, and this computer has none.\n"
                               "Add it once (elevated): vslop -hcs-cert create\n";
    write_file_w(p, cert, sizeof cert - 1);
    g_st_runas[0] = 0;
    ST(hcs_exit_hint(d) && strstr(g_st_last_ask, "certificate") && !g_st_runas[0], "the certificate offered, nothing run without a yes: %s", g_st_last_ask);
    g_st_runas_err = 0;
    vo_rm_plain(d, 0);
    list_refresh(NULL);
}
static char g_st_maxcpus[40];      /* the line the CPUs box saves here */
static int selftest(const wchar_t *libarg)
{
    char err[2000];
    wchar_t lib[WPATH], p[WPATH];
    GetFullPathNameW(libarg, WPATH, lib, NULL);
    mkdirs_w(lib);
    w2u(lib, g_set.library, sizeof g_set.library);
    join_w(g_set_path, lib, L"manager-settings.cfg");
    g_st_hvadmin = 1;   /* HCS starts without a prompt, but where st_hcs() asks otherwise */
    join_w(p, lib, L"OVMF.fd");
    write_file_w(p, "fake firmware", 13);
    w2u(p, g_set.ovmf, sizeof g_set.ovmf);
    ST(settings_save(), "settings save");
    MgrSettings keep = g_set;
    memset(&g_set, 0, sizeof g_set);
    settings_load();
    ST(!strcmp(keep.library, g_set.library) && !strcmp(keep.ovmf, g_set.ovmf), "settings round trip");

    g_st_sparse = 1;   /* a raw disk.img as on NTFS (Wine's drives have no sparse files); 1b below the other way */
    /* the main window, hidden: the same code paths as with a user */
    HWND mw = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_MAIN), NULL, main_proc, 0);
    ST(mw != NULL, "main window");
    if (!mw) return 1;
    char title[128];
    GetWindowTextA(mw, title, sizeof title);
    ST(!strcmp(title, "VirtualSlop VM Manager " VSLOP_VERSION), "main window title carries the version");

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
    ST(g_st_job_tid && g_st_job_tid != GetCurrentThreadId(), "vslop -create ran off the UI thread");

    /* 1b. a library on a drive without sparse files (0.6.1): a growing
     * disk.vdi, named in vm.cfg, listed; New VM's note says why. Then
     * Cancel while vslop -create runs (the stand-in waits): the child is
     * stopped, the partial file and the folder go, nothing is listed. */
    {
        char note[200], fsr[64];
        wchar_t lw[WPATH];
        u2w(g_set.library, lw, WPATH);
        g_st_sparse = 0;
        int real = vol_sparse(lw, fsr, sizeof fsr);
        say("the library's drive: %s, sparse files %s", fsr[0] ? fsr : "?", real > 0 ? "yes" : real == 0 ? "no" : "not known");
        g_st_sparse = 2;
        sparse_note(lw, note, sizeof note);
        ST(strstr(note, "(exFAT) has no sparse files") && strstr(note, ".vdi"), "no sparse files: the note: %s", note);
        HWND ndn = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NEW), g_main, new_proc, (LPARAM)&nv);
        if (ndn) {
            char t[300];
            get_text8(ndn, IDC_DISK_SPARSE, t, sizeof t);
            ST(!strcmp(t, note), "New VM shows the note: %s", t);
            join_w(p, lib, L"new-nosparse.bmp"); save_bmp(ndn, p);
            DestroyWindow(ndn);
        }
        NewVm nvs = nv;
        snprintf(nvs.name, sizeof nvs.name, "USB VM");
        nvs.disk_gb = 30;
        wchar_t dirs[WPATH] = L"";
        ST(create_vm(&nvs, dirs, err, sizeof err), "create_vm without sparse files: %s", err);
        join_w(p, dirs, L"disk.vdi");
        ST(file_exists_w(p), "disk.vdi made by -create without sparse files");
        join_w(p, dirs, L"disk.img");
        ST(!file_exists_w(p), "no disk.img without sparse files");
        list_refresh(NULL);
        int is = find_vm("USB VM");
        ST(is >= 0 && g_vms[is].ok && !strcmp(g_vms[is].vm.hda, "disk.vdi"), "the VM is listed with hda = disk.vdi");
        if (is >= 0) {   /* gone again: the later checks count the VMs */
            char dm[600];
            ST(vm_delete(is, 1, dm, sizeof dm) && !dir_exists_w(dirs), "delete the VM with disk.vdi: %s", dm);
            list_refresh(NULL);
        }
        SetEnvironmentVariableW(L"VSLOP_TEST_SLOW_CREATE", L"1");
        g_st_job_cancel = 1; g_st_job_ticks = 0; g_st_job_tid = 0;
        join_w(g_st_job_shot, lib, L"job.bmp");
        snprintf(nvs.name, sizeof nvs.name, "Cancelled VM");
        DWORD t0 = GetTickCount();
        ST(!create_vm(&nvs, dirs, err, sizeof err) && !strcmp(err, MGR_NEW_CANCELLED), "Cancel during vslop -create: %s", err);
        ST(GetTickCount() - t0 < 15000, "Cancel stopped the child at once (%lu ms)", (unsigned long)(GetTickCount() - t0));
        ST(g_st_job_ticks >= 3, "the UI thread handled messages while vslop -create ran (%d ticks)", g_st_job_ticks);
        ST(g_st_job_tid && g_st_job_tid != GetCurrentThreadId(), "the cancelled job ran off the UI thread");
        join_w(p, lib, L"Cancelled VM");
        ST(!dir_exists_w(p), "Cancel: the new folder is gone");
        join_w(p, lib, L"job.bmp");
        ST(file_exists_w(p), "a picture of the progress window");
        list_refresh(NULL);
        ST(find_vm("Cancelled VM") < 0, "Cancel: nothing listed");
        SetEnvironmentVariableW(L"VSLOP_TEST_SLOW_CREATE", NULL);
        g_st_job_cancel = 0; g_st_job_shot[0] = 0;
        g_st_sparse = 1;
    }

    /* 2. read back through the library scan */
    list_refresh(NULL);
    int i1 = find_vm(name1);
    ST(i1 >= 0 && g_vms[i1].ok, "VM in the list after a scan");
    if (i1 < 0) return 1;
    MgrVm *v = &g_vms[i1].vm;
    ST(v->ram_mb == 8192 && v->cpus == 2 && v->usb && !strcmp(v->net, "user,model=e1000e") && !strcmp(v->tpm, "tpm.state") &&
       !strcmp(v->hda, "disk.img") && !strcmp(v->bios, g_set.ovmf) && !strcmp(v->cdrom, "C:\\iso\\Win 11 \"23H2\".iso") &&
       !strcmp(v->boot, "dc") && !strcmp(v->os, "windows11"), "Windows 11 preset read back");
    ST(!v->nested && mgr_other_get(v, "rtc") && !strcmp(mgr_other_get(v, "rtc"), "local"), "Windows 11 preset: nested off (default), rtc = local");

    /* 3. every setting through save and load */
    MgrVm want = *v;
    want.control_port = 5599;
    snprintf(want.control_token, sizeof want.control_token, "0123456789abcdef");
    want.nshare = 1;
    snprintf(want.share[0], MGR_PATH, "home=C:\\Users\\me,ro");
    snprintf(want.debug, sizeof want.debug, "stat,net,vpcount,boot");
    snprintf(want.extra, sizeof want.extra, "--echo \"x y\" --window");
    snprintf(want.kbd, sizeof want.kbd, "fi");
    memset(want.net, 0, sizeof want.net);   /* compared byte for byte below: no tail of the preset's longer value */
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
        /* an existing list with the grants of a service, of a VM, of
         * strangers (Power Users, another account, every VM) and an
         * inherited entry (security review R1) */
        #define ACL_SVC L"S-1-5-80-1-2-3-4-5"
        #define ACL_VM  L"S-1-5-83-1-11-12-13-14"
        ST(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;OICI;FA;;;S-1-5-32-547)(A;OICI;FR;;;S-1-5-21-9-9-9-1002)"
                                                                  L"(A;OICI;FA;;;" ACL_SVC L")(A;;FA;;;" ACL_VM L")(A;;FR;;;S-1-5-83-0)"
                                                                  L"(A;OICIID;FA;;;WD)(D;;FA;;;S-1-5-32-546)",
                                                                  SDDL_REVISION_1, &osd, NULL), "old SD");
        BOOL pr = FALSE, df = FALSE;
        GetSecurityDescriptorDacl(osd, &pr, &old, &df);
        ST(!wacl_list_private(old, NULL, NULL), "strangers' grants are not private");
        DWORD e = wacl_build(old, NULL, "S-1-5-21-11-22-33-1001", 1, &acl);
        ST(!e && wacl_list_private(acl, NULL, "S-1-5-21-11-22-33-1001"), "the list built is private");
        ST(!e && !wacl_list_private(acl, NULL, NULL), "but not without the extra account");
        ST(!wacl_list_private(NULL, NULL, NULL), "no list at all is not private");
        {   /* what a file keeps besides what its folder gives it: the deny, the service, the VM */
            PACL k = NULL;
            SECURITY_DESCRIPTOR ksd;
            wchar_t *ks = NULL;
            ST(!wacl_keep(old, NULL, &k) && InitializeSecurityDescriptor(&ksd, SECURITY_DESCRIPTOR_REVISION) &&
               SetSecurityDescriptorDacl(&ksd, TRUE, k, FALSE) &&
               ConvertSecurityDescriptorToStringSecurityDescriptorW(&ksd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &ks, NULL) &&
               k->AceCount == 4 && !wcsncmp(ks, L"D:(D;;FA;;;", 11) && wcsstr(ks, ACL_SVC) && wcsstr(ks, ACL_VM), "a file's own grants: %ls", ks ? ks : L"-");
            if (ks) LocalFree(ks);
            if (k) LocalFree(k);
        }
        ST(!e && InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) && SetSecurityDescriptorDacl(&sd, TRUE, acl, FALSE) &&
           SetSecurityDescriptorControl(&sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED) &&
           ConvertSecurityDescriptorToStringSecurityDescriptorW(&sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &sddl, NULL),
           "build the owner-only list (%lu)", e);
        ST(sddl && !wcsncmp(sddl, L"D:P(D;;FA;;;", 12) && (wcsstr(sddl, L"(D;;FA;;;BG)") || wcsstr(sddl, L"(D;;FA;;;S-1-5-32-546)")) && wcschr(sddl + 12, L'(') && !wcsncmp(wcschr(sddl + 12, L'('), L"(A;OICI;GA;;;SY)", 16) && wcsstr(sddl, L";;;SY)") && wcsstr(sddl, L";;;BA)") &&
           wcsstr(sddl, L";;;S-1-5-21-11-22-33-1001)") && wcsstr(sddl, L";;;" ACL_SVC L")") && wcsstr(sddl, L";;;" ACL_VM L")") &&
           !wcsstr(sddl, L";;;S-1-5-32-547") && !wcsstr(sddl, L";;;PU)") && !wcsstr(sddl, L"S-1-5-21-9-9-9-1002") && !wcsstr(sddl, L"S-1-5-83-0") &&
           !wcsstr(sddl, L";;;WD)"),
           "owner-only list: deny kept first, SYSTEM, Administrators, owner, the service and the VM; strangers and the inherited Everyone gone: %ls",
           sddl ? sddl : L"-");
        /* built again from itself: nothing added twice */
        PACL acl2 = NULL;
        wchar_t *sddl2 = NULL;
        SECURITY_DESCRIPTOR sd2;
        ST(!wacl_build(acl, NULL, "S-1-5-21-11-22-33-1001", 1, &acl2) && InitializeSecurityDescriptor(&sd2, SECURITY_DESCRIPTOR_REVISION) &&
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
    if (i1 < 0) for (int q = 0; q < g_nvms; q++) say("not found: %s; listed: '%s' ok=%d %s", name1, g_vms[q].vm.name, g_vms[q].ok, g_vms[q].err);
    if (i1 >= 0 && memcmp(&g_vms[i1].vm, &want, sizeof want)) {   /* say what differs */
        static char a[16384], b[16384];
        char e1[200], e2[200];
        if (mgr_vm_write(&want, a, sizeof a, e1, sizeof e1) && mgr_vm_write(&g_vms[i1].vm, b, sizeof b, e2, sizeof e2) && strcmp(a, b))
            say("saved:\n%s\nread back:\n%s", a, b);
        else {
            const unsigned char *x = (const unsigned char *)&want, *y = (const unsigned char *)&g_vms[i1].vm;
            size_t o = 0;
            while (o < sizeof want && x[o] == y[o]) o++;
            say("same text, first different byte at offset %zu of %zu (other[] at %zu, nother %d/%d)", o, sizeof want,
                (size_t)((const char *)&want.other[0] - (const char *)&want), want.nother, g_vms[i1].vm.nother);
        }
    }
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
        ListView_GetItemText(g_list, lbl_row_of(i1), LCOL_STATE, lt, 64);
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
    if (g_st_usbipd[0] && i1 >= 0) {   /* the USB page's Attach now / Detach now on the running VM */
        usbipd_exe_override = g_st_usbipd;
        SetEnvironmentVariableW(L"USBIPD_STUB", L"normal");
        HWND ud = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), mw, settings_proc, (LPARAM)&g_vms[i1]);
        if (ud) {
            memset(&g_usbv[0], 0, sizeof g_usbv[0]);
            snprintf(g_usbv[0].vid, sizeof g_usbv[0].vid, "0781"); snprintf(g_usbv[0].pid, sizeof g_usbv[0].pid, "5581");
            g_nusbv = 1;
            ui_usb_show(ud);
            ListView_SetItemState(GetDlgItem(ud, IDC_USBLIST), 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            ui_usb_buttons(ud);
            ST(IsWindowEnabled(GetDlgItem(ud, IDC_USB_ATTACH)), "USB page: Attach now while the VM runs");
            ui_usb_command(ud, IDC_USB_ATTACH);
            ST(strstr(g_st_last_ask, "attached 1-4 as USB port 5") && !strchr(g_st_last_ask, 0x1b), "Attach now: usb attach 1-4, the answer cleaned: %s", g_st_last_ask);
            ui_usb_command(ud, IDC_USB_DETACH);
            ST(strstr(g_st_last_ask, "detached 1-4"), "Detach now: %s", g_st_last_ask);
            snprintf(g_usbv[0].vid, sizeof g_usbv[0].vid, "dead");
            ui_usb_command(ud, IDC_USB_ATTACH);
            ST(strstr(g_st_last_ask, "not plugged in"), "Attach now of a device not plugged in: %s", g_st_last_ask);
            DestroyWindow(ud);
        }
        ST(ud != NULL, "Settings of a running VM");
    }
    {   /* the toolbar: Screenshot and Record for the selected running VM; Record turns into Stop recording */
        int sl = i1 >= 0 ? run_find(g_vms[i1].dir) : -1;
        ListView_SetItemState(g_list, lbl_row_of(i1), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        update_buttons();
        wchar_t t[64] = L"";
        TBBUTTONINFOW bi;
        memset(&bi, 0, sizeof bi);
        bi.cbSize = sizeof bi; bi.dwMask = TBIF_TEXT | TBIF_IMAGE; bi.pszText = t; bi.cchText = 64;
        SendMessageW(g_tb, TB_GETBUTTONINFOW, IDC_REC, (LPARAM)&bi);
        ST(sl >= 0 && SendMessageW(g_tb, TB_ISBUTTONENABLED, IDC_SHOT, 0) && SendMessageW(g_tb, TB_ISBUTTONENABLED, IDC_REC, 0) &&
           !wcscmp(t, L"Record") && bi.iImage == IC_REC, "toolbar: Screenshot and Record enabled for the running VM (%ls)", t);
        if (sl >= 0) {
            g_run[sl].recording = 1;
            update_buttons();
            bi.cchText = 64;
            SendMessageW(g_tb, TB_GETBUTTONINFOW, IDC_REC, (LPARAM)&bi);
            ST(!wcscmp(t, L"Stop recording") && bi.iImage == IC_RECSTOP, "toolbar: Record turns into Stop recording (%ls)", t);
            g_run[sl].recording = 0;
            update_buttons();
        }
    }
    {   /* Pause / Resume (0.5): the toolbar button through the control pipe; the list says paused */
        int sl = i1 >= 0 ? run_find(g_vms[i1].dir) : -1;
        ListView_SetItemState(g_list, lbl_row_of(i1), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        update_buttons();
        wchar_t t[64] = L"", st[64] = L"";
        TBBUTTONINFOW bi;
        memset(&bi, 0, sizeof bi);
        bi.cbSize = sizeof bi; bi.dwMask = TBIF_TEXT | TBIF_IMAGE; bi.pszText = t; bi.cchText = 64;
        SendMessageW(g_tb, TB_GETBUTTONINFOW, IDC_PAUSE, (LPARAM)&bi);
        ST(sl >= 0 && SendMessageW(g_tb, TB_ISBUTTONENABLED, IDC_PAUSE, 0) && !wcscmp(t, L"Pause") && bi.iImage == IC_PAUSE,
           "toolbar: Pause enabled for the running VM (%ls)", t);
        if (sl >= 0) {
            SendMessageW(g_main, WM_COMMAND, IDC_PAUSE, 0);
            ListView_GetItemText(g_list, lbl_row_of(i1), LCOL_STATE, st, 64);
            bi.cchText = 64;
            SendMessageW(g_tb, TB_GETBUTTONINFOW, IDC_PAUSE, (LPARAM)&bi);
            ST(g_run[sl].paused && !wcscmp(st, L"paused") && !wcscmp(t, L"Resume") && bi.iImage == IC_START,
               "Pause: the list says paused (%ls), the button Resume (%ls)", st, t);
            SendMessageW(g_main, WM_COMMAND, IDC_PAUSE, 0);
            ListView_GetItemText(g_list, lbl_row_of(i1), LCOL_STATE, st, 64);
            ST(!g_run[sl].paused && !wcscmp(st, L"running"), "Resume: running again (%ls)", st);
            /* a pause the manager did not make (the VM window's Host+P): stat tells */
            char e[300], id1[MGR_ID_MAX + 1];
            mgr_attach_id(name1, id1, sizeof id1);
            ST(ctl_pipe_cmd(id1, "pause", e, sizeof e) > 0, "pause from elsewhere: %s", e);
            vm_pause_poll(i1, sl);
            ListView_GetItemText(g_list, lbl_row_of(i1), LCOL_STATE, st, 64);
            ST(g_run[sl].paused && !wcscmp(st, L"paused"), "a pause seen through stat (%ls)", st);
            SendMessageW(g_main, WM_COMMAND, IDC_PAUSE, 0);
            ST(!g_run[sl].paused, "Resume after it");
        }
        {   /* back from another program: the list is read again, but not inside the message that says so */
            unsigned n0 = g_list_reads;
            SendMessageW(g_main, WM_ACTIVATEAPP, 1, 0);
            ST(g_list_reads == n0, "activated: the VMs stay until the message loop runs");
            pump(300, NULL);
            ST(g_list_reads > n0, "activated: then the library is read again");
        }
        if (sl >= 0) {   /* a running VM's CPUs and limit (0.7): `cpu` (the stand-in's answers) */
            static VmItem vcopy;   /* the list may be read again below, as windows close */
            vcopy = g_vms[i1];
            const VmItem *vi = &vcopy;
            static MgrVm was;
            static VmItem now;
            char out[3000];
            wchar_t nt[400] = L"";
            was = vi->vm;
            now = *vi;
            ST(!mgd_cpu_apply(vi, &was, out, sizeof out), "nothing changed: nothing sent");
            was.cpus = 2; now.vm.cpus = 3;
            mgr_other_set(&was, "cpu-limit", NULL); mgr_other_set(&now.vm, "cpu-limit", "30");
            ST(mgd_cpu_apply(&now, &was, out, sizeof out) && strstr(out, "CPU limit: cpu: at most 30%") && strstr(out, "CPUs: cpu: 3 CPUs (was 2)") && !strchr(out, '\x1b'),
               "limit and count sent to the VM: %s", out);
            now.vm.cpus = 9;
            mgr_other_set(&was, "cpu-limit", "30"); mgr_other_set(&now.vm, "cpu-limit", NULL);
            ST(mgd_cpu_apply(&now, &was, out, sizeof out) && strstr(out, "no limit") && strstr(out, "CPUs (from the next start): cpu count: N is 1 to 4"), "a refusal said: %s", out);
            HWND sd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), g_main, settings_proc, (LPARAM)vi);
            if (sd) { GetDlgItemTextW(sd, 3112, nt, 400); }
            ST(wcsstr(nt, L"CPUs too (1 to 4, now 2) with a Linux guest, not with Windows"), "System: what changes while the VM runs: %ls", nt);
            if (sd) {   /* the box: greyed for Windows, this PC's processors for Linux, from the next start */
                wchar_t bt[200] = L"", want[40];
                int os0 = (int)SendDlgItemMessageW(sd, IDC_GEN_OS, CB_GETCURSEL, 0, 0), lp = mgd_pc_cpus();
                CheckDlgButton(sd, IDC_CPUMAX, BST_UNCHECKED);
                SendDlgItemMessageW(sd, IDC_GEN_OS, CB_SETCURSEL, MGR_OS_WIN11, 0);
                settings_engine(sd, 0);
                GetDlgItemTextW(sd, IDC_CPUMAX, bt, 200);
                ST(!IsWindowEnabled(GetDlgItem(sd, IDC_CPUMAX)) && wcsstr(bt, L"not with Windows guests"), "System: the CPUs box: %ls", bt);
                SendDlgItemMessageW(sd, IDC_GEN_OS, CB_SETCURSEL, MGR_OS_OTHER, 0);
                settings_engine(sd, 0);
                GetDlgItemTextW(sd, IDC_CPUMAX, bt, 200);
                ST(IsWindowEnabled(GetDlgItem(sd, IDC_CPUMAX)) && wcsstr(bt, L"only if the guest is Linux"), "System: guest type not known: %ls", bt);
                SendDlgItemMessageW(sd, IDC_GEN_OS, CB_SETCURSEL, MGR_OS_LINUX, 0);
                SetDlgItemInt(sd, IDC_CPUS, 1, FALSE);
                SendMessageW(GetDlgItem(sd, IDC_CPUMAX), BM_CLICK, 0, 0);
                GetDlgItemTextW(sd, IDC_CPUMAX, bt, 200);
                _snwprintf(want, 40, L"(Linux guests), up to %d", lp > MGR_CPUS_MAX ? MGR_CPUS_MAX : lp);
                GetDlgItemTextW(sd, 3112, nt, 400);
                ST(wcsstr(bt, want) && wcsstr(nt, L"at the VM's next start"), "System: ticked: %ls; %ls", bt, nt);
                SetDlgItemInt(sd, IDC_CPUS, 64, FALSE);
                ST(mgd_cpu_box_value(sd) == 64, "at least the VM's CPUs");
                SendDlgItemMessageW(sd, IDC_GEN_OS, CB_SETCURSEL, (WPARAM)os0, 0);
                DestroyWindow(sd);
            }
            {   /* a snapshot taken running: asked before max-cpus changes (No here) */
                wchar_t sp[WPATH];
                FILE *sf;
                join_w(sp, vi->dir, L"snapshots.cfg");
                if (GetFileAttributesW(sp) == INVALID_FILE_ATTRIBUTES && (sf = _wfopen(sp, L"wb"))) {
                    fputs("current = 1\nsnapshot = 1\nname = s\nstate = x\n", sf);
                    fclose(sf);
                    ST(mgd_cpu_snaps_ok(g_main, vi, 0) && !mgd_cpu_snaps_ok(g_main, vi, 8) && strstr(g_st_last_ask, "1 snapshot taken while it ran"),
                       "a changed max-cpus and snapshots: %s", g_st_last_ask);
                    DeleteFileW(sp);
                }
            }
            for (int big = 0; big < 2; big++) {   /* right-click > CPUs..., on the stand-in; the second as at 150 % */
                ld_font_pt = big ? 14 : 9;
                HWND ld = mgd_live_dialog(g_main, vi, &live_cpu_ops, 1);
                wchar_t a[200] = L"", b[200] = L"";
                #define LD_PUMP(cond) for (int k = 0; k < 200 && !(cond); k++) { MSG lm; while (PeekMessageW(&lm, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&lm); DispatchMessageW(&lm); } Sleep(20); }
                LD_PUMP(ld && IsWindowEnabled(GetDlgItem(ld, LD_ID(1, 1))));
                GetDlgItemTextW(ld, LD_ID(0, 2), a, 200); GetDlgItemTextW(ld, LD_ID(1, 2), b, 200);
                ST(ld && !wcscmp(a, L"Now: 2 CPUs") && !wcscmp(b, L"Now: No limit") && !IsWindowEnabled(GetDlgItem(ld, LD_APPLY)) &&
                   SendDlgItemMessageW(ld, LD_ID(0, 1), TBM_GETRANGEMAX, 0, 0) == 3, "CPUs dialog: %ls, %ls", a, b);
                SendDlgItemMessageW(ld, LD_ID(0, 1), TBM_SETPOS, TRUE, 2);
                SendMessageW(ld, WM_HSCROLL, TB_ENDTRACK, (LPARAM)GetDlgItem(ld, LD_ID(0, 1)));
                SendDlgItemMessageW(ld, LD_ID(1, 1), TBM_SETPOS, TRUE, 29);
                SendMessageW(ld, WM_HSCROLL, TB_ENDTRACK, (LPARAM)GetDlgItem(ld, LD_ID(1, 1)));
                GetDlgItemTextW(ld, LD_ID(0, 3), a, 200); GetDlgItemTextW(ld, LD_ID(1, 4), b, 200);
                ST(!wcscmp(a, L"New: 3 CPUs") && wcsstr(b, L"30% = 2.4 of this PC's 8 processors") && IsWindowEnabled(GetDlgItem(ld, LD_APPLY)), "chosen: %ls, %ls", a, b);
                SendMessageW(ld, WM_COMMAND, LD_APPLY, 0);
                GetDlgItemTextW(ld, LD_STATUS, b, 200);
                ST(!wcscmp(b, L"2 CPUs now, 3 CPUs asked for: waiting for the guest"), "applying: %ls", b);
                ShowWindow(ld, SW_SHOWNA);
                join_w(p, lib, big ? L"dialog-cpus-150.bmp" : L"dialog-cpus.bmp"); ST(save_bmp(ld, p), "CPUs dialog picture");
                LD_PUMP((GetDlgItemTextW(ld, LD_STATUS, b, 200), !wcscmp(b, L"Done.")));
                ST(!wcscmp(b, L"Done."), "applied: %ls", b);
                DestroyWindow(ld);
                ld_font_pt = 9;
            }
        }
        if (sl >= 0) {   /* Size... of the running VM's disks (0.7): `disk list`, `disk grow` (the stand-in's answers) */
            static VmItem vcopy;   /* the list may be read again below, as windows close */
            vcopy = g_vms[i1];
            const VmItem *vi = &vcopy;
            MgdGrow g;
            char why[1400];
            ST(mgd_grow_ask(vi, "D:\\VMs\\DISK.img", &g, why, sizeof why, 5000) && g.grow && !strcmp(g.id, "hd") && g.mb == 2048, "disk list: the boot disk: %s", why);
            mgd_grow_run(GetDesktopWindow(), vi, &g, 4);
            ST(strstr(g_st_last_ask, "disk.img is 4096 MB (was 2048 MB)") && strstr(g_st_last_ask, "extend the partition"), "disk grow: done: %s", g_st_last_ask);
            mgd_grow_run(GetDesktopWindow(), vi, &g, 5);
            ST(strstr(g_st_last_ask, "disk grow: disk.img: no room") != NULL, "disk grow: a refusal shown: %s", g_st_last_ask);
            mgd_grow_why(vi, "disk.img", why, sizeof why);
            ST(!why[0], "an NVMe disk: Size... stays on: %s", why);
            mgd_grow_why(vi, "sata.img", why, sizeof why);
            ST(strstr(why, "Size while the VM runs: a SATA") != NULL, "a SATA disk: off, with why: %s", why);
            ST(!mgd_grow_ask(vi, "gone.img", &g, why, sizeof why, 5000) && strstr(why, "does not use this file"), "a disk the VM does not have: %s", why);
            disk_size_dialog(GetDesktopWindow(), vi, "sata.img");
            ST(strstr(g_st_last_ask, "sata.img: a SATA") != NULL, "Size... of a SATA disk while it runs: refused: %s", g_st_last_ask);
            HWND sd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), g_main, settings_proc, (LPARAM)vi);
            ST(sd != NULL, "settings of the running VM");
            if (sd) {
                wchar_t n0[400] = L"", n1[400] = L"", n2[400] = L"";
                GetDlgItemTextW(sd, 3301, n0, 400);
                memset(&g_drv[1], 0, sizeof g_drv[1]);
                g_drv[1].role = DR_EXTRA;
                snprintf(g_drv[1].d.file, sizeof g_drv[1].d.file, "sata.img");
                g_ndrv = 2;
                ui_drives_show(sd);
                ui_disk_size_state(sd, 1);
                GetDlgItemTextW(sd, 3301, n1, 400);
                ST(!IsWindowEnabled(GetDlgItem(sd, IDC_DISK_SIZE)) && wcsstr(n1, L"a SATA"), "Storage: Size... greyed with why: %ls", n1);
                ui_disk_size_state(sd, 0);
                GetDlgItemTextW(sd, 3301, n2, 400);
                ST(IsWindowEnabled(GetDlgItem(sd, IDC_DISK_SIZE)) && n0[0] && !wcscmp(n0, n2), "the boot disk: on, the page's text back: %ls", n2);
                DestroyWindow(sd);
            }
            {   /* the running VM's memory: right-click > Memory... (`memory`, `memory set N`) */
                HWND ld = mgd_live_dialog(g_main, vi, &live_mem_ops, 1);
                wchar_t a[200] = L"";
                #define LD_PUMP2(cond) for (int k = 0; k < 200 && !(cond); k++) { MSG lm; while (PeekMessageW(&lm, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&lm); DispatchMessageW(&lm); } Sleep(20); }
                LD_PUMP2(ld && IsWindowEnabled(GetDlgItem(ld, LD_ID(0, 1))));
                GetDlgItemTextW(ld, LD_ID(0, 2), a, 200);
                ST(ld && !wcscmp(a, L"Now: 1536 MB") && SendDlgItemMessageW(ld, LD_ID(0, 1), TBM_GETRANGEMAX, 0, 0) == 1536, "Memory dialog: %ls", a);
                SendDlgItemMessageW(ld, LD_ID(0, 1), TBM_SETPOS, TRUE, 1024);
                SendMessageW(ld, WM_HSCROLL, TB_ENDTRACK, (LPARAM)GetDlgItem(ld, LD_ID(0, 1)));
                SendMessageW(ld, WM_COMMAND, LD_APPLY, 0);
                ShowWindow(ld, SW_SHOWNA);
                join_w(p, lib, L"dialog-memory.bmp"); ST(save_bmp(ld, p), "Memory dialog picture");
                SendDlgItemMessageW(ld, LD_ID(0, 1), TBM_SETPOS, TRUE, 1536);
                SendMessageW(ld, WM_HSCROLL, TB_ENDTRACK, (LPARAM)GetDlgItem(ld, LD_ID(0, 1)));
                LD_PUMP2(IsWindowEnabled(GetDlgItem(ld, LD_APPLY)));
                SendMessageW(ld, WM_COMMAND, LD_APPLY, 0);
                LD_PUMP2((GetDlgItemTextW(ld, LD_STATUS, a, 200), wcsstr(a, L"900 MB")));
                ST(wcsstr(a, L"the host has 900 MB"), "memory set: a refusal shown: %ls", a);
                DestroyWindow(ld);
            }
        }
    }
    if (slot >= 0) {
        g_st_last_ask[0] = 0;
        SendMessageW(g_main, WM_COMMAND, IDC_STOP, 0);   /* the selftest answers the default, No */
        ST(strstr(g_st_last_ask, "off now?") && g_run[slot].used && !g_run[slot].stopping, "Stop asks first; No leaves the VM running");
        vm_stop(slot);
    }
    pump(20000, none_running);
    ST(none_running(), "stopped after WM_CLOSE");
    {   /* the dot follows the text at once, without a refresh of the list */
        LVITEMW lv;
        wchar_t st[64] = L"";
        memset(&lv, 0, sizeof lv);
        lv.mask = LVIF_TEXT | LVIF_IMAGE;
        lv.iItem = lbl_row_of(i1);
        lv.iSubItem = LCOL_STATE;
        lv.pszText = st;
        lv.cchTextMax = 64;
        SendMessageW(g_list, LVM_GETITEMW, 0, (LPARAM)&lv);
        ST(!wcsncmp(st, L"stopped", 7) && lv.iImage == UI_LIST_IMG(IC_DOT_STOP), "the ended VM's row: \"%ls\" with the grey dot (image %d)", st, lv.iImage);
    }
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
        ST(strstr(log, "VSLOP_DEBUG=stat,net,vpcount,boot\n") != NULL, "VSLOP_DEBUG in the child's environment");
        snprintf(line, sizeof line, "cwd=%s\n", d8);
        ST(strstr(log, line) != NULL, "working directory: wanted %s", line);
        ST(strstr(log, "closed by WM_CLOSE") != NULL, "graceful stop");
        ST(strstr(log, "control: reset\n") != NULL, "the child got reset on its control pipe");   /* "quit" may race its exit */
        free(log);
    }
    ST(vm_start(i2 = find_vm("Second"), err, sizeof err), "second VM starts once the first stopped: %s", err);
    pump(20000, none_running);

    /* 5b. usb-device lines: bus IDs from "usbipd state" (the stand-in), -usbdev on the command line, notes in console.log */
    if (g_st_usbipd[0]) {
        usbipd_exe_override = g_st_usbipd;
        SetEnvironmentVariableW(L"USBIPD_STUB", L"normal");
        i2 = find_vm("Second");
        wchar_t cfgw[WPATH];
        size_t cn = 0;
        if (i2 >= 0) join_w(cfgw, g_vms[i2].dir, L"vm.cfg");
        char *c = i2 >= 0 ? read_file_w(cfgw, 1 << 16, &cn) : NULL;
        static char nc[(1 << 16) + 256];
        if (c) {
            snprintf(nc, sizeof nc, "%susb-device = 0781:5581,serial=4c530001234\nusb-device = dead:beef\nusb-device = 10c4:ea60\n", c);
            free(c);
        }
        ST(c && write_file_w(cfgw, nc, strlen(nc)), "usb-device lines written");
        ST(vm_start(i2, err, sizeof err), "start with usb-device lines: %s", err);
        ST(strstr(g_usb_notes, "dead:beef is not plugged in") && strstr(g_usb_notes, "usbipd bind --busid 1-7"), "notes: %s", g_usb_notes);
        pump(20000, none_running);
        char *lg = i2 >= 0 ? read_log8(g_vms[i2].dir) : NULL;
        ST(lg && strstr(lg, "vslop-manager: USB device dead:beef is not plugged in") && strstr(lg, "=-usbdev\narg") &&
           strstr(lg, "=usbip:127.0.0.1:3240,busid=1-4\n") && !strstr(lg, "busid=1-7"), "console.log: -usbdev 1-4 only:\n%s", lg ? lg : "");
        free(lg);
        /* the runner's limits: each refused with its reason */
        static MgrUsbHost hd[MGR_USBIPD_DEVS];
        int missing = 0;
        usbipd_timeout_ms = 1500;
        static const struct { const wchar_t *mode; const char *why; } bad[] = {
            { L"hang", "did not answer within" }, { L"huge", "longer than" }, { L"fail", "exit code 1" }, { L"garbage", "not the JSON" } };
        for (int k = 0; k < 4; k++) {
            SetEnvironmentVariableW(L"USBIPD_STUB", bad[k].mode);
            DWORD t0 = GetTickCount();
            ST(usbipd_state(hd, MGR_USBIPD_DEVS, &missing, err, sizeof err) < 0 && strstr(err, bad[k].why) && GetTickCount() - t0 < 6000,
               "usbipd %ls refused: %s", bad[k].mode, err);
        }
        SetEnvironmentVariableW(L"USBIPD_STUB", L"normal");
        usbipd_timeout_ms = USBIPD_TIMEOUT_MS;
        /* the search: never the current folder or a relative PATH entry; %ProgramFiles%, then absolute PATH entries */
        wchar_t sdir[WPATH], cwdd[WPATH], cwdexe[WPATH], oldpath[8192], oldpf[MAX_PATH], oldcwd[WPATH], found[WPATH], *slash;
        wcscpy(sdir, g_st_usbipd);
        if ((slash = wcsrchr(sdir, L'\\'))) *slash = 0;
        join_w(cwdd, lib, L"cwd-test");
        mkdirs_w(cwdd);
        join_w(cwdexe, cwdd, L"usbipd.exe");
        CopyFileW(g_st_usbipd, cwdexe, FALSE);
        GetEnvironmentVariableW(L"PATH", oldpath, 8192);
        GetEnvironmentVariableW(L"ProgramFiles", oldpf, MAX_PATH);
        GetCurrentDirectoryW(WPATH, oldcwd);
        SetCurrentDirectoryW(cwdd);
        SetEnvironmentVariableW(L"ProgramFiles", cwdd);   /* no usbipd-win folder in it */
        SetEnvironmentVariableW(L"PATH", L";.;cwd-test;..\\cwd-test;\"\"");
        usbipd_exe_override = NULL;
        ST(!usbipd_find(found, WPATH) && usbipd_state(hd, MGR_USBIPD_DEVS, &missing, err, sizeof err) < 0 && missing && strstr(err, "winget install --exact --id dorssel.usbipd-win"),
           "usbipd.exe in the current folder and relative PATH entries is not used: %s", err);
        wchar_t np[WPATH * 2];
        _snwprintf(np, WPATH * 2 - 1, L"C:\\nonexistent;\"%ls\"", sdir);
        np[WPATH * 2 - 1] = 0;
        SetEnvironmentVariableW(L"PATH", np);
        ST(usbipd_find(found, WPATH) && !_wcsnicmp(found, sdir, wcslen(sdir)) && usbipd_state(hd, MGR_USBIPD_DEVS, &missing, err, sizeof err) == 4,
           "found on an absolute PATH entry: %ls (%s)", found, err);
        SetEnvironmentVariableW(L"PATH", oldpath);
        SetEnvironmentVariableW(L"ProgramFiles", oldpf[0] ? oldpf : NULL);
        SetCurrentDirectoryW(oldcwd);
        usbipd_exe_override = g_st_usbipd;
    }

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
        ST(k >= 0 && g_vms[k].vm.ram_mb == 4096 && g_vms[k].vm.cpus == 2 && g_vms[k].vm.usb && !strncmp(g_vms[k].vm.net, "user", 4) &&
           !strcmp(g_vms[k].vm.hda, vdi8) && !strcmp(g_vms[k].vm.bios, g_set.ovmf), "imported VM's settings");
        ST(import_vbox(vbf, idir, err, sizeof err), "import again: %s", err);
        list_refresh(NULL);
        ST(find_vm("Ubuntu 24 (2)") >= 0, "second import gets a new name");
        write_file_w(vbf, "<!DOCTYPE x [<!ENTITY a 'b'>]><VirtualBox/>", 44);
        ST(!import_vbox(vbf, idir, err, sizeof err) && strstr(err, "DOCTYPE"), "hostile .vbox refused: %s", err);
    }

    /* 7a. a VM with linked clones is not deleted: a live record refuses,
     * a damaged file refuses, a stale record (no vm.cfg) does not */
    list_refresh(NULL);
    i2 = find_vm("Second");
    if (i2 >= 0) {
        wchar_t lf[WPATH], cdir[WPATH], cf[WPATH];
        join_w(lf, g_vms[i2].dir, L"linked-clones.cfg");
        join_w(cdir, lib, L"Second link");
        CreateDirectoryW(cdir, NULL);
        join_w(cf, cdir, L"vm.cfg");
        write_file_w(cf, "format = 2\n", 11);
        write_file_w(lf, "# x\nclone = 3,Second link\n", strlen("# x\nclone = 3,Second link\n"));
        ST(!vm_delete(i2, 0, err, sizeof err) && strstr(err, "\"Second link\" builds on") && strstr(err, "Clone..."), "delete with a linked clone refused: %s", err);
        join_w(p, g_vms[i2].dir, L"vm.cfg");
        ST(file_exists_w(p), "the refused delete kept vm.cfg");
        write_file_w(lf, "clone = 3,..\\x\n", strlen("clone = 3,..\\x\n"));
        ST(!vm_delete(i2, 0, err, sizeof err) && strstr(err, "fix or remove that file"), "delete with a damaged record file refused: %s", err);
        write_file_w(lf, "clone = 3,Second link\n", strlen("clone = 3,Second link\n"));
        DeleteFileW(cf);
        RemoveDirectoryW(cdir);
        list_refresh(NULL);
        i2 = find_vm("Second");
        ST(i2 >= 0 && vm_links_ok(g_vms[i2].dir, g_vms[i2].dir8, err, sizeof err), "a stale record does not refuse: %s", err);
        DeleteFileW(lf);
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
               IsDlgButtonChecked(sd, IDC_DBG_VPCOUNT) && !IsDlgButtonChecked(sd, IDC_DBG_EXITS) && IsDlgButtonChecked(sd, IDC_DBG_BOOT) &&
               IsDlgButtonChecked(sd, IDC_CONTROL) && GetDlgItemInt(sd, IDC_CTL_PORT, NULL, FALSE) == 5599 &&
               g_nnic == 1 && !strcmp(g_nic[0], "user,host") && ListView_GetItemCount(GetDlgItem(sd, IDC_NICS)) == 1 &&
               g_nshr == 1 && !strcmp(g_shr[0].tag, "home") && g_shr[0].ro && ListView_GetItemCount(GetDlgItem(sd, IDC_SHARELIST)) == 1 &&
               g_ndrv == 2 && g_drv[0].role == DR_HDA && g_drv[1].role == DR_CD && ListView_GetItemCount(GetDlgItem(sd, IDC_DISKS)) == 2,
               "settings dialog shows the settings (disk, CD, one card, one shared folder)");
    if (sd) {
        char u[64], t[MGR_PATH];
        get_text8(sd, IDC_UUID, u, sizeof u);
        get_text8(sd, IDC_TOOLSFILE, t, sizeof t);
        ST(SendDlgItemMessageW(sd, IDC_VGA, CB_GETCURSEL, 0, 0) == 1 && !IsDlgButtonChecked(sd, IDC_HEADLESS) &&
           !strcmp(u, "0123abcd-4567-89ab-cdef-0011223344ff") && IsDlgButtonChecked(sd, IDC_TOOLS) && !strcmp(t, "C:\\tools\\vslop-tools.iso"),
           "settings dialog shows display, UUID, guest tools (%s, %s)", u, t);
        ST(SendDlgItemMessageW(sd, IDC_CLOSE, CB_GETCURSEL, 0, 0) == 0 && SendDlgItemMessageW(sd, IDC_CLOSE, CB_GETCOUNT, 0, 0) == 4,
           "settings dialog: closing the window = ask");
        ST(SendDlgItemMessageW(sd, IDC_HDBUS, CB_GETCURSEL, 0, 0) == 0 && SendDlgItemMessageW(sd, IDC_HDBUS, CB_GETCOUNT, 0, 0) == HDBUS_N,
           "settings dialog: hard disk controller = default");
        ST(SendDlgItemMessageW(sd, IDC_ONCRASH, CB_GETCURSEL, 0, 0) == 0 && SendDlgItemMessageW(sd, IDC_ONCRASH, CB_GETCOUNT, 0, 0) == 3 &&
           !IsDlgButtonChecked(sd, IDC_VINPUT) && !IsDlgButtonChecked(sd, IDC_AUDIO), "settings dialog: on a crash = default, no virtio-input, no sound");
        ST(!IsDlgButtonChecked(sd, IDC_MIC) && !IsWindowEnabled(GetDlgItem(sd, IDC_MIC)), "settings dialog: microphone off, greyed without sound");
        ST(IsDlgButtonChecked(sd, IDC_NESTED) && IsDlgButtonChecked(sd, IDC_TPM), "settings dialog: nested virtualization (saved on above) and the TPM on");
        ST(IsDlgButtonChecked(sd, IDC_RTC_LOCAL) == BST_CHECKED, "settings dialog: the Windows 11 VM's clock in local time (rtc = local)");
        SendDlgItemMessageW(sd, IDC_ONCRASH, CB_SETCURSEL, 2, 0);
        ST(!IsDlgButtonChecked(sd, IDC_MEMPAGES), "settings dialog: large RAM pages off");
        ST(!IsDlgButtonChecked(sd, IDC_MENU_ALWAYS), "settings dialog: the VM window's menu bar = auto");
        ST(SendDlgItemMessageW(sd, IDC_HOSTKEY, CB_GETCURSEL, 0, 0) == 0 &&
           SendDlgItemMessageW(sd, IDC_HOSTKEY, CB_GETCOUNT, 0, 0) == UI_HOSTKEY_NDEFS, "settings dialog: host key = Right Ctrl");
        {   /* Right Alt, found by name: the list's order may change */
            int ra = 0;
            for (int k = 0; k < UI_HOSTKEY_NDEFS; k++) if (!strcmp(ui_hostkey_defs[k].opt, "ralt")) ra = k;
            SendDlgItemMessageW(sd, IDC_HOSTKEY, CB_SETCURSEL, ra, 0);
        }
        ST(!IsDlgButtonChecked(sd, IDC_HYPERV), "settings dialog: Hyper-V enlightenments off (the Windows 11 preset leaves vslop's default)");
        ST(IsDlgButtonChecked(sd, IDC_X2APIC) == BST_CHECKED, "settings dialog: x2APIC ticked (on by default, no x2apic line)");
        CheckDlgButton(sd, IDC_MENU_ALWAYS, BST_CHECKED);
        CheckDlgButton(sd, IDC_HYPERV, BST_CHECKED);
        CheckDlgButton(sd, IDC_X2APIC, BST_UNCHECKED);
        ST(!GetWindowTextLengthW(GetDlgItem(sd, IDC_MEM_MAX)), "settings dialog: no maximum memory");
        CheckDlgButton(sd, IDC_MEMPAGES, BST_CHECKED);
        ST(SendDlgItemMessageW(sd, IDC_PRIORITY, CB_GETCURSEL, 0, 0) == 0 &&
           SendDlgItemMessageW(sd, IDC_PRIORITY, CB_GETCOUNT, 0, 0) == PRIO_N, "settings dialog: guest CPU priority = Automatic");
        {   /* MMCSS, found by value; a CPU limit of 040 (saved as 40) */
            int mm = 0;
            for (int k = 1; k < PRIO_N; k++) if (!strcmp(prio_values[k], "mmcss")) mm = k;
            SendDlgItemMessageW(sd, IDC_PRIORITY, CB_SETCURSEL, mm, 0);
        }
        SetDlgItemTextW(sd, IDC_CPULIMIT, L"040");
        CheckDlgButton(sd, IDC_CPUMAX, BST_CHECKED);
        snprintf(g_st_maxcpus, sizeof g_st_maxcpus, "\nmax-cpus = %d\n", mgd_cpu_box_value(sd));
        CheckDlgButton(sd, IDC_VINPUT, BST_CHECKED);
        CheckDlgButton(sd, IDC_GPU3D, BST_CHECKED);
        CheckDlgButton(sd, IDC_AUDIO, BST_CHECKED);
        SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDC_AUDIO, BN_CLICKED), 0);
        ST(IsWindowEnabled(GetDlgItem(sd, IDC_MIC)) && !IsDlgButtonChecked(sd, IDC_MIC), "settings dialog: sound on offers the microphone, still off");
        CheckDlgButton(sd, IDC_MIC, BST_CHECKED);
        ST(!IsDlgButtonChecked(sd, IDC_TPMPROTECT) && IsWindowEnabled(GetDlgItem(sd, IDC_TPMPROTECT)),
           "settings dialog: TPM state encryption off by default, offered with the TPM on");
        CheckDlgButton(sd, IDC_TPMPROTECT, BST_CHECKED);
        ST(!IsDlgButtonChecked(sd, IDC_AGENTFILES) && !IsWindowEnabled(GetDlgItem(sd, IDC_AGENTDIR)),
           "settings dialog: drag and drop off by default, its folder greyed");
        CheckDlgButton(sd, IDC_AGENTFILES, BST_CHECKED);
        SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDC_AGENTFILES, BN_CLICKED), 0);
        ST(IsWindowEnabled(GetDlgItem(sd, IDC_AGENTDIR)), "settings dialog: drag and drop ticked: its folder offered");
        SetDlgItemTextW(sd, IDC_AGENTDIR, L"C:\\Transfer\\from guest");
        /* change them through the dialog: headless on, a new UUID, no guest tools, virtio, close to the background */
        CheckDlgButton(sd, IDC_HEADLESS, BST_CHECKED);
        SendDlgItemMessageW(sd, IDC_CLOSE, CB_SETCURSEL, 1, 0);
        SendDlgItemMessageW(sd, IDC_HDBUS, CB_SETCURSEL, 3, 0);
        SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDC_UUID_NEW, BN_CLICKED), 0);
        CheckDlgButton(sd, IDC_TOOLS, BST_UNCHECKED);
        ST(SendDlgItemMessageW(sd, IDC_MONITORS, CB_GETCURSEL, 0, 0) == 0 && SendDlgItemMessageW(sd, IDC_MONITORS, CB_GETCOUNT, 0, 0) == 4 &&
           !IsWindowEnabled(GetDlgItem(sd, IDC_MONITORS)), "settings dialog: one monitor, greyed with Standard VGA");
        SendDlgItemMessageW(sd, IDC_VGA, CB_SETCURSEL, 0, 0);
        SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDC_VGA, CBN_SELCHANGE), (LPARAM)GetDlgItem(sd, IDC_VGA));
        ST(IsWindowEnabled(GetDlgItem(sd, IDC_MONITORS)), "settings dialog: Monitors offered with virtio-vga");
        SendDlgItemMessageW(sd, IDC_MONITORS, CB_SETCURSEL, 1, 0);   /* two monitors */
        get_text8(sd, IDC_UUID, u, sizeof u);
        ST(mgr_uuid_ok(u) && strcmp(u, "0123abcd-4567-89ab-cdef-0011223344ff"), "Generate made a new UUID: %s", u);
        /* the small dialogs, modeless here, filled as a user would */
        {
            UiDiskEdit de;
            memset(&de, 0, sizeof de);
            de.mode = 2; de.role = DR_EXTRA; de.gb = 32;
            snprintf(de.d.file, sizeof de.d.file, "disk2.img");
            HWND dd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_DISK), sd, ui_disk_proc, (LPARAM)&de);
            ST(dd != NULL, "disk dialog");
            if (dd) {
                SendDlgItemMessageW(dd, IDC_DSK_BUS, CB_SETCURSEL, 3, 0);
                SetDlgItemInt(dd, IDC_DSK_SIZE, 2, FALSE);
                join_w(p, lib, L"dialog-disk.bmp"); ST(save_bmp(dd, p), "disk dialog picture");
                SendMessageW(dd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                ST(!strcmp(de.d.file, "disk2.img") && !strcmp(de.d.bus, "virtio") && de.gb == 2 && !de.d.ro, "disk dialog result: %s %s %u", de.d.file, de.d.bus, de.gb);
                DestroyWindow(dd);
                char full[MGR_PATH], e2[4500];
                ST(full_path8(g_vms[i1].dir8, de.d.file, full, sizeof full) && create_disk_file(NULL, full, 1, e2, sizeof e2), "create the second disk: %s", e2);
                ST(!create_disk_file(NULL, full, 1, e2, sizeof e2) && strstr(e2, "exists"), "an existing disk is not overwritten: %s", e2);
                g_drv[g_ndrv].role = DR_EXTRA; g_drv[g_ndrv].d = de.d; g_ndrv++;
                MgrDisk cd;
                memset(&cd, 0, sizeof cd);
                snprintf(cd.file, sizeof cd.file, "C:\\iso\\drivers.iso"); snprintf(cd.bus, sizeof cd.bus, "ahci"); cd.cdrom = 1;
                g_drv[g_ndrv].role = DR_EXTRA; g_drv[g_ndrv].d = cd; g_ndrv++;
                ui_drives_show(sd);
            }
            UiNicEdit ne;
            snprintf(ne.net, sizeof ne.net, "user");
            ne.index = 1;
            ne.dir = NULL;
            HWND nd2 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NIC), sd, ui_nic_proc, (LPARAM)&ne);
            ST(nd2 != NULL, "network card dialog");
            if (nd2) {
                SendDlgItemMessageW(nd2, IDC_NIC_MODEL, CB_SETCURSEL, 1, 0);
                SendDlgItemMessageW(nd2, IDC_NIC_NETMODE, CB_SETCURSEL, 1, 0);
                join_w(p, lib, L"dialog-nic.bmp"); ST(save_bmp(nd2, p), "network card dialog picture");
                SendMessageW(nd2, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                ST(mgr_net_has(ne.net, "model=e1000e") && mgr_net_has(ne.net, "restrict=internet") && !mgr_net_has(ne.net, "host"), "card dialog result: %s", ne.net);
                DestroyWindow(nd2);
            }
            {   /* the network modes: host only ticks "reach this computer" and greys it; a capture= kept */
                UiNicEdit n3;
                snprintf(n3.net, sizeof n3.net, "user,nohost,restrict=internet,capture=C:\\cap\\a.pcap");
                n3.index = 2;
                n3.dir = NULL;
                HWND nd3 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NIC), sd, ui_nic_proc, (LPARAM)&n3);
                ST(nd3 != NULL && SendDlgItemMessageW(nd3, IDC_NIC_NETMODE, CB_GETCURSEL, 0, 0) == 1, "the dialog shows internet only");
                if (nd3) {
                    SendDlgItemMessageW(nd3, IDC_NIC_NETMODE, CB_SETCURSEL, 2, 0);
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDC_NIC_NETMODE, CBN_SELCHANGE), (LPARAM)GetDlgItem(nd3, IDC_NIC_NETMODE));
                    ST(IsDlgButtonChecked(nd3, IDC_NIC_HOST) == BST_CHECKED && !IsWindowEnabled(GetDlgItem(nd3, IDC_NIC_HOST)), "host only: the tick box set and greyed");
                    join_w(p, lib, L"dialog-nic-hostonly.bmp"); ST(save_bmp(nd3, p), "network card dialog picture (host only)");
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(!strcmp(n3.net, "user,capture=C:\\cap\\a.pcap,restrict=hostonly"), "host only result: %s", n3.net);
                    DestroyWindow(nd3);
                }
                nd3 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NIC), sd, ui_nic_proc, (LPARAM)&n3);
                if (nd3) {
                    SendDlgItemMessageW(nd3, IDC_NIC_NETMODE, CB_SETCURSEL, 3, 0);
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDC_NIC_NETMODE, CBN_SELCHANGE), (LPARAM)GetDlgItem(nd3, IDC_NIC_NETMODE));
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(!strcmp(n3.net, "user,capture=C:\\cap\\a.pcap,restrict=isolated"), "isolated result: %s", n3.net);
                    DestroyWindow(nd3);
                }
                /* an internal network (0.4): its name only, DNS greyed; a bad name refused; back to the NAT */
                nd3 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NIC), sd, ui_nic_proc, (LPARAM)&n3);
                if (nd3) {
                    ST(!IsWindowEnabled(GetDlgItem(nd3, IDC_NIC_INAME)), "a NAT card: the internal network's name greyed");
                    SendDlgItemMessageW(nd3, IDC_NIC_NETMODE, CB_SETCURSEL, 4, 0);
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDC_NIC_NETMODE, CBN_SELCHANGE), (LPARAM)GetDlgItem(nd3, IDC_NIC_NETMODE));
                    ST(IsWindowEnabled(GetDlgItem(nd3, IDC_NIC_INAME)) && !IsWindowEnabled(GetDlgItem(nd3, IDC_NIC_DNSHOSTS)) && !IsWindowEnabled(GetDlgItem(nd3, IDC_NIC_HOST)),
                       "internal network: its name open, DNS and host greyed");
                    set_text8(nd3, IDC_NIC_INAME, "nul");
                    g_st_last_ask[0] = 0;
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(strstr(g_st_last_ask, "internal network's name") && !strcmp(n3.net, "user,capture=C:\\cap\\a.pcap,restrict=isolated"), "a device name refused: %s", n3.net);
                    set_text8(nd3, IDC_NIC_INAME, "test-lab");
                    join_w(p, lib, L"dialog-nic-internal.bmp"); ST(save_bmp(nd3, p), "network card dialog picture (internal network)");
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(!strcmp(n3.net, "internal=test-lab,capture=C:\\cap\\a.pcap"), "internal network result: %s", n3.net);
                    DestroyWindow(nd3);
                }
                nd3 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NIC), sd, ui_nic_proc, (LPARAM)&n3);
                if (nd3) {
                    char nm[40];
                    get_text8(nd3, IDC_NIC_INAME, nm, sizeof nm);
                    ST(SendDlgItemMessageW(nd3, IDC_NIC_NETMODE, CB_GETCURSEL, 0, 0) == 4 && !strcmp(nm, "test-lab"), "the dialog shows the internal network: %s", nm);
                    SendDlgItemMessageW(nd3, IDC_NIC_MODEL, CB_SETCURSEL, 1, 0);
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(!strcmp(n3.net, "internal=test-lab,capture=C:\\cap\\a.pcap,model=e1000e"), "internal network, e1000e: %s", n3.net);
                    DestroyWindow(nd3);
                }
                nd3 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NIC), sd, ui_nic_proc, (LPARAM)&n3);
                if (nd3) {
                    SendDlgItemMessageW(nd3, IDC_NIC_NETMODE, CB_SETCURSEL, 0, 0);
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDC_NIC_NETMODE, CBN_SELCHANGE), (LPARAM)GetDlgItem(nd3, IDC_NIC_NETMODE));
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(!strcmp(n3.net, "user,capture=C:\\cap\\a.pcap,model=e1000e"), "back to the NAT: %s", n3.net);
                    DestroyWindow(nd3);
                }
                snprintf(g_nic[g_nnic++], MGR_NET, "%s", ne.net);
                ui_nics_show(sd);
            }
            {   /* the DNS part: a hosts file from outside copied into the VM's folder, a sinkhole, the log */
                UiNicEdit n4;
                wchar_t vmd[WPATH], hsrc[WPATH], hdst[WPATH];
                join_w(vmd, lib, L"dns-vm");
                CreateDirectoryW(vmd, NULL);
                join_w(hsrc, lib, L"my-hosts");
                static const char hs[] = "10.1.1.1 own.example\r\nblock ads.example\r\n";
                ST(write_file_w(hsrc, hs, sizeof hs - 1), "a hosts file outside the VM's folder");
                snprintf(n4.net, sizeof n4.net, "user,restrict=isolated");
                n4.index = 0;
                n4.dir = vmd;
                HWND nd4 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NIC), sd, ui_nic_proc, (LPARAM)&n4);
                ST(nd4 != NULL, "network card dialog (DNS)");
                if (nd4) {
                    char h8[MGR_PATH];
                    w2u(hsrc, h8, (int)sizeof h8);
                    CheckDlgButton(nd4, IDC_NIC_DNSLOG, BST_CHECKED);
                    set_text8(nd4, IDC_NIC_DNSHOSTS, h8);
                    set_text8(nd4, IDC_NIC_SINK, "300.1.1.1");
                    join_w(p, lib, L"dialog-nic-dns.bmp"); ST(save_bmp(nd4, p), "network card dialog picture (DNS)");
                    SendMessageW(nd4, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(!strcmp(n4.net, "user,restrict=isolated") && strstr(g_st_last_ask, "IPv4"), "a bad sinkhole refused: %s / %s", n4.net, g_st_last_ask);
                    set_text8(nd4, IDC_NIC_SINK, "192.0.2.1");
                    SendMessageW(nd4, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(!strcmp(n4.net, "user,restrict=isolated,dns-hosts=dns-hosts.txt,dns=sinkhole:192.0.2.1,dns-log"), "DNS result: %s", n4.net);
                    join_w(hdst, vmd, L"dns-hosts.txt");
                    size_t hn = 0;
                    char *hb = read_file_w(hdst, 1 << 20, &hn);
                    ST(hb && hn == sizeof hs - 1 && !memcmp(hb, hs, hn), "the hosts file copied into the VM's folder");
                    free(hb);
                    DestroyWindow(nd4);
                }
                nd4 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NIC), sd, ui_nic_proc, (LPARAM)&n4);
                if (nd4) {   /* shown again; a path inside the folder becomes its name; all off */
                    char h8[MGR_PATH];
                    get_text8(nd4, IDC_NIC_DNSHOSTS, h8, sizeof h8);
                    ST(!strcmp(h8, "dns-hosts.txt") && IsDlgButtonChecked(nd4, IDC_NIC_DNSLOG) == BST_CHECKED, "the DNS part shown again: %s", h8);
                    w2u(hdst, h8, (int)sizeof h8);
                    set_text8(nd4, IDC_NIC_DNSHOSTS, h8);
                    SendMessageW(nd4, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(strstr(n4.net, ",dns-hosts=dns-hosts.txt,"), "a path in the VM's folder: its name: %s", n4.net);
                    CheckDlgButton(nd4, IDC_NIC_DNSLOG, BST_UNCHECKED);
                    set_text8(nd4, IDC_NIC_DNSHOSTS, "");
                    set_text8(nd4, IDC_NIC_SINK, "");
                    SendMessageW(nd4, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(!strcmp(n4.net, "user,restrict=isolated"), "DNS all off: %s", n4.net);
                    DestroyWindow(nd4);
                }
            }
            UiShareEdit se;
            memset(&se, 0, sizeof se);
            se.s.uid = se.s.gid = -1;
            se.index = 1;
            HWND shd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SHARE), sd, ui_share_proc, (LPARAM)&se);
            ST(shd != NULL, "shared folder dialog");
            if (shd) {
                set_text8(shd, IDC_SH_TAG, "home");
                set_text8(shd, IDC_SH_DIR, "C:\\Data\\Projects");
                SendMessageW(shd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                ST(se.s.tag[0] == 0 && strstr(g_st_last_ask, "\"home\""), "a second folder named home is refused");
                set_text8(shd, IDC_SH_TAG, "projects");
                SetDlgItemInt(shd, IDC_SH_UID, 1000, FALSE);
                SetDlgItemInt(shd, IDC_SH_GID, 1000, FALSE);
                join_w(p, lib, L"dialog-share.bmp"); ST(save_bmp(shd, p), "shared folder dialog picture");
                SendMessageW(shd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                ST(!strcmp(se.s.tag, "projects") && !strcmp(se.s.dir, "C:\\Data\\Projects") && se.s.uid == 1000 && se.s.gid == 1000 && !se.s.ro,
                   "shared folder dialog result: %s %s %ld:%ld", se.s.tag, se.s.dir, se.s.uid, se.s.gid);
                DestroyWindow(shd);
                g_shr[g_nshr++] = se.s;
                ui_shares_show(sd);
            }
            /* VNC: on for other computers needs a password file */
            CheckDlgButton(sd, IDC_VNC, BST_CHECKED);
            SetDlgItemInt(sd, IDC_VNC_PORT, 5905, FALSE);
            CheckDlgButton(sd, IDC_VNC_ALL, BST_CHECKED);
            settings_enable(sd);
            SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
            ST(IsWindow(sd) && strstr(g_st_last_ask, "password"), "VNC for other computers without a password refused");
            join_w(p, g_vms[i1].dir, L"vnc.pw");
            write_file_w(p, "secret\n", 7);
            set_text8(sd, IDC_VNC_PW, "vnc.pw");
            set_text8(sd, IDC_GEN_NOTE, "Test machine: Windows 11 with two disks");
        }
        /* the USB devices page, with the stand-in usbipd.exe */
        if (g_st_usbipd[0]) {
            wchar_t slog[WPATH], *sl;
            wcscpy(slog, g_st_usbipd);
            if ((sl = wcsrchr(slog, L'\\'))) wcscpy(sl + 1, L"usbipd-stub.log");
            DeleteFileW(slog);
            usbipd_exe_override = g_st_usbipd;
            SetEnvironmentVariableW(L"USBIPD_STUB", L"normal");
            ui_set_page(sd, PG_USB);
            ui_usb_refresh(sd);
            HWND hl = GetDlgItem(sd, IDC_USBHOST);
            ST(g_usbh_read == 1 && g_nusbh == 4 && ListView_GetItemCount(hl) == 4 && !strchr(g_usbh[1].desc, 0x1b), "USB page: usbipd's 4 devices, cleaned");
            ListView_SetItemState(hl, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            ui_usb_command(sd, IDC_USB_ADD);
            ST(g_nusbv == 1 && !strcmp(g_usbv[0].vid, "0781") && !strcmp(g_usbv[0].serial, "4C530001234"), "USB page: the stick added with its serial");
            ui_usb_command(sd, IDC_USB_ADD);
            ST(g_nusbv == 1 && strstr(g_st_last_ask, "already"), "USB page: no second copy");
            ListView_SetItemState(hl, 1, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            ui_usb_buttons(sd);
            char info[700];
            get_text8(sd, IDC_USB_INFO, info, sizeof info);
            ST(IsWindowEnabled(GetDlgItem(sd, IDC_USB_BIND)) && strstr(info, "usbipd bind --busid 1-7"), "USB page: an unshared device explained: %s", info);
            ui_usb_command(sd, IDC_USB_ADD);   /* not shared: asks to share it (the self-test answers Yes) */
            ST(g_nusbv == 2 && strstr(g_st_last_ask, "usbipd bind --busid 1-7"), "USB page: adding an unshared device offers to share it: %s", g_st_last_ask);
            char *bl = NULL;
            size_t bn = 0;
            for (int t = 0; t < 50 && !(bl = read_file_w(slog, 4096, &bn)); t++) Sleep(100);
            ST(bl && strstr(bl, "bind 1-7\r\n"), "USB page: usbipd bind --busid 1-7 ran (runas): %s", bl ? bl : "(no log)");
            free(bl);
            ST(!IsWindowEnabled(GetDlgItem(sd, IDC_USB_ATTACH)), "USB page: Attach now needs a running VM");
            ui_usb_show(sd);
            join_w(p, lib, L"settings-usb-added.bmp"); ST(save_bmp(sd, p), "USB page picture");
            usbipd_exe_override = L"C:\\nonexistent\\usbipd.exe";
            ui_usb_refresh(sd);
            get_text8(sd, IDC_USB_INFO, info, sizeof info);
            ST(g_usbh_read < 0 && strstr(info, "winget install --exact --id dorssel.usbipd-win") && ListView_GetItemCount(hl) == 0 &&
               IsWindowEnabled(GetDlgItem(sd, IDC_USB_INSTALL)), "USB page without usbipd-win: %s", info);
            join_w(p, lib, L"settings-10-usb-missing.bmp"); ST(save_bmp(sd, p), "USB page picture, no usbipd-win");
            /* Install usbipd-win: winget (the stand-in) in a console of its own; no winget: the releases page */
            wchar_t wg[WPATH];
            wcscpy(wg, g_st_usbipd);
            if ((sl = wcsrchr(wg, L'\\'))) wcscpy(sl + 1, L"winget.exe");
            DeleteFileW(slog);
            usbipd_winget_override = wg;
            usbipd_url_test = 1; usbipd_url_count = 0;
            ui_usb_command(sd, IDC_USB_INSTALL);
            bl = NULL;
            for (int t = 0; t < 50 && !(bl = read_file_w(slog, 4096, &bn)); t++) Sleep(100);
            ST(bl && strstr(bl, "winget install --exact --id dorssel.usbipd-win\r\n") && !usbipd_url_count,
               "Install usbipd-win ran winget: %s", bl ? bl : "(no log)");
            free(bl);
            usbipd_winget_override = L"C:\\nonexistent\\winget.exe";
            ui_usb_command(sd, IDC_USB_INSTALL);
            ST(usbipd_url_count == 1 && strstr(g_st_last_ask, MGR_USBIPD_URL) && strstr(g_st_last_ask, ".msi"),
               "Install usbipd-win without winget opens the releases page: %s", g_st_last_ask);
            ui_usb_command(sd, IDC_USB_MANUAL);
            ST(usbipd_url_count == 2 && strstr(g_st_last_ask, "Check again"), "Manual install: the page and the steps: %s", g_st_last_ask);
            usbipd_winget_override = NULL;
            usbipd_url_test = 0;
            usbipd_exe_override = g_st_usbipd;
            ui_usb_refresh(sd);   /* Check again: the list is back without a restart */
            ST(g_usbh_read == 1 && g_nusbh == 4 && !IsWindowEnabled(GetDlgItem(sd, IDC_USB_INSTALL)), "USB page: Check again after the install");
        }
        /* a picture of every page */
        mkdirs_w(lib);
        for (int pg = 0; pg < PG_N; pg++) {
            static const wchar_t *const pn[PG_N] = { L"general", L"system", L"display", L"storage", L"network", L"shares", L"sound", L"security", L"remote", L"usb", L"engine" };
            wchar_t fn[64];
            ui_set_page(sd, pg);
#define SHOWN(id) ((GetWindowLongPtrW(GetDlgItem(sd, (id)), GWL_STYLE) & WS_VISIBLE) != 0)   /* the dialog itself is hidden */
            ST(SHOWN(pg == PG_STORAGE ? IDC_DISKS : pg == PG_REMOTE ? IDC_VNC : pg == PG_GENERAL ? IDC_GEN_NOTE : IDC_PAGE_TITLE) &&
               (pg == PG_STORAGE) == SHOWN(IDC_DISK_ADD) && (pg == PG_SYSTEM) == SHOWN(IDC_RAM) && (pg == PG_SYSTEM) == SHOWN(IDC_MEMPAGES) && (pg == PG_SYSTEM) == SHOWN(IDC_MEMPAGES_HELP) && (pg == PG_SYSTEM) == SHOWN(IDC_X2APIC) && (pg == PG_SYSTEM) == SHOWN(IDC_PRIORITY) && (pg == PG_SYSTEM) == SHOWN(IDC_CPULIMIT) && (pg == PG_REMOTE) == SHOWN(IDC_VNC_PORT) &&
               (pg == PG_USB) == SHOWN(IDC_USBHOST) && (pg == PG_USB) == SHOWN(IDC_USB_INFO) && SHOWN(IDC_SET_NOTE),
               "page %d shows its own controls only", pg);
            _snwprintf(fn, 64, L"settings-%d-%ls.bmp", pg + 1, pn[pg]);
            fn[63] = 0;
            join_w(p, lib, fn); ST(save_bmp(sd, p), "settings page %d picture", pg);
        }
#undef SHOWN
        {   /* 0.6.5: Security > Keep UEFI variables: off without a bios-vars line, the file name offered */
            char bvt[MGR_PATH];
            get_text8(sd, IDC_BIOSVARS, bvt, sizeof bvt);
            ST(IsDlgButtonChecked(sd, IDC_KEEPVARS) != BST_CHECKED && !strcmp(bvt, MGR_VARS_FILE) && !IsWindowEnabled(GetDlgItem(sd, IDC_BIOSVARS)),
               "Keep UEFI variables: off for a VM without bios-vars, %s offered, greyed (%s)", MGR_VARS_FILE, bvt);
            CheckDlgButton(sd, IDC_KEEPVARS, BST_CHECKED);
            SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDC_KEEPVARS, BN_CLICKED), 0);
            ST(IsWindowEnabled(GetDlgItem(sd, IDC_BIOSVARS)), "ticked: the file name can be changed");
            SetDlgItemTextW(sd, IDC_BIOSVARS, L"st.vars");
            g_st_last_ask[0] = 0;
            SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
            ST(strstr(g_st_last_ask, "no UEFI variable store of its own") != NULL,
               "a firmware without a store of its own and no such file: refused with the way out: %s", g_st_last_ask);
            join_w(p, dir1, L"st.vars"); write_file_w(p, "VARS", 4);   /* the matching store, copied in by the user */
        }
        g_st_last_ask[0] = 0;
        SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
        list_refresh(dir1);
        i1 = find_vm(name1);
        ST(i1 >= 0 && mgr_other_get(&g_vms[i1].vm, "bios-vars") && !strcmp(mgr_other_get(&g_vms[i1].vm, "bios-vars"), "st.vars") &&
           !mgr_other_get(&g_vms[i1].vm, "bios-vars-from"), "Keep UEFI variables ticked with the file there: bios-vars = st.vars saved (%s)", g_st_last_ask);
        list_refresh(dir1);
        i1 = find_vm(name1);
        const MgrVm *sv = i1 >= 0 ? &g_vms[i1].vm : NULL;
        ST(sv && !strcmp(mgr_other_get(sv, "display"), "none") && !strcmp(mgr_other_get(sv, "uuid"), u) &&
           !mgr_other_get(sv, "guest-tools") && !strcmp(mgr_other_get(sv, "vga"), "virtio") && sv->nested && !strcmp(sv->kbd, "fi"),
           "settings saved: display none, the new UUID, no guest tools, vga virtio, the rest kept");
        ST(sv && mgr_other_get(sv, "close") && !strcmp(mgr_other_get(sv, "close"), "background"), "settings saved: close = background");
        ST(sv && mgr_other_get(sv, "hd-bus") && !strcmp(mgr_other_get(sv, "hd-bus"), "virtio"), "settings saved: hd-bus = virtio");
        ST(sv && mgr_other_get(sv, "on-crash") && !strcmp(mgr_other_get(sv, "on-crash"), "exit"), "settings saved: on-crash = exit");
        ST(sv && mgr_other_get(sv, "menu") && !strcmp(mgr_other_get(sv, "menu"), "always"), "settings saved: menu = always");
        ST(sv && mgr_other_get(sv, "host-key") && !strcmp(mgr_other_get(sv, "host-key"), "ralt"), "settings saved: host-key = ralt");
        {
            static char cb[CFG_MAX_FILE];
            char e2[200];
            ST(sv && mgr_other_get(sv, "virtio-input") && !*mgr_other_get(sv, "virtio-input") && mgr_vm_write(sv, cb, sizeof cb, e2, sizeof e2) &&
               strstr(cb, "\nvirtio-input\n") && strstr(cb, "\non-crash = exit\n"), "settings saved: virtio-input as a flag in vm.cfg");
            ST(sv && mgr_other_get(sv, "audio") && !*mgr_other_get(sv, "audio") && strstr(cb, "\naudio\n"), "settings saved: sound as a flag in vm.cfg");
            ST(sv && strstr(cb, "\nmic = on\n"), "settings saved: mic = on (the tick box)");
            ST(sv && strstr(cb, "\nmem-pages = large\n"), "settings saved: mem-pages = large");
            ST(sv && strstr(cb, "\nhyperv = on\n"), "settings saved: hyperv = on (the tick box)");
            ST(sv && strstr(cb, "\npriority = mmcss\n") && strstr(cb, "\ncpu-limit = 40\n") && strstr(cb, g_st_maxcpus),
               "settings saved: priority = mmcss, cpu-limit = 40,%s", g_st_maxcpus);
            ST(sv && strstr(cb, "\nnested = on\n") && strstr(cb, "\nrtc = local\n"), "settings saved: nested = on, rtc = local kept");
            ST(sv && strstr(cb, "\ngpu3d = on\n"), "settings saved: 3D acceleration ticked: gpu3d = on");
            ST(sv && strstr(cb, "\nmonitors = 2\n"), "settings saved: two monitors: monitors = 2");
            ST(sv && strstr(cb, "\nx2apic = off\n") && !mgr_x2apic_on(sv), "settings saved: x2APIC unticked: x2apic = off");
            ST(sv && strstr(cb, "\ntpm-protect = user\n"), "settings saved: TPM state encryption ticked: tpm-protect = user");
            ST(sv && strstr(cb, "\nagent-files = both\n") && strstr(cb, "\nagent-dir = C:\\Transfer\\from guest\n"),
               "settings saved: drag and drop ticked: agent-files = both, agent-dir as typed");
        ST(g_st_tpm_warned, "ticking TPM encryption warned to save the BitLocker recovery key");
            ST(sv && strstr(cb, "\nformat = 2\n") && strstr(cb, "\ndisk = bus=virtio,file=disk2.img\n") &&
               strstr(cb, "\ndisk = bus=ahci,media=cdrom,file=C:\\iso\\drivers.iso\n") && strstr(cb, "\nnet = user,host\n") &&
               strstr(cb, "\nnet = user,restrict=internet,model=e1000e\n") && strstr(cb, "\nshare = projects=") && strstr(cb, ",uid=1000,gid=1000\n") &&
               strstr(cb, "\nvnc = 0.0.0.0:5905,password=vnc.pw\n") && strstr(cb, "\nnote = Test machine: Windows 11 with two disks\n"),
               "settings saved: format 2 with disks, two cards, two shared folders, VNC, the note:\n%s", cb);
        }
        {   /* tpm-protect = user and a sealed state (its first bytes the magic): a new UUID is refused, saying why and what to do */
            char tb[MGR_PATH], tp8[MGR_PATH], keepu[64] = "";
            const char *tf = sv ? mgr_tpm_file(sv, tb, sizeof tb) : NULL;
            wchar_t tw[WPATH];
            int have = tf && full_path8(g_vms[i1].dir8, tf, tp8, sizeof tp8) && u2w(tp8, tw, WPATH);
            ST(have, "the TPM's state file is known: %s", tf ? tf : "(none)");
            size_t on = 0;
            char *orig = have ? read_file_w(tw, 32u << 20, &on) : NULL;
            if (have && write_file_w(tw, "vslopTPM\x01\0\0\0", 12)) {
                if (sv && mgr_other_get(sv, "uuid")) snprintf(keepu, sizeof keepu, "%s", mgr_other_get(sv, "uuid"));
                HWND td = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), mw, settings_proc, (LPARAM)&g_vms[i1]);
                if (td) {
                    SendMessageW(td, WM_COMMAND, MAKEWPARAM(IDC_UUID_NEW, BN_CLICKED), 0);
                    g_st_last_ask[0] = 0;
                    SendMessageW(td, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(IsWindow(td) && strstr(g_st_last_ask, "sealed with the VM's UUID") && strstr(g_st_last_ask, "untick the TPM's encryption"),
                       "a new UUID with a sealed TPM state refused, the dialog stays open: %s", g_st_last_ask);
                    if (IsWindow(td)) DestroyWindow(td);
                }
                list_refresh(dir1);
                i1 = find_vm(name1);
                sv = i1 >= 0 ? &g_vms[i1].vm : NULL;
                ST(sv && mgr_other_get(sv, "uuid") && !strcmp(mgr_other_get(sv, "uuid"), keepu), "the UUID kept in vm.cfg");
                if (orig) write_file_w(tw, orig, on); else DeleteFileW(tw);
            }
            free(orig);
        }
        {   /* the second disk is checked too: a VM on it is refused while this one runs */
            ST(vm_start(i1, err, sizeof err), "start with two disks: %s", err);
            memset(&nv, 0, sizeof nv);
            snprintf(nv.name, sizeof nv.name, "Third");
            nv.os = MGR_OS_OTHER;
            nv.disk = 1;
            w2u(dir1, nv.disk_path, sizeof nv.disk_path);
            strcat(nv.disk_path, "\\Disk2.IMG");
            wchar_t dir3[WPATH] = L"";
            ST(create_vm(&nv, dir3, err, sizeof err), "create Third: %s", err);
            list_refresh(NULL);
            int i3 = find_vm("Third");
            ST(i3 >= 0 && !vm_start(i3, err, sizeof err) && strstr(err, "in use") && strstr(err, "isk2"), "a disk of the running VM's disk lines refused: %s", err);
            i1 = find_vm(name1);
            int sl = i1 >= 0 ? run_find(g_vms[i1].dir) : -1;
            if (sl >= 0) { g_st_pid = g_run[sl].pid; pump(20000, child_has_window); vm_stop(sl); }
            pump(20000, none_running);
            ST(none_running(), "stopped again");
            i3 = find_vm("Third");
            ST(i3 >= 0 && vm_delete(i3, 0, err, sizeof err), "delete Third: %s", err);
            list_refresh(dir1);
            i1 = find_vm(name1);
            sv = i1 >= 0 ? &g_vms[i1].vm : NULL;
        }
        sd = NULL;
    }
    if (sd) DestroyWindow(sd);
    i1 = find_vm(name1);
    if (i1 >= 0) {   /* the Monitors box shows the file's monitors = N; another value is one monitor */
        static const struct { const char *v; int sel; } mv[] = { { "3", 2 }, { "4", 3 }, { "7", 0 }, { "0", 0 }, { "2x", 0 }, { "", 0 } };
        char keep[16] = "";
        const char *was = mgr_other_get(&g_vms[i1].vm, "monitors");
        if (was) snprintf(keep, sizeof keep, "%s", was);
        char vkeep[16] = "";
        const char *vw = mgr_other_get(&g_vms[i1].vm, "vga");
        if (vw) snprintf(vkeep, sizeof vkeep, "%s", vw);
        mgr_other_set(&g_vms[i1].vm, "vga", NULL);
        for (size_t k = 0; k < sizeof mv / sizeof mv[0]; k++) {
            mgr_other_set(&g_vms[i1].vm, "monitors", mv[k].v);
            HWND md = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), mw, settings_proc, (LPARAM)&g_vms[i1]);
            ST(md && SendDlgItemMessageW(md, IDC_MONITORS, CB_GETCURSEL, 0, 0) == mv[k].sel,
               "settings dialog: monitors = %s shows %d monitor(s)", mv[k].v, mv[k].sel + 1);
            if (md) DestroyWindow(md);
        }
        mgr_other_set(&g_vms[i1].vm, "monitors", keep[0] ? keep : NULL);
        mgr_other_set(&g_vms[i1].vm, "vga", vkeep[0] ? vkeep : NULL);
    }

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
        static const char gr[] = "WD C:\\lib\\x\nRF C:\\fw\\OVMF.fd\n";
        write_file_w(p, gr, sizeof gr - 1);
        ST(svc_helper_remove(dir1, dry) == 0, "removal plan");
        t = read_file_w(dry, 1 << 20, &n);
        ST(t && strstr(t, "revoke: WD C:\\lib\\x\n") && strstr(t, "revoke: RF C:\\fw\\OVMF.fd\n") && !strstr(t, "note:"), "removal plan: %s", t ? t : "");
        free(t);
        /* AUD-20: a damaged file is not taken line by line: the VM's own grants instead */
        static const char grbad[] = "WD C:\\lib\\x\nRF C:\\fw\\OVMF.fd\nbogus line\n";
        write_file_w(p, grbad, sizeof grbad - 1);
        ST(svc_helper_remove(dir1, dry) == 0, "removal plan, damaged service.grants");
        t = read_file_w(dry, 1 << 20, &n);
        ST(t && strstr(t, "note: service.grants is damaged (line 3") && !strstr(t, "C:\\lib\\x") && !strstr(t, "bogus") &&
           strstr(t, "revoke: WD ") && strstr(t, "Test VM"), "removal plan, damaged file: %s", t ? t : "");
        free(t);
        DeleteFileW(p);
        list_refresh(dir1);
        i1 = find_vm(name1);
        ST(i1 >= 0 && svc_query(&g_vms[i1]) < 0, "no service for the VM");
    }
    /* 10. import with a copy, and the import dialog */
    {
        wchar_t vb[WPATH], vbf[WPATH], vdi[WPATH], idir[WPATH];
        join_w(vb, lib, L"VirtualBox VMs");
        join_w(vbf, vb, L"Debian.vbox");
        join_w(vdi, vb, L"Debian.vdi");
        write_file_w(vdi, "vdi-bytes", 9);
        static const char vx[] =
            "<?xml version=\"1.0\"?>\n<VirtualBox xmlns=\"http://www.virtualbox.org/\" version=\"1.19-windows\">\n"
            "<Machine uuid=\"{1}\" name=\"Debian\" OSType=\"Debian_64\"><MediaRegistry><HardDisks>"
            "<HardDisk uuid=\"{d}\" location=\"Debian.vdi\" format=\"VDI\" type=\"Normal\"/></HardDisks></MediaRegistry>"
            "<Hardware><CPU count=\"4\"/><Memory RAMSize=\"2048\"/>"
            "<Network><Adapter slot=\"0\" enabled=\"true\" type=\"82540EM\"><NAT><Forwarding name=\"ssh\" proto=\"1\" hostport=\"2222\" guestport=\"22\"/></NAT></Adapter>"
            "<Adapter slot=\"1\" enabled=\"true\"><BridgedInterface name=\"eth0\"/></Adapter></Network>"
            "<SharedFolders><SharedFolder name=\"src\" hostPath=\"C:\\src\" writable=\"true\"/></SharedFolders></Hardware>"
            "<StorageControllers><StorageController name=\"IDE\" type=\"PIIX4\"><AttachedDevice type=\"HardDisk\" port=\"0\" device=\"0\">"
            "<Image uuid=\"{D}\"/></AttachedDevice></StorageController></StorageControllers></Machine></VirtualBox>\n";
        write_file_w(vbf, vx, sizeof vx - 1);
        static MgrVbox x;
        char msg[4000];
        ST(vbox_read(vbf, &x, msg, sizeof msg), "read Debian.vbox: %s", msg);
        ImportAsk ia = { &x, 0 };
        HWND idl = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_IMPORT), mw, import_proc, (LPARAM)&ia);
        ST(idl != NULL, "import dialog");
        if (idl) {
            char nm[2000];
            get_text8(idl, IDC_IMP_NOTMAPPED, nm, sizeof nm);
            ST(strstr(nm, "port forward") || strstr(nm, "forwarding"), "import dialog lists what is not mapped: %s", nm);
            ST(IsDlgButtonChecked(idl, IDC_IMP_INPLACE) && IsWindowEnabled(GetDlgItem(idl, IDC_IMP_COPY)), "import dialog: in place by default, copy possible");
            join_w(p, lib, L"dialog-import.bmp"); ST(save_bmp(idl, p), "import dialog picture");
            CheckRadioButton(idl, IDC_IMP_INPLACE, IDC_IMP_COPY, IDC_IMP_COPY);
            SendMessageW(idl, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
            ST(ia.copy, "import dialog: copy chosen");
            DestroyWindow(idl);
        }
        ST(import_from(vbf, &x, 1, idir, msg, sizeof msg), "import with a copy: %s", msg);
        list_refresh(NULL);
        int k = find_vm("Debian");
        wchar_t cp[WPATH];
        join_w(cp, idir, L"Debian.vdi");
        size_t n1 = 0, n2 = 0;
        char *a = read_file_w(cp, 64, &n1), *b = read_file_w(vdi, 64, &n2);
        ST(k >= 0 && !strcmp(g_vms[k].vm.hda, "Debian.vdi") && a && n1 == 9 && !memcmp(a, "vdi-bytes", 9) && b && n2 == 9 && !memcmp(b, "vdi-bytes", 9),
           "the copy is in the VM's folder, the VirtualBox disk untouched");
        ST(k >= 0 && g_vms[k].vm.nshare == 1 && g_vms[k].vm.cpus == 4 && strstr(g_vms[k].vm.net, "model=e1000e"), "imported: shared folder, CPUs, e1000e");
        free(a); free(b);
    }
    /* 11. import a vslop command line: the owner's own (tools/vslop_mgr.py's
     * images: and disks:), checked by the real vslop.exe -check-args */
    {
        wchar_t bench[WPATH], iso[WPATH], dsk[WPATH], f[WPATH];
        char iso8[WPATH], dsk8[WPATH];
        join_w(bench, lib, L"bench"); join_w(iso, bench, L"iso"); join_w(dsk, bench, L"disks");
        mkdirs_w(iso); mkdirs_w(dsk);
        w2u(iso, iso8, sizeof iso8); w2u(dsk, dsk8, sizeof dsk8);
        join_w(f, iso, L"OVMF_CODE_4M.fd"); write_file_w(f, "fw", 2);
        join_w(f, dsk, L"win11.img"); write_file_w(f, "disk-bytes", 10);
        join_w(f, dsk, L"win11.tpm"); write_file_w(f, "tpm", 3);
        join_w(f, dsk, L"win11-sb.vars"); write_file_w(f, "vars", 4);
        memset(&g_ic, 0, sizeof g_ic);
        snprintf(g_ic.init, sizeof g_ic.init, "%s",
                 "vslop.exe -bios images:OVMF_CODE_4M.fd -bios-vars disks:win11-sb.vars -hda disks:win11.img -tpm disks:win11.tpm "
                 "-m 4096 -smp 4 -usb -net user,model=e1000e -kbd fi -control auto -serial tcp:auto");
        HWND id = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_IMPORTCMD), mw, importcmd_proc, 0);
        ST(id != NULL, "import command line dialog");
        if (id) {
            char *t = ic_text(id, IDC_IC_MSGS);
            ST(t && g_ic.chk.ended, "vslop.exe -check-args answered (version %s)", g_ic.chk.version);
            ST(t && strstr(t, "vslop_mgr.py") && strstr(t, "Left out: -control auto") && strstr(t, "Left out: -serial tcp:auto") &&
               !IsWindowEnabled(GetDlgItem(id, IDOK)), "images:/disks: asked for, -control/-serial left out, Import off:\n%s", t ? t : "");
            free(t);
            join_w(p, lib, L"dialog-importcmd-folders.bmp"); ST(save_bmp(id, p), "picture");
            set_text8(id, IDC_IC_IMAGES, iso8);
            set_text8(id, IDC_IC_DISKS, dsk8);
            ic_recheck(id);
            t = ic_text(id, IDC_IC_MSGS);
            ST(IsWindowEnabled(GetDlgItem(id, IDOK)), "Import on with the folders:\n%s", t ? t : "");
            free(t);
            char *cf = ic_text(id, IDC_IC_CFG), *cm = ic_text(id, IDC_IC_CMD), want[WPATH + 40];
            snprintf(want, sizeof want, "bios = %s\\OVMF_CODE_4M.fd", iso8);
            ST(cf && strstr(cf, want) && strstr(cf, "rtc = local") && strstr(cf, "smp = 4") && !strstr(cf, "\ncontrol") && strstr(cf, "# Imported from a command line"),
               "vm.cfg shown:\n%s", cf ? cf : "");
            ST(cm && strstr(cm, " -config ") && strstr(cm, "win11\\vm.cfg") && strstr(cm, "-attach win11 -control pipe:win11"), "command shown: %s", cm ? cm : "");
            free(cf); free(cm);
            join_w(p, lib, L"dialog-importcmd.bmp"); ST(save_bmp(id, p), "picture");
            CheckRadioButton(id, IDC_IC_INPLACE, IDC_IC_COPY, IDC_IC_MOVE);
            SendMessageW(id, WM_COMMAND, MAKEWPARAM(IDC_IC_MOVE, BN_CLICKED), 0);
            cf = ic_text(id, IDC_IC_CFG);
            ST(g_ic.mode == IMP_MOVE && cf && strstr(cf, "hda = win11.img") && strstr(cf, "tpm = win11.tpm") && strstr(cf, "bios-vars = win11-sb.vars"), "moved vm.cfg:\n%s", cf ? cf : "");
            free(cf);
            join_w(p, lib, L"dialog-importcmd-move.bmp"); ST(save_bmp(id, p), "picture");
            SendMessageW(id, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
            ST(g_ic.dir[0], "imported: %s", g_ic.msg);
            DestroyWindow(id);
            list_refresh(NULL);
            int k = find_vm("win11");
            wchar_t moved[WPATH], old[WPATH];
            join_w(moved, g_ic.dir, L"win11.img");
            join_w(old, dsk, L"win11.img");
            ST(k >= 0 && !strcmp(g_vms[k].vm.hda, "win11.img") && file_exists_w(moved) && !file_exists_w(old) &&
               g_vms[k].vm.ram_mb == 4096 && !g_vms[k].vm.control_port, "the VM is in the list, its disk moved into its folder");
        }
        /* a bad command: every reason listed, Import off */
        memset(&g_ic, 0, sizeof g_ic);
        snprintf(g_ic.init, sizeof g_ic.init, "%s", "build\\vslop -hda C:\\x.img -smp 99 -bogus -kbd de");
        id = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_IMPORTCMD), mw, importcmd_proc, 0);
        if (id) {
            char *t = ic_text(id, IDC_IC_MSGS);
            ST(t && strstr(t, "-smp must be between 1 and 64") && strstr(t, "-bogus: not a vslop option") && strstr(t, "-kbd de") &&
               !IsWindowEnabled(GetDlgItem(id, IDOK)), "errors listed:\n%s", t ? t : "");
            free(t);
            join_w(p, lib, L"dialog-importcmd-errors.bmp"); ST(save_bmp(id, p), "picture");
            DestroyWindow(id);
        }
    }
    /* 12a. Settings > Storage: removing a disk the snapshots hold asks, then
     * runs vslop.exe -snapshot DIR detach-disk PATH keep|merge before vm.cfg
     * is saved (0.7; --snap-vslop: the real vslop.exe) */
    if (g_sn_vslop[0]) {
        for (int round = 0; round < 2; round++) {
            const wchar_t *vn = round ? L"Detach Merge" : L"Detach Keep";
            wchar_t ddir[WPATH], f[WPATH];
            join_w(ddir, lib, vn);
            CreateDirectoryW(ddir, NULL);
            char dcfg[200];
            snprintf(dcfg, sizeof dcfg, "format = 2\nname = %s\nm = 256\ndisk = disk.img,bus=ahci\ndisk = data.img,bus=ahci\n",
                     round ? "Detach Merge" : "Detach Keep");
            join_w(f, ddir, L"vm.cfg"); write_file_w(f, dcfg, strlen(dcfg));
            static char dimg[1 << 20];
            for (size_t q = 0; q < sizeof dimg; q++) dimg[q] = (char)(q * 13 + round);
            join_w(f, ddir, L"disk.img"); write_file_w(f, dimg, sizeof dimg);
            join_w(f, ddir, L"data.img"); write_file_w(f, dimg, sizeof dimg);
            char exe8[WPATH], dir8[WPATH], out[4096];
            static wchar_t cmd[8192];
            w2u(g_sn_vslop, exe8, sizeof exe8);
            w2u(ddir, dir8, sizeof dir8);
            const char *a[] = { exe8, "-snapshot", dir8, "take", "S1" };
            long code = build_cmdline(a, 5, cmd, 8192) ? mgr_job_run(mw, g_sn_vslop, cmd, "Taking...", out, sizeof out) : -1;
            ST(code == 0, "detach: a snapshot of two disks taken: %ld %s", code, out);
            char vn8[64];
            w2u(vn, vn8, sizeof vn8);
            list_refresh(NULL);
            int k = find_vm(vn8);
            HWND sd = k >= 0 ? CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SETTINGS), mw, settings_proc, (LPARAM)&g_vms[k]) : NULL;
            ST(sd != NULL, "detach: settings of %s", vn8);
            if (!sd) continue;
            int at = -1;
            for (int q = 0; q < g_ndrv; q++) if (!strcmp(g_drv[q].d.file, "data.img")) at = q;
            ST(at >= 0, "detach: data.img in the Storage list");
            ListView_SetItemState(GetDlgItem(sd, IDC_DISKS), at, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDC_DISK_REMOVE, BN_CLICKED), 0);
            g_st_detach_answer = round ? IDYES : 0;   /* 0: the default button, keep */
            g_st_detach_cmd[0] = 0;
            SendMessageW(sd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
            g_st_detach_answer = 0;
            if (IsWindow(sd)) DestroyWindow(sd);
            size_t n = 0;
            join_w(f, ddir, L"snapshots.cfg");
            char *sc = read_file_w(f, 512 * 1024, &n);
            join_w(f, ddir, L"vm.cfg");
            size_t vnn = 0;
            char *vc = read_file_w(f, 64 * 1024, &vnn);
            ST(wcsstr(g_st_detach_cmd, L" detach-disk ") && wcsstr(g_st_detach_cmd, round ? L" merge" : L" keep"),
               "detach: vslop run with detach-disk %s: %ls", round ? "merge" : "keep", g_st_detach_cmd);
            ST(vc && !strstr(vc, "data.img"), "detach: vm.cfg saved without the disk:\n%s", vc ? vc : "");
            if (round) ST(sc && !strstr(sc, "data.img") && strstr(sc, "disk = disk.img"), "detach merge: snapshots.cfg without it, the other disk's kept:\n%s", sc ? sc : "");
            else ST(sc && strstr(sc, "\naside = data.img\n") && strstr(sc, "\naside-images = "), "detach keep: set aside in snapshots.cfg:\n%s", sc ? sc : "");
            free(sc); free(vc);
            if (round) continue;
            /* Combine with the disk set aside: the question names it, and it
             * is merged into data.img too (its contents as it was last) */
            list_refresh(NULL);
            k = find_vm(vn8);
            HWND cd = k >= 0 ? CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SNAPS), mw, sn_proc, (LPARAM)&g_vms[k]) : NULL;
            ST(cd != NULL, "detach keep, combine: the snapshots window");
            if (!cd) continue;
            g_st_last_ask[0] = 0;
            sn_combine(cd);
            ST(strstr(g_st_last_ask, "set aside") && strstr(g_st_last_ask, "data.img"),
               "detach keep, combine: the question names the disk set aside: %s", g_st_last_ask);
            ST(wcsstr(g_sn_cmd, L" combine -yes"), "detach keep, combine: vslop run with combine -yes: %ls", g_sn_cmd);
            join_w(f, ddir, L"snapshots.cfg");
            sc = read_file_w(f, 512 * 1024, &n);
            ST(!sc && g_sn.l.n == 0, "detach keep, combine: no snapshots left (%s)", g_sn.last);
            free(sc);
            join_w(f, ddir, L"data.img");
            char *dd = read_file_w(f, sizeof dimg + 1, &n);
            ST(dd && n == sizeof dimg && !memcmp(dd, dimg, n), "detach keep, combine: data.img holds the disk (%zu bytes)", n);
            free(dd);
            DestroyWindow(cd);
        }
    } else say("note: no --snap-vslop: Storage's detach of a disk with snapshots is not run");
    /* 12. snapshots: the window, and Take/Restore/Delete through vslop.exe
     * -snapshot (--snap-vslop: the real one, with stand-in WHP DLLs) */
    {
        wchar_t sdir[WPATH], f[WPATH];
        join_w(sdir, lib, L"Snap VM");
        CreateDirectoryW(sdir, NULL);
        static const char scfg[] = "format = 2\nname = Snap VM\ndisk = disk.img,bus=ahci\ndisk = cd.iso,media=cdrom\n";
        join_w(f, sdir, L"vm.cfg"); write_file_w(f, scfg, sizeof scfg - 1);
        static char img[2 << 20];
        for (size_t q = 0; q < sizeof img; q++) img[q] = (char)(q * 7 + q / 4096);
        join_w(f, sdir, L"disk.img"); write_file_w(f, img, sizeof img);
        list_refresh(NULL);
        int k = find_vm("Snap VM");
        ST(k >= 0, "the snapshot test VM is listed");
        HWND sd = k >= 0 ? CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SNAPS), mw, sn_proc, (LPARAM)&g_vms[k]) : NULL;
        ST(sd != NULL, "snapshots window");
        if (sd) {
            SetWindowPos(sd, NULL, 0, 0, 760, 440, SWP_NOZORDER | SWP_NOMOVE);
            HWND tv = GetDlgItem(sd, IDC_SN_TREE);
            ST(TreeView_GetCount(tv) == 1 && IsWindowEnabled(GetDlgItem(sd, IDC_SN_TAKE)) && !IsWindowEnabled(GetDlgItem(sd, IDC_SN_DELETE)),
               "no snapshots: the current state alone, Take on, Delete off");
            if (g_sn_vslop[0]) {
                SnTake t1 = { "Installed", "Fresh install\\nsecond line" }, t2 = { "Updated", "" };
                sn_take(sd, &t1);
                sn_take(sd, &t2);
                ST(g_sn.l.n == 2 && TreeView_GetCount(tv) == 3, "two snapshots taken: %d (%s)", g_sn.l.n, g_sn.last);
                for (int q = 0; q < g_sn.l.n; q++) if (!strcmp(g_sn.l.s[q].name, "Installed")) TreeView_SelectItem(tv, g_sn.l.s[q].item);
                ST(IsWindowEnabled(GetDlgItem(sd, IDC_SN_RESTORE)) && IsWindowEnabled(GetDlgItem(sd, IDC_SN_DELETE)), "a snapshot selected: Restore and Delete on");
                char info[2000];
                get_text8(sd, IDC_SN_INFO, info, sizeof info);
                ST(strstr(info, "Fresh install") && strstr(info, "second line"), "the details show the description: %s", info);
                join_w(p, lib, L"snapshots.bmp"); ST(save_bmp(sd, p), "snapshots window picture");
                sn_restore(sd);   /* the default answer: keep the current state as a snapshot first */
                const SnItem *cur = sn_find(&g_sn.l, g_sn.l.current);
                ST(g_sn.l.n == 3 && cur && !strcmp(cur->name, "Installed") && strstr(g_st_last_ask, "lost"),
                   "restore kept the current state as a snapshot: %d (%s)", g_sn.l.n, g_sn.last);
                for (int q = 0; q < g_sn.l.n; q++) if (!strcmp(g_sn.l.s[q].name, "Updated")) TreeView_SelectItem(tv, g_sn.l.s[q].item);
                sn_delete(sd);
                ST(g_sn.l.n == 2 && !sn_find(&g_sn.l, 2), "a snapshot deleted: %d (%s)", g_sn.l.n, g_sn.last);
                join_w(p, lib, L"snapshots-after.bmp"); save_bmp(sd, p);
            } else {
                say("note: no --snap-vslop: the snapshot actions are not run");
            }
            int fs = -1;   /* a running VM: Take and Restore through it (live), Delete off, and why */
            for (int q = 0; q < MAX_RUN; q++) if (!g_run[q].used) { fs = q; break; }
            if (fs >= 0) {
                g_run[fs].used = 1;
                wcscpy(g_run[fs].dir, g_vms[k].dir);
                /* first as a VM an older vslop started: no control pipe. Said on
                 * the reason line, Take and Restore off, a click refused with it */
                for (int q = 0; q < g_sn.l.n; q++) if (g_sn.l.s[q].state) { TreeView_SelectItem(tv, g_sn.l.s[q].item); break; }
                sn_info(sd);
                char why[400];
                get_text8(sd, IDC_SN_REASON, why, sizeof why);
                ST(strstr(why, "started by an older vslop") && strstr(why, "power it off and start it again from this manager") &&
                   !IsWindowEnabled(GetDlgItem(sd, IDC_SN_TAKE)) && !IsWindowEnabled(GetDlgItem(sd, IDC_SN_RESTORE)) &&
                   !IsWindowEnabled(GetDlgItem(sd, IDC_SN_DELETE)),
                   "running without a control pipe: Take, Restore and Delete off, and why: %s", why);
                join_w(p, lib, L"snapshots-oldvslop.bmp"); save_bmp(sd, p);
                wcscpy(g_sn_cmd, L"none");
                g_st_last_ask[0] = 0;
                SnTake t0 = { "Old one", "" };
                sn_take(sd, &t0);
                ST(!wcscmp(g_sn_cmd, L"none") && strstr(g_st_last_ask, "started by an older vslop"),
                   "and Take refused with it, vslop not run: %s", g_st_last_ask);
                /* then with its control pipe there (a stand-in that never answers) */
                char pid8[MGR_ID_MAX + 1], fn8[MGR_NAME * 3];
                w2u(vm_folder_name(&g_vms[k]), fn8, sizeof fn8);
                mgr_attach_id(g_vms[k].vm.name[0] ? g_vms[k].vm.name : fn8, pid8, sizeof pid8);
                wchar_t ppn[MGR_ID_MAX + 40];
                _snwprintf(ppn, MGR_ID_MAX + 39, L"\\\\.\\pipe\\vslop-%hs", pid8);
                ppn[MGR_ID_MAX + 39] = 0;
                HANDLE ph = CreateNamedPipeW(ppn, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                             1, 4096, 4096, 0, NULL);
                ST(ph != INVALID_HANDLE_VALUE, "a stand-in control pipe");
                TreeView_SelectItem(tv, TreeView_GetRoot(tv));   /* a snapshot taken powered off */
                sn_info(sd);
                get_text8(sd, IDC_SN_REASON, why, sizeof why);
                int sel = sn_selected(sd);
                ST(IsWindowEnabled(GetDlgItem(sd, IDC_SN_TAKE)) && !IsWindowEnabled(GetDlgItem(sd, IDC_SN_DELETE)) &&
                   (!sel || !IsWindowEnabled(GetDlgItem(sd, IDC_SN_RESTORE))) && strstr(why, "running") && strstr(why, "powered off"),
                   "while the VM runs: Take on, Delete off (and Restore of a powered-off snapshot), and why: %s", why);
                join_w(p, lib, L"snapshots-running.bmp"); save_bmp(sd, p);
                /* the VM says a snapshot is not possible now (its 3D in use): Take off before
                 * a click, and the VM's reason with what to do in the right pane (0.5) */
                g_sn_check_fake = "ERR snapshot not possible now: the guest is using the 3D GPU (-gpu3d on) and its "
                                  "state cannot be saved yet. To snapshot this VM, turn 3D off";
                sn_check();
                sn_info(sd);
                get_text8(sd, IDC_SN_REASON, why, sizeof why);
                {
                    static char inf[16000];
                    get_text8(sd, IDC_SN_INFO, inf, sizeof inf);
                    ST(!IsWindowEnabled(GetDlgItem(sd, IDC_SN_TAKE)) && strstr(why, "Take is off") &&
                       strstr(inf, "Take is off: the guest is using the 3D GPU") && strstr(inf, "turn 3D off"),
                       "the VM cannot be snapshotted now: Take off, and why: %s / %s", why, inf);
                }
                join_w(p, lib, L"snapshots-check.bmp"); save_bmp(sd, p);
                g_sn_check_fake = "OK snapshot possible";
                sn_check();
                sn_info(sd);
                ST(IsWindowEnabled(GetDlgItem(sd, IDC_SN_TAKE)), "possible again: Take on");
                g_sn_check_fake = NULL;
                g_sn.check[0] = 0;
                /* while vslop works: a marquee and what it does (a running VM cannot say how far it is) */
                g_sn.busy = 1;
                snprintf(g_sn.what, sizeof g_sn.what, "Taking the snapshot... The running VM writes or reads all its memory: this can take a minute.");
                sn_info(sd);
                get_text8(sd, IDC_SN_REASON, why, sizeof why);
                ST(g_sn.bar && (GetWindowLongW(g_sn.bar, GWL_STYLE) & (WS_VISIBLE | PBS_MARQUEE)) == (WS_VISIBLE | PBS_MARQUEE) &&
                   strstr(why, "Taking the snapshot") && !IsWindowEnabled(GetDlgItem(sd, IDC_SN_TAKE)),
                   "busy: the marquee runs, the reason line says what vslop does: %s", why);
                join_w(p, lib, L"snapshots-busy.bmp"); save_bmp(sd, p);
                g_sn.busy = 0;
                sn_info(sd);
                ST(!(GetWindowLongW(g_sn.bar, GWL_STYLE) & WS_VISIBLE), "done: the marquee is gone");
                if (g_sn_vslop[0]) {
                    /* the take goes to "vslop snapshot DIR take": vslop.exe asks the VM it finds
                     * running (running.pid: this process) through its control pipe - none here */
                    wchar_t pf[WPATH];
                    FILETIME c0, e0, k0, u0;
                    GetProcessTimes(GetCurrentProcess(), &c0, &e0, &k0, &u0);
                    char pl[64];
                    int pn = snprintf(pl, sizeof pl, "%lu %llu\n", (unsigned long)GetCurrentProcessId(),
                                      ((unsigned long long)c0.dwHighDateTime << 32) | c0.dwLowDateTime);
                    join_w(pf, g_vms[k].dir, L"running.pid");
                    write_file_w(pf, pl, (size_t)pn);
                    SnTake t3 = { "Live one", "" };
                    int before = g_sn.l.n;
                    sn_take(sd, &t3);
                    ST(wcsstr(g_sn_cmd, L" snapshot \"") && !wcsstr(g_sn_cmd, L"-snapshot") && wcsstr(g_sn_cmd, L" take \"Live one\"") &&
                       strstr(g_sn.last, "control pipe did not answer") && g_sn.l.n == before,
                       "a running VM's take goes through vslop snapshot and its control pipe: %ls -> %s (%d -> %d)", g_sn_cmd, g_sn.last, before, g_sn.l.n);
                    DeleteFileW(pf);
                }
                if (ph != INVALID_HANDLE_VALUE) CloseHandle(ph);
                g_run[fs].used = 0;
                g_run[fs].dir[0] = 0;
            }
            DestroyWindow(sd);
        }
        /* Combine (0.7): the question lists every snapshot it deletes, vslop
         * combines with -yes, its progress lines make the bar determinate and
         * reach 100% without going back; the disk keeps its contents */
        if (g_sn_vslop[0]) {
            wchar_t cdir[WPATH];
            join_w(cdir, lib, L"Combine VM");
            CreateDirectoryW(cdir, NULL);
            static const char ccfg[] = "format = 2\nname = Combine VM\ndisk = disk.img,bus=ahci\n";
            join_w(f, cdir, L"vm.cfg"); write_file_w(f, ccfg, sizeof ccfg - 1);
            static char cimg[3 << 20];
            for (size_t q = 0; q < sizeof cimg; q++) cimg[q] = (char)(q * 13 + q / 512);
            join_w(f, cdir, L"disk.img"); write_file_w(f, cimg, sizeof cimg);
            list_refresh(NULL);
            int kc = find_vm("Combine VM");
            HWND cd = kc >= 0 ? CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SNAPS), mw, sn_proc, (LPARAM)&g_vms[kc]) : NULL;
            ST(cd != NULL, "combine: the snapshots window");
            if (cd) {
                SetWindowPos(cd, NULL, 0, 0, 760, 440, SWP_NOZORDER | SWP_NOMOVE);
                ST(!IsWindowEnabled(GetDlgItem(cd, IDC_SN_COMBINE)), "combine: off without snapshots");
                SnTake c1 = { "Before the update", "" }, c2 = { "After the update", "" };
                sn_take(cd, &c1);
                sn_take(cd, &c2);
                ST(g_sn.l.n == 2 && IsWindowEnabled(GetDlgItem(cd, IDC_SN_COMBINE)), "combine: two snapshots, Combine on (%s)", g_sn.last);
                join_w(p, lib, L"snapshots-combine.bmp"); save_bmp(cd, p);
                g_st_sn_pn = 0; g_st_sn_pmax = -1; g_st_sn_pback = 0; g_st_sn_pdet = 0;
                g_st_last_ask[0] = 0;
                join_w(g_st_sn_shot, lib, L"snapshots-combining.bmp");
                sn_combine(cd);
                ST(strstr(g_st_last_ask, "Before the update") && strstr(g_st_last_ask, "After the update") && strstr(g_st_last_ask, "cannot be undone"),
                   "combine: the question lists the snapshots it deletes: %s", g_st_last_ask);
                ST(wcsstr(g_sn_cmd, L" combine -yes"), "combine: vslop -snapshot DIR combine -yes: %ls", g_sn_cmd);
                join_w(f, cdir, L"snapshots.cfg");
                size_t cn = 0;
                char *left = read_file_w(f, 1 << 20, &cn);
                ST(!left && g_sn.l.n == 0 && !IsWindowEnabled(GetDlgItem(cd, IDC_SN_COMBINE)), "combine: no snapshots left (%s)", g_sn.last);
                free(left);
                ST(g_st_sn_pn > 0 && g_st_sn_pmax == 100 && !g_st_sn_pback && g_st_sn_pdet,
                   "combine: progress shown on a determinate bar up to 100%%, never back: %d lines, highest %d, back %d, determinate %d",
                   g_st_sn_pn, g_st_sn_pmax, g_st_sn_pback, g_st_sn_pdet);
                ST(!strstr(g_sn.last, "\rMerging") && strstr(g_sn.last, "Merging: 3 MB of 3 MB (100%)"),
                   "combine: the last progress line kept in the answer, the others not: %s", g_sn.last);
                ST(GetWindowLongW(g_sn.bar, GWL_STYLE) & PBS_MARQUEE, "combine: the bar a marquee again for the next action");
                join_w(f, cdir, L"disk.img");
                char *disk = read_file_w(f, sizeof cimg + 1, &cn);
                ST(disk && cn == sizeof cimg && !memcmp(disk, cimg, cn), "combine: the disk's contents kept (%zu bytes)", cn);
                free(disk);
                DestroyWindow(cd);
            }
        }
        SnTake tk;
        memset(&tk, 0, sizeof tk);
        sn_default_name(tk.name, sizeof tk.name);
        HWND td = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_SNAPTAKE), mw, sn_take_proc, (LPARAM)&tk);
        ST(td != NULL, "take dialog");
        if (td) { join_w(p, lib, L"dialog-snapshot-take.bmp"); ST(save_bmp(td, p), "take dialog picture"); DestroyWindow(td); }
    }
    /* 12. a VM folder moved to another drive: vm.cfg's absolute paths into
     * its old place repaired at start (vm_repair_paths()), the old vm.cfg
     * kept as vm.cfg.bak; a path outside the folder left as it was */
    {
        wchar_t mdir[WPATH], f[WPATH];
        join_w(mdir, lib, L"Moved VM");
        join_w(f, mdir, L"Snapshots");
        mkdirs_w(f);
        join_w(f, mdir, L"disk.img"); write_file_w(f, "D", 1);
        join_w(f, mdir, L"Snapshots\\{x}.vdi"); write_file_w(f, "V", 1);
        static const char mcfg[] = "format = 2\nname = Moved VM\nhda = Q:\\old\\Moved VM\\disk.img\n"
                                   "disk = Q:\\old\\Moved VM\\Snapshots\\{x}.vdi\ncdrom = Q:\\iso\\gone.iso\n";
        join_w(f, mdir, L"vm.cfg"); write_file_w(f, mcfg, sizeof mcfg - 1);
        list_refresh(NULL);
        int k = find_vm("Moved VM");
        ST(k >= 0 && vm_start(k, err, sizeof err), "start a VM whose folder moved: %s", err);
        ST(strstr(g_path_notes, "Q:\\old\\Moved VM\\disk.img -> disk.img") && strstr(g_path_notes, "-> Snapshots/{x}.vdi") &&
           strstr(g_path_notes, "vm.cfg.bak") && !strstr(g_path_notes, "gone.iso"), "the note: %s", g_path_notes);
        size_t cn = 0;
        char *cf = read_file_w(f, 1 << 20, &cn);
        ST(cf && strstr(cf, "\nhda = disk.img\n") && strstr(cf, "file=Snapshots/{x}.vdi\n") && strstr(cf, "\ncdrom = Q:\\iso\\gone.iso\n"),
           "vm.cfg names the moved files relative to its folder:\n%s", cf ? cf : "");
        free(cf);
        join_w(f, mdir, L"vm.cfg.bak");
        cf = read_file_w(f, 1 << 20, &cn);
        ST(cf && cn == sizeof mcfg - 1 && !memcmp(cf, mcfg, cn), "the old vm.cfg kept as vm.cfg.bak");
        free(cf);
        pump(10000, none_running);
        join_w(f, mdir, L"console.log");
        cf = read_file_w(f, 1 << 20, &cn);
        ST(cf && strstr(cf, "vslop-manager: The VM's folder has moved"), "console.log says so:\n%s", cf ? cf : "");
        free(cf);
        k = find_vm("Moved VM");
        ST(k >= 0 && vm_start(k, err, sizeof err) && !g_path_notes[0], "the next start: nothing more to repair: %s", g_path_notes);
        pump(10000, none_running);
        k = find_vm("Moved VM");
        ST(k >= 0 && vm_delete(k, 1, err, sizeof err), "delete the moved VM: %s", err);
        join_w(f, mdir, L"vm.cfg.bak");
        ST(!file_exists_w(f), "vm.cfg.bak deleted with the VM");
        list_refresh(NULL);
    }
    /* 12a. VM operations (0.4): "saved" in the list, Clone... through
     * vslop.exe clone (progress, the copy listed), Size... through vslop
     * -resize, Save state of a VM with no control pipe (refused, runs on) */
    {
        wchar_t vdir[WPATH], f[WPATH];
        join_w(vdir, lib, L"Saved VM");
        CreateDirectoryW(vdir, NULL);
        static const char vcfg[] = "format = 2\nname = Saved VM\nhda = disk.img\n";
        static const char vsnap[] = "format = 1\ndisk = disk.img\ncurrent = 1\ntop = 2\n\nsnapshot = 1\nparent = 0\nname = Saved state\n"
                                    "state = Snapshots/{11111111-2222-4333-8444-555555555555}.state\nimages = 1\n";
        join_w(f, vdir, L"vm.cfg"); write_file_w(f, vcfg, sizeof vcfg - 1);
        join_w(f, vdir, L"snapshots.cfg"); write_file_w(f, vsnap, sizeof vsnap - 1);
        list_refresh(NULL);
        int k = find_vm("Saved VM");
        wchar_t st[64] = L"";
        if (k >= 0) ListView_GetItemText(g_list, lbl_row_of(k), LCOL_STATE, st, 64);
        ST(k >= 0 && !wcscmp(st, L"saved"), "a saved VM is listed as saved: %ls", st);
        join_w(f, vdir, L"snapshots.cfg"); DeleteFileW(f);
        join_w(f, vdir, L"vm.cfg"); DeleteFileW(f);
        RemoveDirectoryW(vdir);
        list_refresh(NULL);
        ST(vo_percent("copying disk.vdi: 35%") == 35 && vo_percent("copying a b: 100%") == 100 && vo_percent("copying x:5%") < 0 &&
           vo_percent("Cloned 50%") < 0 && vo_percent("copying x: 1000%") < 0, "progress lines read");
        k = find_vm("Snap VM");
        if (k >= 0 && g_sn_vslop[0]) {
            memset(&g_vc, 0, sizeof g_vc);
            static VmItem copy;
            copy = g_vms[k];
            g_vc.it = &copy;
            HWND cd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_CLONE), mw, vo_clone_proc, 0);
            ST(cd != NULL, "clone dialog");
            if (cd) {
                char n[200];
                get_text8(cd, IDC_CL_NAME, n, sizeof n);
                ST(!strcmp(n, "Snap VM copy"), "the copy's name offered: %s", n);
                join_w(p, lib, L"dialog-clone.bmp"); ST(save_bmp(cd, p), "clone dialog picture");
                SendMessageW(cd, WM_COMMAND, IDOK, 0);
                DWORD t0 = GetTickCount();
                while (!g_vc.done && GetTickCount() - t0 < 60000) pump(100, NULL);
                ST(g_vc.done && g_vc.code == 0 && wcsstr(g_vo_cmd, L" clone \"") && wcsstr(g_vo_cmd, L"\"Snap VM copy\" --library "),
                   "clone through vslop.exe: %ls -> %ld %s", g_vo_cmd, g_vc.code, g_vc.msg);
                if (IsWindow(cd)) DestroyWindow(cd);
            }
            list_refresh(NULL);
            int c = find_vm("Snap VM copy");
            ST(c >= 0, "the copy is listed");
            if (c >= 0) {
                join_w(f, g_vms[c].dir, L"disk.img");
                ST(vo_disk_size(f) == sizeof(char[2 << 20]), "the copy's disk: %llu", vo_disk_size(f));
                HWND sdlg = GetDesktopWindow();
                disk_size_dialog_run(sdlg, f, 1);
                ST(vo_disk_size(f) == 1ULL << 30 && strstr(g_st_last_ask, "1024 MB"), "Size...: vslop -resize made it 1 GB: %s", g_st_last_ask);
                wchar_t fz[WPATH];   /* the source's disk.img: frozen under its snapshots */
                join_w(fz, g_vms[k].dir, L"disk.img");
                disk_size_dialog_run(sdlg, fz, 2);
                ST(vo_disk_size(fz) == sizeof(char[2 << 20]) && strstr(g_st_last_ask, "snapshot"), "Size... of a disk under a snapshot: refused: %s", g_st_last_ask);
                /* Save state of a VM running without a control pipe: refused, it runs on */
                int fs = -1;
                for (int q = 0; q < MAX_RUN; q++) if (!g_run[q].used) { fs = q; break; }
                if (fs >= 0) {
                    wchar_t pf[WPATH];
                    FILETIME c0, e0, k0, u0;
                    GetProcessTimes(GetCurrentProcess(), &c0, &e0, &k0, &u0);
                    char pl[64];
                    int pn = snprintf(pl, sizeof pl, "%lu %llu\n", (unsigned long)GetCurrentProcessId(),
                                      ((unsigned long long)c0.dwHighDateTime << 32) | c0.dwLowDateTime);
                    join_w(pf, g_vms[c].dir, L"running.pid");
                    write_file_w(pf, pl, (size_t)pn);
                    g_run[fs].used = 1;
                    g_run[fs].stopping = 0;
                    wcscpy(g_run[fs].dir, g_vms[c].dir);
                    ListView_SetItemState(g_list, -1, 0, LVIS_SELECTED);
                    ListView_SetItemState(g_list, lbl_row_of(c), LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
                    ST(selected() == c, "the copy selected");
                    do_savestate();
                    DWORD t0 = GetTickCount();
                    while (g_vo_saving && GetTickCount() - t0 < 30000) pump(100, NULL);
                    ST(!g_vo_saving && !g_run[fs].stopping && wcsstr(g_vo_cmd, L" stop \"") && wcsstr(g_vo_cmd, L" --save") &&
                       strstr(g_st_last_ask, "not saved"), "save state without a control pipe: refused: %ls -> %s", g_vo_cmd, g_st_last_ask);
                    DeleteFileW(pf);
                    g_run[fs].used = 0;
                    g_run[fs].dir[0] = 0;
                }
            }
            /* a linked clone: the tick box offered (the VM has snapshots),
             * vslop.exe clone --linked with the snapshot chosen */
            k = find_vm("Snap VM");
            memset(&g_vc, 0, sizeof g_vc);
            static VmItem copy2;
            if (k >= 0) copy2 = g_vms[k];
            g_vc.it = &copy2;
            HWND ld = k >= 0 ? CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_CLONE), mw, vo_clone_proc, 0) : NULL;
            ST(ld && IsWindowEnabled(GetDlgItem(ld, IDC_CL_LINKED)) && !IsWindowEnabled(GetDlgItem(ld, IDC_CL_SNAP)) &&
               SendDlgItemMessageW(ld, IDC_CL_SNAP, CB_GETCOUNT, 0, 0) > 0, "clone dialog: Linked clone offered for a VM with snapshots");
            if (ld) {
                set_text8(ld, IDC_CL_NAME, "Snap VM link");
                CheckDlgButton(ld, IDC_CL_LINKED, BST_CHECKED);
                SendMessageW(ld, WM_COMMAND, MAKEWPARAM(IDC_CL_LINKED, BN_CLICKED), 0);
                ST(IsWindowEnabled(GetDlgItem(ld, IDC_CL_SNAP)), "the snapshot list enabled by the tick");
                join_w(p, lib, L"dialog-clone-linked.bmp"); ST(save_bmp(ld, p), "linked clone dialog picture");
                SendMessageW(ld, WM_COMMAND, IDOK, 0);
                DWORD t0 = GetTickCount();
                while (!g_vc.done && GetTickCount() - t0 < 60000) pump(100, NULL);
                ST(g_vc.done && g_vc.code == 0 && wcsstr(g_vo_cmd, L"\"Snap VM link\" --linked ") && g_vc.snap[0],
                   "linked clone through vslop.exe: %ls -> %ld %s", g_vo_cmd, g_vc.code, g_vc.msg);
                if (IsWindow(ld)) DestroyWindow(ld);
                list_refresh(NULL);
                int c2 = find_vm("Snap VM link");
                ST(c2 >= 0, "the linked clone is listed");
                if (c2 >= 0) {   /* removed again: its record in Snap VM goes stale */
                    wchar_t sd[WPATH], pat[WPATH], f2[WPATH];
                    join_w(sd, g_vms[c2].dir, L"Snapshots");
                    join_w(pat, sd, L"*.vdi");
                    WIN32_FIND_DATAW fd;
                    HANDLE fh = FindFirstFileW(pat, &fd);
                    if (fh != INVALID_HANDLE_VALUE) {
                        do { join_w(f2, sd, fd.cFileName); DeleteFileW(f2); } while (FindNextFileW(fh, &fd));
                        FindClose(fh);
                    }
                    RemoveDirectoryW(sd);
                    join_w(f2, g_vms[c2].dir, L"snapshots.cfg"); DeleteFileW(f2);
                    join_w(f2, g_vms[c2].dir, L"vm.cfg"); DeleteFileW(f2);
                    ST(RemoveDirectoryW(g_vms[c2].dir), "the linked clone's folder removed");
                    list_refresh(NULL);
                }
            }
        } else if (!g_sn_vslop[0]) say("note: no --snap-vslop: clone, size and save state are not run");
    }
    /* 12a-2. Import > Appliance (0.7.0): a small .ova (a raw disk on SATA,
     * a bridged e1000 card) read by vslop.exe import --dry-run, the
     * dialog's summary and name, the import with its progress, the VM in
     * the list with its VDI; a .ova with a member outside it refused */
    char vn[MGR_NAME];
    ST(ova_dry_name("Would import \"A b\" into C:\\L\\A b:\n", vn, sizeof vn) && !strcmp(vn, "A b") &&
       !ova_dry_name("Would import \"A\nb\" into x", vn, sizeof vn) && !ova_dry_name("Importing \"A\" into x", vn, sizeof vn),
       "vslop import's first line read");
    ST(vo_percent("checking st.img: 40%") == 40 && vo_percent("checking: x") < 0, "an import's checking lines read");
    if (g_sn_vslop[0]) {
        static const char ovf[] =
            "<?xml version=\"1.0\"?>\n<Envelope xmlns=\"http://schemas.dmtf.org/ovf/envelope/1\" xmlns:ovf=\"http://schemas.dmtf.org/ovf/envelope/1\" "
            "xmlns:rasd=\"http://schemas.dmtf.org/wbem/wscim/1/cim-schema/2/CIM_ResourceAllocationSettingData\">\n"
            " <References><File ovf:id=\"file1\" ovf:href=\"st-disk1.img\"/></References>\n"
            " <DiskSection><Disk ovf:diskId=\"vmdisk1\" ovf:fileRef=\"file1\" ovf:capacity=\"2097152\" "
            "ovf:format=\"http://www.gnome.org/~markmc/qcow-image-format.html#raw\"/></DiskSection>\n"
            " <VirtualSystem ovf:id=\"Appliance VM\"><VirtualHardwareSection>\n"
            "  <Item><rasd:InstanceID>1</rasd:InstanceID><rasd:ResourceType>3</rasd:ResourceType><rasd:VirtualQuantity>2</rasd:VirtualQuantity></Item>\n"
            "  <Item><rasd:InstanceID>2</rasd:InstanceID><rasd:ResourceType>4</rasd:ResourceType><rasd:AllocationUnits>MegaBytes</rasd:AllocationUnits>"
            "<rasd:VirtualQuantity>512</rasd:VirtualQuantity></Item>\n"
            "  <Item><rasd:InstanceID>3</rasd:InstanceID><rasd:ResourceType>20</rasd:ResourceType><rasd:ResourceSubType>AHCI</rasd:ResourceSubType></Item>\n"
            "  <Item><rasd:HostResource>/disk/vmdisk1</rasd:HostResource><rasd:InstanceID>4</rasd:InstanceID><rasd:Parent>3</rasd:Parent>"
            "<rasd:ResourceType>17</rasd:ResourceType></Item>\n"
            "  <Item><rasd:InstanceID>5</rasd:InstanceID><rasd:ResourceType>10</rasd:ResourceType><rasd:ResourceSubType>E1000</rasd:ResourceSubType>"
            "<rasd:Connection>bridged</rasd:Connection></Item>\n"
            " </VirtualHardwareSection></VirtualSystem>\n</Envelope>\n";
        size_t dn = 2u << 20, at = 0;
        uint8_t *disk = (uint8_t *)calloc(1, dn), *tar = (uint8_t *)calloc(1, dn + 16384);
        wchar_t ova[WPATH], bad[WPATH], f[WPATH];
        char ova8[WPATH], out[8192];
        if (disk && tar) {
            for (int i = 0; i < 512; i++) disk[i] = (uint8_t)(i * 7 + 1);
            memcpy(disk + (1u << 20), "vslop appliance", 15);
            st_tar_add(tar, &at, "st.ovf", ovf, sizeof ovf - 1);
            st_tar_add(tar, &at, "st-disk1.img", disk, dn);
            at += 1024;   /* the two zero blocks that end a tar */
            join_w(ova, lib, L"st.ova");
            write_file_w(ova, (const char *)tar, at);
            w2u(ova, ova8, sizeof ova8);
            memset(&g_oi, 0, sizeof g_oi);
            snprintf(g_oi.file8, sizeof g_oi.file8, "%s", ova8);
            long code = ova_dry_run(mw, out, sizeof out);
            ST(code == 0 && ova_dry_name(out, g_oi.name, sizeof g_oi.name) && !strcmp(g_oi.name, "Appliance VM") &&
               strstr(out, "st-disk1.img -> st-disk1.vdi") && strstr(out, "512 MB") && strstr(out, "\"bridged\"") && strstr(out, "no manifest"),
               "vslop import --dry-run through vslop.exe: %ls -> %ld:\n%s", g_vo_cmd, code, out);
            snprintf(g_oi.summary, sizeof g_oi.summary, "%s", out);
            HWND od = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_OVA), mw, ova_proc, 0);
            ST(od != NULL, "appliance dialog");
            if (od) {
                static char n[200], sm[16384];
                get_text8(od, IDC_OVA_NAME, n, sizeof n);
                get_text8(od, IDC_OVA_SUMMARY, sm, sizeof sm);
                ST(!strcmp(n, "Appliance VM") && strstr(sm, "Would import"), "the appliance dialog: name %s, summary %s", n, sm);
                join_w(p, lib, L"dialog-appliance.bmp"); ST(save_bmp(od, p), "appliance dialog picture");
                SendMessageW(od, WM_COMMAND, IDOK, 0);
                DWORD t0 = GetTickCount();
                while (!g_oi.done && GetTickCount() - t0 < 60000) pump(100, NULL);
                ST(g_oi.done && g_oi.code == 0 && wcsstr(g_vo_cmd, L" import ") && wcsstr(g_vo_cmd, L" --name \"Appliance VM\" --library "),
                   "the import through vslop.exe: %ls -> %ld %s", g_vo_cmd, g_oi.code, g_oi.msg);
                if (IsWindow(od)) DestroyWindow(od);
            }
            list_refresh(NULL);
            int a = find_vm("Appliance VM");
            ST(a >= 0, "the imported VM is listed");
            if (a >= 0) {
                size_t cn;
                join_w(f, g_vms[a].dir, L"vm.cfg");
                char *cfg = read_file_w(f, 1 << 16, &cn);
                ST(cfg && strstr(cfg, "\nhda = st-disk1.vdi\n") && strstr(cfg, "\nm = 512\n") && strstr(cfg, "\nsmp = 2\n") && strstr(cfg, "\nhd-bus = ahci\n"),
                   "the imported vm.cfg (relative disk, the appliance's memory and CPUs):\n%s", cfg ? cfg : "");
                free(cfg);
                join_w(f, g_vms[a].dir, L"st-disk1.vdi");
                size_t vn2;
                char *v = read_file_w(f, 4u << 20, &vn2);
                ST(v && vn2 > 0x180 && (uint8_t)v[0x40] == 0x7F && (uint8_t)v[0x41] == 0x10 && vo_disk_size(f) == dn,
                   "the disk converted into a VDI of 2 MB: %llu", vo_disk_size(f));
                free(v);
                ST(vm_delete(a, 1, err, sizeof err), "delete the imported VM: %s", err);
                list_refresh(NULL);
            }
            /* a member with a folder in its name: refused, nothing made */
            at = 0;
            st_tar_add(tar, &at, "st.ovf", ovf, sizeof ovf - 1);
            st_tar_add(tar, &at, "../st-disk1.img", disk, 512);
            at += 1024;
            join_w(bad, lib, L"bad.ova");
            write_file_w(bad, (const char *)tar, at);
            w2u(bad, g_oi.file8, sizeof g_oi.file8);
            code = ova_dry_run(mw, out, sizeof out);
            ST(code != 0 && strstr(out, "refused"), "a .ova with a member outside it refused: %ld %s", code, out);
            DeleteFileW(ova);
            DeleteFileW(bad);
        }
        free(disk);
        free(tar);
    }
    /* 12a-3. Export as appliance (0.7.0): a VM with a 2 MB raw disk; vslop.exe
     * export --dry-run's summary (conversion commands, what does not
     * travel) in the dialog, the export with its progress, the .ova's first
     * member; an existing file replaced only with --force */
    ST(vo_percent("exporting e-disk1.vmdk: 1 MB of 2 MB (50%)") == 50 && vo_percent("exporting e.ova") < 0, "an export's progress lines read");
    if (g_sn_vslop[0]) {
        wchar_t xd[WPATH], f[WPATH], xo[WPATH];
        char xd8[WPATH], xo8[WPATH], out[8192];
        join_w(xd, lib, L"Exp VM");
        CreateDirectoryW(xd, NULL);
        static const char xcfg[] = "format = 2\nname = Exp VM\nm = 64\nhda = e.img\nhd-bus = ahci\ntpm = tpm.bin\n";
        join_w(f, xd, L"vm.cfg");
        write_file_w(f, xcfg, sizeof xcfg - 1);
        char *disk = (char *)calloc(1, 2u << 20);
        if (disk) {
            memcpy(disk + 4096, "vslop export", 12);
            join_w(f, xd, L"e.img");
            write_file_w(f, disk, 2u << 20);
            free(disk);
        }
        join_w(xo, lib, L"exp.ova");
        w2u(xd, xd8, sizeof xd8);
        w2u(xo, xo8, sizeof xo8);
        memset(&g_ox, 0, sizeof g_ox);
        snprintf(g_ox.dir8, sizeof g_ox.dir8, "%s", xd8);
        snprintf(g_ox.file8, sizeof g_ox.file8, "%s", xo8);
        long code = ovx_dry_run(mw, out, sizeof out);
        ST(code == 0 && strstr(out, "Would export \"Exp VM\"") && strstr(out, "qemu-img convert") && strstr(out, "VBoxManage convertfromraw") &&
           strstr(out, "BitLocker") && strstr(out, "do not travel") && GetFileAttributesW(xo) == INVALID_FILE_ATTRIBUTES,
           "vslop export --dry-run through vslop.exe: %ls -> %ld:\n%s", g_vo_cmd, code, out);
        snprintf(g_ox.summary, sizeof g_ox.summary, "%s", out);
        HWND xw = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_OVX), mw, ovx_proc, 0);
        ST(xw != NULL, "export dialog");
        if (xw) {
            static char sm[16384];
            get_text8(xw, IDC_OVX_SUMMARY, sm, sizeof sm);
            ST(strstr(sm, "Would export") && strstr(sm, "\r\n"), "the export dialog's summary: %s", sm);
            join_w(p, lib, L"dialog-export.bmp"); ST(save_bmp(xw, p), "export dialog picture");
            SendMessageW(xw, WM_COMMAND, IDOK, 0);
            DWORD t0 = GetTickCount();
            while (!g_ox.done && GetTickCount() - t0 < 60000) pump(100, NULL);
            ST(g_ox.done && g_ox.code == 0 && wcsstr(g_vo_cmd, L" export ") && !wcsstr(g_vo_cmd, L"--force"),
               "the export through vslop.exe: %ls -> %ld %s", g_vo_cmd, g_ox.code, g_ox.msg);
            if (IsWindow(xw)) DestroyWindow(xw);
        }
        size_t on;
        char *ova = read_file_w(xo, 4u << 20, &on);
        ST(ova && on > 1536 && on % 512 == 0 && !strcmp(ova, "exp.ovf") && !memcmp(ova + 257, "ustar", 5), "the .ova written (%zu bytes)", on);
        free(ova);
        /* the file there: refused without --force, replaced with it */
        memset(&g_ox, 0, sizeof g_ox);
        snprintf(g_ox.dir8, sizeof g_ox.dir8, "%s", xd8);
        snprintf(g_ox.file8, sizeof g_ox.file8, "%s", xo8);
        char lib8[WPATH], err2[600];
        const char *xa[8];
        int xn = ovx_args(xa, 0, lib8, sizeof lib8);
        VoJob *j = (VoJob *)calloc(1, sizeof *j);
        if (j) {
            j->to = mw;
            if (vo_spawn(j, xa, xn, err2, sizeof err2)) {
                char b[4096];
                DWORD got, k = 0;
                while (k + 1 < sizeof b && ReadFile(j->rd, b + k, (DWORD)(sizeof b - 1 - k), &got, NULL) && got) k += got;
                b[k] = 0;
                CloseHandle(j->rd);
                WaitForSingleObject(j->proc, 30000);
                DWORD ec = 0;
                GetExitCodeProcess(j->proc, &ec);
                CloseHandle(j->proc);
                ST(ec != 0 && strstr(b, "--force replaces it"), "an existing appliance kept without --force: %lu %s", ec, b);
            } else ST(0, "vslop export: %s", err2);
            free(j);
        }
        g_ox.force = 1;
        xn = ovx_args(xa, 0, lib8, sizeof lib8);
        ST(xn >= 5 && !strcmp(xa[4], "--force"), "--force passed when Save As replaced the file");
        DeleteFileW(xo);
        join_w(f, xd, L"e.img"); DeleteFileW(f);
        join_w(f, xd, L"vm.cfg"); DeleteFileW(f);
        RemoveDirectoryW(xd);
        list_refresh(NULL);
    }
    /* 12b. the Captures window: a VM's capture folder with two pictures,
     * a recording, hostile and unlisted entries; thumbnails, sorting,
     * Rename (good, taken, a path) and Delete to the Recycle Bin */
    {
        wchar_t cdir[WPATH], sdir[WPATH], f[WPATH];
        join_w(cdir, lib, L"Capt VM");
        CreateDirectoryW(cdir, NULL);
        static const char ccfg[] = "format = 2\nname = Capt VM\nfda = boot.img\n";
        join_w(f, cdir, L"vm.cfg"); write_file_w(f, ccfg, sizeof ccfg - 1);
        join_w(sdir, cdir, L"screenshots");
        CreateDirectoryW(sdir, NULL);
        static const char red[] = "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52\x00\x00\x00\x08\x00\x00\x00\x06\x08\x02\x00\x00\x00\x71\x67\x48\xac\x00\x00\x00\x11\x49\x44\x41\x54\x78\xda\x63\xb8\xa3\xa1\x81\x15\x31\x0c\xa4\x04\x00\x9e\x06\x38\x41\xe8\x1b\x53\xbd\x00\x00\x00\x00\x49\x45\x4e\x44\xae\x42\x60\x82";
        static const char blue[] = "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52\x00\x00\x00\x06\x00\x00\x00\x08\x08\x02\x00\x00\x00\x55\xa4\x19\x6f\x00\x00\x00\x11\x49\x44\x41\x54\x78\xda\x63\xd0\x08\xb8\x83\x86\x18\x06\x83\x10\x00\xcc\xe6\x3f\xc1\x07\xd3\x23\x64\x00\x00\x00\x00\x49\x45\x4e\x44\xae\x42\x60\x82";
        static const char huge[] = "\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52\x00\x00\x4e\x20\x00\x00\x4e\x20\x08\x02\x00\x00\x00\x6c\x12\xd1\x6e\x00\x00\x00\x08\x49\x44\x41\x54\x78\xda\x03\x00\x00\x00\x00\x01\x6f\xdd\xc9\x91\x00\x00\x00\x00\x49\x45\x4e\x44\xae\x42\x60\x82";
        static const struct { const wchar_t *name; const char *data; size_t n; int age; } cf[] = {
            { L"vslop-20261219-101500.png", red, sizeof red - 1, 3 }, { L"vslop-20261219-101600.png", blue, sizeof blue - 1, 1 },
            { L"rec.mp4", "not a video", 11, 2 }, { L"broken.png", "\x89PNG garbage", 12, 4 }, { L"huge.png", huge, sizeof huge - 1, 5 },
            { L"notes.txt", "x", 1, 0 }, { L"x\x202Egnp.exe.png", "x", 1, 0 },
        };
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        for (size_t q = 0; q < sizeof cf / sizeof cf[0]; q++) {
            join_w(f, sdir, cf[q].name);
            HANDLE h = CreateFileW(f, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            DWORD put = 0;
            if (h == INVALID_HANDLE_VALUE) continue;
            WriteFile(h, cf[q].data, (DWORD)cf[q].n, &put, NULL);
            ULARGE_INTEGER t = { { now.dwLowDateTime, now.dwHighDateTime } };
            t.QuadPart -= (ULONGLONG)cf[q].age * 600000000ull;   /* minutes ago */
            FILETIME ft = { t.LowPart, t.HighPart };
            SetFileTime(h, NULL, NULL, &ft);
            CloseHandle(h);
        }
        join_w(f, sdir, L"folder.png"); CreateDirectoryW(f, NULL);
        wchar_t lnk[WPATH];
        join_w(lnk, sdir, L"link.png");
        join_w(f, sdir, L"vslop-20261219-101500.png");
        typedef BOOLEAN (WINAPI *MkLink)(LPCWSTR, LPCWSTR, DWORD);
        MkLink mk = (MkLink)(void (*)(void))GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CreateSymbolicLinkW");
        DWORD la = mk && mk(lnk, f, 0x2 /* SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE */) ? GetFileAttributesW(lnk) : INVALID_FILE_ATTRIBUTES;
        int linked = la != INVALID_FILE_ATTRIBUTES && (la & FILE_ATTRIBUTE_REPARSE_POINT);
        list_refresh(NULL);
        int k = find_vm("Capt VM");
        ST(k >= 0, "the captures test VM is listed");
        HWND cd = k >= 0 ? CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_CAPTS), mw, capt_proc, (LPARAM)&g_vms[k]) : NULL;
        ST(cd != NULL, "captures window");
        if (cd) {
            SetWindowPos(cd, NULL, 0, 0, 820, 520, SWP_NOZORDER | SWP_NOMOVE);
            HWND lv = GetDlgItem(cd, IDC_CA_LIST);
            ST(g_cw.n == 5 && ListView_GetItemCount(lv) == 5, "five captures listed (not .txt, a folder, a direction override, a link): %d", g_cw.n);
            ST(g_cw.n == 5 && !strcmp(g_cw.f[0].name, "vslop-20261219-101600.png") && !strcmp(g_cw.f[1].name, "rec.mp4") &&
               !strcmp(g_cw.f[4].name, "huge.png"), "newest first: %s, %s ... %s", g_cw.n ? g_cw.f[0].name : "", g_cw.n > 1 ? g_cw.f[1].name : "", g_cw.n > 4 ? g_cw.f[4].name : "");
            if (linked) for (int q = 0; q < g_cw.n; q++) ST(strcmp(g_cw.f[q].name, "link.png"), "a symbolic link is not listed");
            else say("note: no symbolic link could be made here: the link check is not run");
            for (int q = 0; q < g_cw.n; q++) capt_image(q);
            int good = 0, generic = 0;
            for (int q = 0; q < g_cw.n; q++) {
                if (g_cw.f[q].thumb >= 0) good++;
                if (!strcmp(g_cw.f[q].name, "broken.png") || !strcmp(g_cw.f[q].name, "huge.png")) generic += g_cw.f[q].thumb == -2;
            }
            ST(good == 2 && generic == 2 && ImageList_GetImageCount(g_cw.il) == 4, "two thumbnails made, the broken and the oversized picture get the icon: %d %d %d",
               good, generic, ImageList_GetImageCount(g_cw.il));
            ListView_SetItemState(lv, 0, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            capt_update(cd);
            ST(IsWindowEnabled(GetDlgItem(cd, IDC_CA_OPEN)) && IsWindowEnabled(GetDlgItem(cd, IDC_CA_RENAME)) && IsWindowEnabled(GetDlgItem(cd, IDC_CA_DELETE)),
               "a file selected: Open, Rename and Delete on");
            char st[600];
            get_text8(cd, IDC_CA_STATUS, st, sizeof st);
            ST(strstr(st, "5 files in") && strstr(st, "screenshots"), "status: %s", st);
            join_w(p, lib, L"captures.bmp"); ST(save_bmp(cd, p), "captures window picture");
            capt_open_file(cd);
            ST(!capt_rename_to(cd, 0, "..\\outside") && strstr(g_st_last_ask, "cannot contain"), "rename to a path refused: %s", g_st_last_ask);
            ST(!capt_rename_to(cd, 0, "vslop-20261219-101500") && strstr(g_st_last_ask, "already"), "rename onto another file refused: %s", g_st_last_ask);
            join_w(f, sdir, L"vslop-20261219-101500.png");
            ST(file_exists_w(f), "the other file is still there");
            ST(capt_rename_to(cd, 0, "Desktop") && capt_sel(cd) >= 0 && !strcmp(g_cw.f[capt_sel(cd)].name, "Desktop.png"), "renamed, still selected: %s", g_st_last_ask);
            join_w(f, sdir, L"Desktop.png");
            wchar_t f2[WPATH];
            join_w(f2, sdir, L"vslop-20261219-101600.png");
            ST(file_exists_w(f) && !file_exists_w(f2), "the file has its new name on disk");
            int r = -1;
            for (int q = 0; q < g_cw.n; q++) if (!strcmp(g_cw.f[q].name, "rec.mp4")) r = q;
            ST(r >= 0 && capt_delete(cd, r) && g_cw.n == 4, "the recording deleted: %d left (%s)", g_cw.n, g_st_last_ask);
            join_w(f, sdir, L"rec.mp4");
            ST(!file_exists_w(f), "rec.mp4 is gone from the folder");
            DestroyWindow(cd);
        }
        char tn[CAPT_NAME_MAX + 1] = "vslop-20261219-101500.png";
        HWND rd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_CAPTREN), mw, capt_ren_proc, (LPARAM)tn);
        ST(rd != NULL, "rename dialog");
        if (rd) { join_w(p, lib, L"dialog-capture-rename.bmp"); ST(save_bmp(rd, p), "rename dialog picture"); DestroyWindow(rd); }
    }
    /* 13. AUD-07: a VM folder that came into the library with the
     * library's (inherited) access list is made private by the scan, once,
     * and a start is refused when that cannot be done. Wine 6 keeps no
     * access lists: there the scan's record is checked, the list only on
     * Windows (CI's windows-native job). */
    {
        int wine = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != NULL;
        wchar_t sdir[WPATH], f[WPATH];
        join_w(sdir, lib, L"Shared VM");
        CreateDirectoryW(sdir, NULL);   /* inherits the library folder's list */
        static const char scfg[] = "format = 2\nname = Shared VM\nfda = boot.img\n";
        join_w(f, sdir, L"vm.cfg"); write_file_w(f, scfg, sizeof scfg - 1);
        join_w(f, sdir, L"boot.img"); write_file_w(f, "x", 1);
        ST(acl_first_look(sdir, 0), "a new folder has not been looked at");
        if (!wine) ST(!wacl_is_protected(sdir), "the new folder inherits the library's access list");
        list_refresh(NULL);
        ST(!acl_first_look(sdir, 0), "the scan made the new folder private (recorded once)");
        if (!wine) ST(wacl_is_protected(sdir), "the scan cut the folder's list from the library's");
        int k = find_vm("Shared VM");
        ST(k >= 0, "the shared VM is listed");
        if (!wine) {   /* review R1: already "protected", but Users may read the folder and a file in it */
            static const struct { const wchar_t *name, *sddl; } g[] = {
                { NULL, L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;OW)(A;OICI;FRFX;;;BU)" }, { L"vm.cfg", L"D:(A;;FR;;;BU)" } };
            for (int i = 0; i < 2; i++) {
                if (g[i].name) join_w(f, sdir, g[i].name); else wcscpy(f, sdir);
                DWORD ge = st_set_list(f, g[i].sddl);
                ST(!ge, "let Users read %ls (%lu)", f, ge);
                ST(!wacl_is_private(f, NULL), "%ls is not private then", f);
            }
            /* the folder is a service's too: its files go on inheriting that */
            wchar_t sub[WPATH], sf[WPATH], moved[WPATH], old[WPATH];
            PSECURITY_DESCRIPTOR x = NULL;
            DWORD se = st_set_list(sdir, L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;OW)(A;OICI;FRFX;;;BU)(A;OICI;0x1301bf;;;" ACL_SVC L")");
            ST(!se, "a service's grant on the folder (%lu)", se);
            /* a snapshot folder with a grant of its own, and a file moved in with its old folder's list */
            join_w(sub, sdir, L"Snapshots"); CreateDirectoryW(sub, NULL);
            join_w(sf, sub, L"1.sav"); write_file_w(sf, "x", 1);
            se = st_set_list(sf, L"D:(A;;FR;;;BU)");
            ST(!se, "let Users read a snapshot (%lu)", se);
            /* the same by a program of the old kind (the list only, no word about inheriting): Windows takes
             * such a file for cut from its folder when the folder's list changes; it has to be private too */
            join_w(old, sub, L"old.sav"); write_file_w(old, "x", 1);
            ST(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;FR;;;BU)", SDDL_REVISION_1, &x, NULL) &&
               SetFileSecurityW(old, DACL_SECURITY_INFORMATION, x), "let Users read a snapshot, the old way (%lu)", GetLastError());
            if (x) LocalFree(x);
            join_w(moved, sdir, L"moved.img"); write_file_w(moved, "x", 1);
            x = NULL;
            ST(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:AI(A;ID;FA;;;SY)(A;ID;FA;;;BA)(A;ID;FR;;;BU)", SDDL_REVISION_1, &x, NULL) &&
               SetFileSecurityW(moved, DACL_SECURITY_INFORMATION, x), "a file with another folder's list (%lu)", GetLastError());
            if (x) LocalFree(x);
            char why[600], w2[260];
            ST(wacl_vm_dir_secure(sdir, 0, why, sizeof why), "made private before the start: %s", why);
            ST(wacl_is_private(sdir, NULL), "the folder is private again");
            const wchar_t *all[] = { f, sf, moved, old };
            for (int i = 0; i < 4; i++) {
                PACL d = NULL;
                PSID o = NULL;
                PSECURITY_DESCRIPTOR y = NULL;
                wchar_t *t = NULL;
                ST(!GetNamedSecurityInfoW(all[i], SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &o, NULL, &d, NULL, &y) &&
                   wacl_list_private(d, o, NULL), "%ls is private", all[i]);
                ST(y && ConvertSecurityDescriptorToStringSecurityDescriptorW(y, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &t, NULL) &&
                   (all[i] == old || wcsstr(t, ACL_SVC)) && !wcsstr(t, L";;;BU)"), "%ls: the service still has it, Users do not: %ls", all[i], t ? t : L"-");
                if (t) LocalFree(t);
                if (y) LocalFree(y);
            }
            ST(!wacl_dir_files_private(sdir, 3, w2, sizeof w2), "looked at again: nothing to do (%s)", w2);
            /* a file another user owns stops the start (only an administrator can make one: CI) */
            {
                HANDLE tok = NULL;
                TOKEN_PRIVILEGES tp = { 1, { { { 0, 0 }, SE_PRIVILEGE_ENABLED } } };
                BYTE gs[SECURITY_MAX_SID_SIZE];
                wchar_t dom[256];
                DWORD gl = sizeof gs, dl = 256;
                SID_NAME_USE use;
                int can = OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok) &&
                          LookupPrivilegeValueW(NULL, L"SeRestorePrivilege", &tp.Privileges[0].Luid) &&
                          AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL) && GetLastError() == ERROR_SUCCESS &&
                          LookupAccountNameW(NULL, L"Guest", gs, &gl, dom, &dl, &use) && use == SidTypeUser;
                if (can) {
                    DWORD oe = SetNamedSecurityInfoW(moved, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, gs, NULL, NULL, NULL);
                    ST(!oe, "give moved.img to Guest (%lu)", oe);
                    why[0] = 0;
                    ST(!wacl_vm_dir_secure(sdir, 0, why, sizeof why) && strstr(why, "moved.img") && strstr(why, "belongs to another user"),
                       "a file of another user's: %s", why);
                    ST(!wacl_same_owner(moved, sdir) && wacl_same_owner(f, f), "its owner is not the folder's");
                    {   /* the HCS engine's look at a state file (wacl_state_owner()) */
                        char *gsid = NULL;
                        ST(wacl_state_owner(moved, sdir, NULL, w2, sizeof w2) == ERROR_INVALID_OWNER && w2[0], "a state file of Guest's: %s", w2);
                        ST(wacl_state_owner(moved, moved, NULL, w2, sizeof w2) == 0, "... in Guest's own folder is fine");
                        ST(ConvertSidToStringSidA(gs, &gsid) && wacl_state_owner(moved, sdir, gsid, w2, sizeof w2) == 0, "... and with -attach-owner Guest");
                        if (gsid) LocalFree(gsid);
                        PSID gone = NULL;   /* an account nobody knows: not for a state file, unless the folder is theirs too */
                        ST(ConvertStringSidToSidA("S-1-5-21-11-22-33-1001", &gone) && wacl_sid_other_user(gone, w2, sizeof w2) == 2 &&
                           strstr(w2, "S-1-5-21-11"), "an unknown account: %s", w2);
                        ST(wacl_sid_other_user(NULL, w2, sizeof w2) == 1, "no owner at all is not fine");
                        oe = SetNamedSecurityInfoW(moved, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, gone, NULL, NULL, NULL);
                        ST(!oe && wacl_state_owner(moved, sdir, NULL, w2, sizeof w2) == ERROR_INVALID_OWNER, "an unknown account's state file (%lu): %s", oe, w2);
                        ST(wacl_state_owner(moved, moved, NULL, w2, sizeof w2) == 0, "... in its own folder");
                        if (gone) LocalFree(gone);
                        ST(wacl_state_owner(f, sdir, "S-1-1-0", w2, sizeof w2) == 0, "this user's own is fine");
                    }
                    DeleteFileW(moved);
                    ST(wacl_vm_dir_secure(sdir, 0, why, sizeof why), "without it: %s", why);
                    /* a link: this user's own is fine, one another user made is refused (rc1 review) */
                    wchar_t ln[WPATH], hid[WPATH], hst[WPATH];
                    join_w(ln, sdir, L"link.cfg"); join_w(hid, sdir, L"hidden.img"); join_w(hst, sdir, L"hidden.vmgs");
                    if (CreateSymbolicLinkW(ln, f, 0)) {
                        ST(wacl_vm_dir_secure(sdir, 0, why, sizeof why), "a link of this user's: %s", why);
                        HANDLE lh = CreateFileW(ln, WRITE_OWNER, 7, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
                        oe = lh == INVALID_HANDLE_VALUE ? GetLastError() : SetSecurityInfo(lh, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, gs, NULL, NULL, NULL);
                        if (lh != INVALID_HANDLE_VALUE) CloseHandle(lh);
                        ST(!oe, "give the link to Guest (%lu)", oe);
                        why[0] = 0;
                        ST(!wacl_vm_dir_secure(sdir, 0, why, sizeof why) && strstr(why, "link.cfg") && strstr(why, "belongs to another user"),
                           "another user's link: %s", why);
                        ST(DeleteFileW(ln) && file_exists_w(f), "the link goes, its target stays");
                    } else printf("selftest: another user's link: skipped (no link could be made: %lu)\n", GetLastError());
                    /* another user's file whose list and contents are hidden: refused; only HCS's state files may be so */
                    write_file_w(hid, "x", 1);
                    oe = SetNamedSecurityInfoW(hid, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, gs, NULL, NULL, NULL);
                    if (!oe) oe = st_set_list(hid, L"D:P(D;;FA;;;WD)");
                    ST(!oe, "hide a file of Guest's (%lu)", oe);
                    write_file_w(hst, "x", 1);
                    oe = SetNamedSecurityInfoW(hst, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, gs, NULL, NULL, NULL);
                    if (!oe) oe = st_set_list(hst, L"D:P(D;;FA;;;WD)");
                    ST(!oe, "hide a .vmgs of Guest's (%lu)", oe);
                    tp.Privileges[0].Attributes = 0;   /* the privilege would open it */
                    AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL);
                    why[0] = 0;
                    ST(!wacl_vm_dir_secure(sdir, 0, why, sizeof why) && strstr(why, "hidden.img"), "a hidden file: %s", why);
                    ST(wacl_state_owner(hst, sdir, NULL, w2, sizeof w2) == ERROR_ACCESS_DENIED, "whose a hidden .vmgs is cannot be read: an error, not fine");
                    ST(DeleteFileW(hid), "delete the hidden file (%lu)", GetLastError());
                    ST(wacl_vm_dir_secure(sdir, 0, why, sizeof why), "a hidden .vmgs is the HCS engine's to look at: %s", why);
                    DeleteFileW(hst);
                } else printf("selftest: a file of another user's: skipped (no administrator, or no Guest account)\n");
                if (tok) {
                    tp.Privileges[0].Attributes = 0;
                    AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL);
                    CloseHandle(tok);
                }
            }
        }
        g_st_acl_err = ERROR_ACCESS_DENIED;
        ST(k >= 0 && !vm_start(k, err, sizeof err) && strstr(err, "cannot be made private"), "no start when the folder cannot be made private: %s", err);
        g_st_acl_err = 0;
        ST(k >= 0 && run_find(g_vms[k].dir) < 0, "nothing started");
        char who[256];
        ST(!wacl_owner_other_user(sdir, who, sizeof who), "the folder is this user's: %s", who);
        {   /* both on every machine: no account, and a folder that cannot be looked at */
            PSID gone = NULL;
            char why[600];
            wchar_t no[WPATH];
            ST(ConvertStringSidToSidA("S-1-5-21-11-22-33-1001", &gone) && wacl_sid_other_user(gone, who, sizeof who) != 0 &&
               wacl_sid_other_user(NULL, who, sizeof who) == 1, "an unknown or missing owner is not this user");
            if (gone) LocalFree(gone);
            ST(wacl_group_type(SidTypeAlias) && wacl_group_type(SidTypeGroup) && wacl_group_type(SidTypeWellKnownGroup) &&
               !wacl_group_type(SidTypeUser) && !wacl_group_type(SidTypeDeletedAccount) && !wacl_group_type(SidTypeUnknown) &&
               !wacl_group_type(SidTypeInvalid), "only a group as the owner is nobody's account");
            ST(wacl_dir_verdict(0, 0, 0) == ERROR_ACCESS_DENIED, "made private, but someone still has access: refused");
            ST(!wacl_dir_verdict(0, 2, 0) && !wacl_dir_verdict(0, 1, 0) && !wacl_dir_verdict(ERROR_ACCESS_DENIED, 2, 0), "private after all: fine");
            ST(wacl_dir_verdict(ERROR_ACCESS_DENIED, 1, 0) == ERROR_ACCESS_DENIED && wacl_dir_verdict(ERROR_ACCESS_DENIED, 0, 1) == ERROR_ACCESS_DENIED,
               "could not be made private: refused");
            join_w(no, sdir, L"not there");
            ST(!wacl_vm_dir_secure(no, 0, why, sizeof why), "a folder that cannot be looked at is refused");
        }
    }
    /* 14. AUD-16: the TCP control port (VMs an older manager started)
     * gets the token only when the VM's own process listens there, and
     * vslop's exact greeting is wanted back */
    {
        WSADATA wd;
        WSAStartup(MAKEWORD(2, 2), &wd);
        for (int round = 0; round < 3; round++) {
            static StCtl c;
            memset(&c, 0, sizeof c);
            c.greet = round == 2 ? "OK" : CTL_GREETING;
            c.l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            struct sockaddr_in a;
            memset(&a, 0, sizeof a);
            a.sin_family = AF_INET;
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            int al = sizeof a;
            ST(c.l != INVALID_SOCKET && !bind(c.l, (struct sockaddr *)&a, sizeof a) && !listen(c.l, 1) && !getsockname(c.l, (struct sockaddr *)&a, &al),
               "a stand-in control port");
            int port = ntohs(a.sin_port);
            DWORD me = GetCurrentProcessId();
            HANDLE th = CreateThread(NULL, 0, st_ctl_srv, &c, 0, NULL);
            char e2[300] = "";
            if (round == 0 && !tcp_port_owned_by(port, me) && GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version")) {
                /* Some Wine versions (CI's Wine 9) list no owner pid in the TCP
                 * table: the manager then refuses every port, which is the
                 * safe side. The owner checks run natively (windows-native). */
                ST(!ctl_tcp_cmd(port, "0123456789abcdef", me, "reset", e2, sizeof e2), "without owner pids every port is refused: %s", e2);
                printf("selftest: note: this Wine lists no TCP owner pids; the control-port owner checks run on Windows only\n");
                closesocket(c.l);
                if (th) { WaitForSingleObject(th, 10000); CloseHandle(th); }
                ST(!strstr(c.got, "0123456789abcdef"), "no token sent when the owner is unknown: [%s]", c.got);
                break;
            }
            if (round == 0) {
                ST(tcp_port_owned_by(port, me) && !tcp_port_owned_by(port, me + 4), "the port's listener is this process");
                ST(!ctl_tcp_cmd(port, "0123456789abcdef", me + 4, "reset", e2, sizeof e2) && strstr(e2, "not the VM's"), "another process's port refused: %s", e2);
            } else if (round == 1) {
                ST(ctl_tcp_cmd(port, "0123456789abcdef", me, "reset", e2, sizeof e2), "the VM's own port: %s", e2);
            } else {
                ST(!ctl_tcp_cmd(port, "0123456789abcdef", me, "reset", e2, sizeof e2) && strstr(e2, "refused the token"), "a short \"OK\" is not vslop's greeting: %s", e2);
            }
            closesocket(c.l);   /* ends a wait in accept() */
            if (th) { WaitForSingleObject(th, 10000); CloseHandle(th); }
            if (round == 0) ST(!strstr(c.got, "0123456789abcdef"), "no token sent to another process: [%s]", c.got);
            if (round == 1) ST(!strcmp(c.got, "0123456789abcdef\nreset\nquit\n"), "token, command, quit: [%s]", c.got);
            if (round == 2) ST(!strstr(c.got, "reset"), "no command after a wrong greeting: [%s]", c.got);
        }
    }
    list_refresh(dir1);
    SetWindowPos(mw, NULL, 0, 0, 1060, 600, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE);
    layout_main();
    join_w(p, lib, L"window-details.bmp");
    ST(save_bmp(mw, p), "main window picture with the details");
    NewVm nv2;
    HWND nd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NEW), mw, new_proc, (LPARAM)&nv2);
    if (nd) { join_w(p, lib, L"new.bmp"); ST(save_bmp(nd, p), "new VM picture"); DestroyWindow(nd); }
    /* Bundled UEFI firmware: the
     * split OVMF_CODE.fd + OVMF_VARS.fd pair is discovered next to the manager
     * (--selftest: in g_st_fw_dir under the scratch library) and used by New
     * VM only - never saved into the settings, so Settings and the VirtualBox
     * import keep the legacy field. vm.cfg names bios + the private store
     * (bios-vars = OVMF_VARS.fd in the VM's folder) + bios-vars-from, and
     * vslop creates the store at first start (dev_fw.c's safe write, only
     * when missing). Secure Boot needs the pair's actual firmware in the
     * field plus OVMF_VARS_4M.ms.fd, else refused. An incomplete pair or a
     * saved preference falls back to legacy OVMF.fd. A real second-write
     * failure in vm_save (manager.cfg) leaves no discoverable half-VM. */
    {
        MgrSettings keep_set = g_set;
        int keep_saved = g_ovmf_saved;
        wchar_t fwd[WPATH], fw[WPATH], f[WPATH], dirout[WPATH], cfgw[WPATH];
        char e8[1200], w8[MGR_PATH];
        size_t cn = 0;
        char *cfg;
        join_w(fwd, lib, L"fw");
        CreateDirectoryW(fwd, NULL);
        wcscpy(g_st_fw_dir, fwd);
        join_w(fw, fwd, L"OVMF_CODE.fd");       write_file_w(fw, "CODE4M", 6);
        join_w(fw, fwd, L"OVMF_VARS.fd");       write_file_w(fw, "VARSTPL", 7);
        join_w(fw, fwd, L"OVMF_VARS_4M.ms.fd"); write_file_w(fw, "MSVARS6", 7);
        join_w(fw, fwd, L"OVMF.fd");            write_file_w(fw, "LEGACY2M", 8);
        fw_discover();
        /* the real load/default path: fresh settings, all files present ->
         * legacy OVMF.fd auto-fills g_set.ovmf as a NON-saved fallback, and the
         * New VM field still shows the complete split pair's CODE */
        {   /* fresh settings (library only, no firmware key), real load path */
            char lbuf[900];
            snprintf(lbuf, sizeof lbuf, "library = %s\n", g_set.library);
            write_file_w(g_set_path, lbuf, strlen(lbuf));
        }
        settings_load();
        ST(!g_ovmf_saved && strstr(g_set.ovmf, "OVMF.fd") && !strstr(g_set.ovmf, "CODE"), "fresh settings, all files present: legacy OVMF.fd is the automatic default, not a saved choice: %s", g_set.ovmf);
        /* keep the loaded automatic legacy fallback in place - the dialog
         * below must still prefer the complete split pair over it */
        /* an unrelated Preferences save must not persist that fallback as an
         * explicit choice */
        {
            HWND pd = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_PREFS), mw, prefs_proc, 0);
            ST(pd != NULL, "preferences dialog");
            if (pd) {
                SendMessageW(pd, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                DestroyWindow(pd);
            }
            cfg = read_file_w(g_set_path, 1 << 20, &cn);
            ST(cfg && strstr(cfg, "library") && !strstr(cfg, "ovmf"), "unrelated Preferences save writes no ovmf line:\n%s", cfg ? cfg : "");
            free(cfg);
            ST(!g_ovmf_saved && strstr(g_set.ovmf, "OVMF.fd"), "the automatic fallback stays automatic in memory: saved=%d ovmf=%s", g_ovmf_saved, g_set.ovmf);
            settings_load();
            ST(!g_ovmf_saved && strstr(g_set.ovmf, "OVMF.fd") && !strstr(g_set.ovmf, "CODE"), "reload: still the automatic fallback: %s", g_set.ovmf);
        }
        {
            NewVm other;
            memset(&other, 0, sizeof other);
            snprintf(other.name, sizeof other.name, "StOtherFw");
            other.os = MGR_OS_OTHER;
            other.disk = 2;
            snprintf(other.ovmf, sizeof other.ovmf, "%s", g_fw_code);
            ST(create_vm(&other, dirout, e8, sizeof e8),
               "Other can use built-in BIOS while the firmware field shows bundled CODE: %s", e8);
            join_w(cfgw, dirout, L"vm.cfg");
            cfg = read_file_w(cfgw, 1 << 20, &cn);
            ST(cfg && !strstr(cfg, "\nbios =") && !strstr(cfg, "\nbios-vars"),
               "Other writes a built-in BIOS configuration: %s", cfg ? cfg : "");
            free(cfg);
        }
        /* the dialog shows the bundled OVMF_CODE.fd and enables Secure Boot */
        {
            NewVm nvd;
            HWND nd4 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NEW), mw, new_proc, (LPARAM)&nvd);
            ST(nd4 != NULL, "new VM dialog for the bundled firmware");
            if (nd4) {
                ShowWindow(nd4, SW_SHOW);
                SendDlgItemMessageW(nd4, IDC_OS, CB_SETCURSEL, MGR_OS_WIN11, 0);
                get_text8(nd4, IDC_OVMF, w8, sizeof w8);
                ST(!strcmp(w8, g_fw_code), "fresh preferences: the field shows the bundled OVMF_CODE.fd: %s", w8);
                ST(IsWindowEnabled(GetDlgItem(nd4, IDC_SECUREBOOT)), "the pair + MS template: Secure Boot enabled");
                join_w(f, lib, L"fwdisk.img"); write_file_w(f, "D1", 2);
                CheckRadioButton(nd4, IDC_DISK_NEW, IDC_DISK_NONE, IDC_DISK_OLD);
                SetDlgItemTextW(nd4, IDC_DISK_PATH, f);
                SendMessageW(nd4, WM_COMMAND, MAKEWPARAM(IDC_DISK_PATH, EN_CHANGE), 0);
                /* editing the field away from CODE (MS template still present)
                 * disables Secure Boot and clears a checked box */
                CheckDlgButton(nd4, IDC_SECUREBOOT, BST_CHECKED);
                join_w(f, fwd, L"OVMF.fd");
                SetDlgItemTextW(nd4, IDC_OVMF, f);
                SendMessageW(nd4, WM_COMMAND, MAKEWPARAM(IDC_OVMF, EN_CHANGE), 0);
                ST(!IsWindowEnabled(GetDlgItem(nd4, IDC_SECUREBOOT)), "field edited away from CODE (MS still present): Secure Boot disabled");
                ST(IsDlgButtonChecked(nd4, IDC_SECUREBOOT) != BST_CHECKED, "a checked Secure Boot is cleared when the field leaves CODE");
                {   /* put the bundled CODE back for the IDOK flow */
                    wchar_t cw[WPATH];
                    join_w(cw, fwd, L"OVMF_CODE.fd");
                    SetDlgItemTextW(nd4, IDC_OVMF, cw);
                    SendMessageW(nd4, WM_COMMAND, MAKEWPARAM(IDC_OVMF, EN_CHANGE), 0);
                }
                ST(IsWindowEnabled(GetDlgItem(nd4, IDC_SECUREBOOT)), "back on CODE: Secure Boot enabled again");
                CheckDlgButton(nd4, IDC_SECUREBOOT, BST_UNCHECKED);
                SetDlgItemTextW(nd4, IDC_NAME, L"StFw");
                SendMessageW(nd4, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                ST(nvd.disk == 1 && !nvd.secure_boot && !strcmp(nvd.ovmf, g_fw_code), "IDOK: the bundled CODE firmware, Secure Boot off (disk=%d sb=%d)", nvd.disk, nvd.secure_boot);
                ST(!g_ovmf_saved, "the bundled CODE is not saved as a settings choice");
                DestroyWindow(nd4);
                ST(create_vm(&nvd, dirout, e8, sizeof e8), "New VM with the bundled pair: %s", e8);
                join_w(cfgw, dirout, L"vm.cfg");
                cfg = read_file_w(cfgw, 1 << 20, &cn);
                ST(cfg && strstr(cfg, "\nbios = bundled:OVMF_CODE.fd\n"), "vm.cfg: bios = the bundled OVMF_CODE.fd, as bundled:NAME:\n%s", cfg ? cfg : "");
                ST(cfg && strstr(cfg, "bios-vars = OVMF_VARS.fd"), "vm.cfg: the private store in the VM's folder:\n%s", cfg ? cfg : "");
                ST(cfg && strstr(cfg, "\nbios-vars-from = bundled:OVMF_VARS.fd\n"), "vm.cfg: bios-vars-from = the template, as bundled:NAME:\n%s", cfg ? cfg : "");
                free(cfg);
                join_w(cfgw, dirout, L"OVMF_VARS.fd");
                ST(!file_exists_w(cfgw), "no store copy at creation - vslop makes it at first start (safe write, only when missing)");
                {
                    /* Move a disk with the shared template in the current
                     * directory, as when launching from the release folder. */
                    wchar_t old_cwd[WPATH], source[WPATH], template[WPATH];
                    DWORD cwd_len = GetCurrentDirectoryW(WPATH, old_cwd);
                    join_w(source, fwd, L"fwmove.img");
                    ST(write_file_w(source, "MOVE", 4), "create an existing disk for the bundled firmware test");
                    snprintf(nvd.name, sizeof nvd.name, "StFwMove");
                    w2u(source, nvd.disk_path, sizeof nvd.disk_path);
                    nvd.disk_move = 1;
                    int in_firmware_dir = cwd_len > 0 && cwd_len < WPATH && SetCurrentDirectoryW(fwd);
                    ST(in_firmware_dir, "use the bundled firmware directory as the working directory");
                    if (in_firmware_dir) {
                        ST(create_vm(&nvd, dirout, e8, sizeof e8), "move a disk with bundled UEFI: %s", e8);
                        ST(SetCurrentDirectoryW(old_cwd), "restore the working directory");
                        join_w(cfgw, dirout, L"vm.cfg");
                        cfg = read_file_w(cfgw, 1 << 20, &cn);
                        ST(cfg && strstr(cfg, "hda = fwmove.img") &&
                           strstr(cfg, "bios-vars = OVMF_VARS.fd") && strstr(cfg, "\nbios-vars-from = bundled:OVMF_VARS.fd\n"),
                           "the moved disk uses the original template and its own private store: %s", cfg ? cfg : "");
                        free(cfg);
                        join_w(cfgw, dirout, L"fwmove.img");
                        ST(file_exists_w(cfgw) && !file_exists_w(source), "the existing disk moved into the VM");
                        join_w(template, fwd, L"OVMF_VARS.fd");
                        cfg = read_file_w(template, 1 << 20, &cn);
                        ST(cfg && cn == 7 && !memcmp(cfg, "VARSTPL", 7), "the shared template stayed intact");
                        free(cfg);
                        join_w(cfgw, dirout, L"OVMF_VARS.fd");
                        ST(!file_exists_w(cfgw), "the moved VM still seeds its private store on first boot");
                    }
                }
                /* Secure Boot from the MS template */
                join_w(f, lib, L"fwdisk2.img"); write_file_w(f, "D2", 2);
                memset(&nvd, 0, sizeof nvd);
                snprintf(nvd.name, sizeof nvd.name, "StSb");
                nvd.os = MGR_OS_WIN11;
                snprintf(nvd.ovmf, sizeof nvd.ovmf, "%s", g_fw_code);
                nvd.disk = 1;
                w2u(f, nvd.disk_path, sizeof nvd.disk_path);
                nvd.secure_boot = 1;
                ST(create_vm(&nvd, dirout, e8, sizeof e8), "New VM with Secure Boot: %s", e8);
                join_w(cfgw, dirout, L"vm.cfg");
                cfg = read_file_w(cfgw, 1 << 20, &cn);
                ST(cfg && strstr(cfg, "\nbios-vars-from = bundled:OVMF_VARS_4M.ms.fd\n"), "Secure Boot: bios-vars-from = bundled:OVMF_VARS_4M.ms.fd:\n%s", cfg ? cfg : "");
                free(cfg);
            }
        }
        /* Secure Boot refused without the MS template, and with a legacy
         * firmware in the field; nothing is created either way */
        join_w(fw, fwd, L"OVMF_VARS_4M.ms.fd"); DeleteFileW(fw);
        fw_discover();
        {
            NewVm nvd;
            HWND nd5 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NEW), mw, new_proc, (LPARAM)&nvd);
            if (nd5) {
                ShowWindow(nd5, SW_SHOW);
                SendDlgItemMessageW(nd5, IDC_OS, CB_SETCURSEL, MGR_OS_WIN11, 0);
                ST(!IsWindowEnabled(GetDlgItem(nd5, IDC_SECUREBOOT)), "no MS template: Secure Boot disabled");
                /* browsing to the legacy OVMF.fd also disables it */
                join_w(f, fwd, L"OVMF.fd");
                SetDlgItemTextW(nd5, IDC_OVMF, f);
                SendMessageW(nd5, WM_COMMAND, MAKEWPARAM(IDC_OVMF, EN_CHANGE), 0);
                get_text8(nd5, IDC_OVMF, w8, sizeof w8);
                ST(strstr(w8, "OVMF.fd") && !strstr(w8, "CODE"), "browsed legacy firmware in the field: %s", w8);
                ST(!IsWindowEnabled(GetDlgItem(nd5, IDC_SECUREBOOT)), "legacy firmware in the field: Secure Boot disabled");
                DestroyWindow(nd5);
            }
            join_w(f, lib, L"fwdisk3.img"); write_file_w(f, "D3", 2);
            memset(&nvd, 0, sizeof nvd);
            snprintf(nvd.name, sizeof nvd.name, "StSbNo");
            nvd.os = MGR_OS_WIN11;
            snprintf(nvd.ovmf, sizeof nvd.ovmf, "%s", g_fw_code);
            nvd.disk = 1;
            w2u(f, nvd.disk_path, sizeof nvd.disk_path);
            nvd.secure_boot = 1;
            ST(!create_vm(&nvd, dirout, e8, sizeof e8), "Secure Boot without the MS template is refused: %s", e8);
            ST(strstr(e8, "OVMF_VARS_4M.ms.fd"), "the refusal names the missing template: %s", e8);
            join_w(cfgw, lib, L"StSbNo");
            ST(!dir_exists_w(cfgw), "nothing was created");
            memset(&nvd, 0, sizeof nvd);
            snprintf(nvd.name, sizeof nvd.name, "StSbLeg");
            nvd.os = MGR_OS_WIN11;
            join_w(f, fwd, L"OVMF.fd"); w2u(f, nvd.ovmf, sizeof nvd.ovmf);
            nvd.disk = 1;
            join_w(f, lib, L"fwdisk3.img"); w2u(f, nvd.disk_path, sizeof nvd.disk_path);
            nvd.secure_boot = 1;
            ST(!create_vm(&nvd, dirout, e8, sizeof e8), "Secure Boot with a legacy firmware is refused: %s", e8);
            join_w(cfgw, lib, L"StSbLeg");
            ST(!dir_exists_w(cfgw), "nothing was created (legacy)");
        }
        /* saved preferences: g_set.ovmf set -> New VM uses it, no split pair,
         * no bios-vars; Settings and imports are unaffected */
        join_w(fw, fwd, L"OVMF_VARS_4M.ms.fd"); write_file_w(fw, "MSVARS6", 7);
        fw_discover();
        {
            wchar_t leg[WPATH];
            char leg8[MGR_PATH], sbuf[900];
            join_w(leg, fwd, L"OVMF.fd");
            w2u(leg, leg8, sizeof leg8);
            snprintf(sbuf, sizeof sbuf, "library = %s\novmf = %s\n", g_set.library, leg8);
            write_file_w(g_set_path, sbuf, strlen(sbuf));   /* a saved choice */
            settings_load();
            ST(g_ovmf_saved && !strcmp(g_set.ovmf, leg8), "a saved firmware choice loads as a saved choice: %s", g_set.ovmf);
            NewVm nvd;
            HWND nd6 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NEW), mw, new_proc, (LPARAM)&nvd);
            if (nd6) {
                ShowWindow(nd6, SW_SHOW);
                get_text8(nd6, IDC_OVMF, w8, sizeof w8);
                ST(!strcmp(w8, g_set.ovmf), "saved preferences: the field shows the chosen firmware: %s", w8);
                ST(!IsWindowEnabled(GetDlgItem(nd6, IDC_SECUREBOOT)), "a non-split firmware: Secure Boot disabled");
                DestroyWindow(nd6);
            }
            join_w(f, lib, L"fwdisk4.img"); write_file_w(f, "D4", 2);
            memset(&nvd, 0, sizeof nvd);
            snprintf(nvd.name, sizeof nvd.name, "StLegacy");
            nvd.os = MGR_OS_WIN11;
            snprintf(nvd.ovmf, sizeof nvd.ovmf, "%s", g_set.ovmf);
            nvd.disk = 1;
            w2u(f, nvd.disk_path, sizeof nvd.disk_path);
            ST(create_vm(&nvd, dirout, e8, sizeof e8), "New VM with the chosen legacy OVMF.fd: %s", e8);
            join_w(cfgw, dirout, L"vm.cfg");
            cfg = read_file_w(cfgw, 1 << 20, &cn);
            ST(cfg && strstr(cfg, "OVMF.fd") && !strstr(cfg, "bios-vars"), "legacy/saved: a file that is no firmware image, no private store:\n%s", cfg ? cfg : "");
            free(cfg);
            /* 0.6.5: a real one-image firmware (its own variable store at the
             * start, shorter than the file) gets the private store, made by
             * vslop from the image's store: no template */
            {
                static unsigned char img[8192];
                static const unsigned char g[16] = { 0x8D, 0x2B, 0xF1, 0xFF, 0x96, 0x76, 0x8B, 0x4C,
                                                     0xA9, 0x85, 0x27, 0x47, 0x07, 0x5B, 0x4F, 0x50 };
                memset(img, 0xFF, sizeof img);
                memset(img, 0, 64);
                memcpy(img + 16, g, 16);
                img[33] = 0x10;                 /* 4096 bytes, little-endian */
                memcpy(img + 40, "_FVH", 4);
                write_file_w(leg, (const char *)img, sizeof img);
                join_w(f, lib, L"fwdisk5.img"); write_file_w(f, "D5", 2);
                memset(&nvd, 0, sizeof nvd);
                snprintf(nvd.name, sizeof nvd.name, "StOneImage");
                nvd.os = MGR_OS_LINUX;
                snprintf(nvd.ovmf, sizeof nvd.ovmf, "%s", g_set.ovmf);
                nvd.disk = 1;
                w2u(f, nvd.disk_path, sizeof nvd.disk_path);
                ST(create_vm(&nvd, dirout, e8, sizeof e8), "New VM with a one-image OVMF.fd: %s", e8);
                join_w(cfgw, dirout, L"vm.cfg");
                cfg = read_file_w(cfgw, 1 << 20, &cn);
                ST(cfg && strstr(cfg, "OVMF.fd") && strstr(cfg, "\nbios-vars = OVMF_VARS.fd\n") && !strstr(cfg, "bios-vars-from"),
                   "one image: its private store (bios-vars, no template):\n%s", cfg ? cfg : "");
                free(cfg);
                memcpy(img + 32, "\0\0\x01\0", 4);   /* a store longer than the file: no store */
                write_file_w(leg, (const char *)img, sizeof img);
                ST(!fw_one_image(leg8), "a store header longer than the file is not a one-image firmware");
                memset(img + 32, 0, 8); img[33] = 0x20;   /* the whole file: a store alone (OVMF_VARS.fd) */
                write_file_w(leg, (const char *)img, sizeof img);
                ST(!fw_one_image(leg8), "a store alone is not a one-image firmware");
                write_file_w(leg, "LEGACY2M", 8);   /* as before, for the cases below */
            }
        }
        /* stale bundled selections are refused through the real New VM
         * dialog flow: each case opens with a COMPLETE pair and removes one
         * file after the dialog is open (VARS in round 0, CODE in round 1);
         * nothing is persisted, no VM folder appears, the firmware preference
         * stays intact in memory and on disk */
        {
            NewVm nvd;
            char libkeep[MGR_PATH], ovkeep[MGR_PATH], code8[MGR_PATH];
            snprintf(libkeep, sizeof libkeep, "%s", g_set.library);
            snprintf(ovkeep, sizeof ovkeep, "%s", g_set.ovmf);
            snprintf(code8, sizeof code8, "%s", g_fw_code);
            DeleteFileW(g_set_path);
            for (int round = 0; round < 2; round++) {
                HWND nd7 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NEW), mw, new_proc, (LPARAM)&nvd);
                if (nd7) {
                    wchar_t cw[WPATH];
                    ShowWindow(nd7, SW_SHOW);
                    SendDlgItemMessageW(nd7, IDC_OS, CB_SETCURSEL, MGR_OS_WIN11, 0);
                    u2w(code8, cw, WPATH);
                    SetDlgItemTextW(nd7, IDC_OVMF, cw);
                    SendMessageW(nd7, WM_COMMAND, MAKEWPARAM(IDC_OVMF, EN_CHANGE), 0);
                    join_w(f, lib, L"fwdisk8.img"); write_file_w(f, "D8", 2);
                    CheckRadioButton(nd7, IDC_DISK_NEW, IDC_DISK_NONE, IDC_DISK_OLD);
                    SetDlgItemTextW(nd7, IDC_DISK_PATH, f);
                    SetDlgItemTextW(nd7, IDC_NAME, L"StStaleDlg");
                    /* the pair was complete when the dialog opened; now one file goes */
                    if (round == 0) { join_w(fw, fwd, L"OVMF_VARS.fd"); DeleteFileW(fw); }
                    else { join_w(fw, fwd, L"OVMF_CODE.fd"); DeleteFileW(fw); }
                    g_st_last_ask[0] = 0;
                    SendMessageW(nd7, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(strstr(g_st_last_ask, "no longer complete"), "IDOK refuses the stale bundled CODE (round %d): %s", round, g_st_last_ask);
                    DestroyWindow(nd7);
                }
                join_w(cfgw, lib, L"StStaleDlg");
                ST(!dir_exists_w(cfgw), "no VM folder was created (round %d)", round);
                ST(!file_exists_w(g_set_path), "the stale bundled CODE was not persisted (round %d)", round);
                ST(!strcmp(g_set.ovmf, ovkeep) && !strcmp(g_set.library, libkeep), "the firmware/library preferences are intact in memory (round %d)", round);
                /* restore the file for the next round */
                if (round == 0) { join_w(fw, fwd, L"OVMF_VARS.fd"); write_file_w(fw, "VARSTPL", 7); }
                else { join_w(fw, fwd, L"OVMF_CODE.fd"); write_file_w(fw, "CODE4M", 6); }
            }
            fw_discover();
            ST(fw_file(g_fw_code) && fw_file(g_fw_vars), "the pair is complete again after the stale cases");
        }
        /* an incomplete pair (no OVMF_VARS.fd): not used; falls back */
        join_w(fw, fwd, L"OVMF_VARS.fd"); DeleteFileW(fw);
        fw_discover();
        ST(g_fw_code[0] && !g_fw_vars[0], "an incomplete pair is detected as such");
        {
            char keep2[MGR_PATH];
            snprintf(keep2, sizeof keep2, "%s", g_set.ovmf);
            g_set.ovmf[0] = 0;
            fw_default_ovmf();
            ST(strstr(g_set.ovmf, "OVMF.fd") && !strstr(g_set.ovmf, "CODE"), "incomplete pair: legacy OVMF.fd is the default firmware: %s", g_set.ovmf);
            snprintf(g_set.ovmf, sizeof g_set.ovmf, "%s", keep2);
            join_w(f, lib, L"fwdisk5.img"); write_file_w(f, "D5", 2);
            NewVm nvd;
            memset(&nvd, 0, sizeof nvd);
            snprintf(nvd.name, sizeof nvd.name, "StInc");
            nvd.os = MGR_OS_WIN11;
            snprintf(nvd.ovmf, sizeof nvd.ovmf, "%s", keep2);   /* the field would show the legacy firmware, not CODE */
            nvd.disk = 1;
            w2u(f, nvd.disk_path, sizeof nvd.disk_path);
            ST(create_vm(&nvd, dirout, e8, sizeof e8), "New VM with an incomplete pair present: %s", e8);
            join_w(cfgw, dirout, L"vm.cfg");
            cfg = read_file_w(cfgw, 1 << 20, &cn);
            ST(cfg && !strstr(cfg, "bios-vars") && strstr(cfg, "OVMF.fd"), "incomplete pair: no bios-vars, legacy firmware:\n%s", cfg ? cfg : "");
            free(cfg);
        }
        /* a real second-write failure: vm_save writes vm.cfg, then
         * manager.cfg fails (manager.cfg.new is a directory) - the failed VM
         * leaves no folder and is not discoverable */
        join_w(fw, fwd, L"OVMF_VARS.fd"); write_file_w(fw, "VARSTPL", 7);
        fw_discover();
        {
            list_refresh(NULL);   /* pick up the VMs made above, so the baseline is current */
            int before = g_nvms;
            g_st_block_mgrcfg = 1;
            join_w(f, lib, L"fwdisk6.img"); write_file_w(f, "D6", 2);
            NewVm nvd;
            memset(&nvd, 0, sizeof nvd);
            snprintf(nvd.name, sizeof nvd.name, "St2nd");
            nvd.os = MGR_OS_WIN11;
            snprintf(nvd.ovmf, sizeof nvd.ovmf, "%s", g_fw_code);
            nvd.disk = 1;
            w2u(f, nvd.disk_path, sizeof nvd.disk_path);
            ST(!create_vm(&nvd, dirout, e8, sizeof e8), "a real manager.cfg write failure is refused: %s", e8);
            ST(strstr(e8, "manager.cfg"), "the error names the second write: %s", e8);
            join_w(cfgw, lib, L"St2nd");
            ST(!dir_exists_w(cfgw), "no half-VM folder is left behind");
            list_refresh(NULL);
            ST(g_nvms == before, "the failed VM is not discoverable in the list (%d -> %d)", before, g_nvms);
            g_st_block_mgrcfg = 0;
        }
        /* removal after discovery: the pair was discovered, then OVMF_VARS.fd
         * disappeared - creation with the stale bundled CODE is refused and
         * saves nothing */
        join_w(fw, fwd, L"OVMF_VARS.fd"); DeleteFileW(fw);
        {
            join_w(f, lib, L"fwdisk7.img"); write_file_w(f, "D7", 2);
            NewVm nvd;
            memset(&nvd, 0, sizeof nvd);
            snprintf(nvd.name, sizeof nvd.name, "StStale");
            nvd.os = MGR_OS_WIN11;
            snprintf(nvd.ovmf, sizeof nvd.ovmf, "%s", g_fw_code);
            nvd.disk = 1;
            w2u(f, nvd.disk_path, sizeof nvd.disk_path);
            ST(!create_vm(&nvd, dirout, e8, sizeof e8), "a stale bundled selection (VARS gone since discovery) is refused: %s", e8);
            ST(strstr(e8, "no longer complete"), "the refusal says the pair is no longer complete: %s", e8);
            join_w(cfgw, lib, L"StStale");
            ST(!dir_exists_w(cfgw), "nothing was saved");
        }
        join_w(fw, fwd, L"OVMF_VARS.fd"); write_file_w(fw, "VARSTPL", 7);
        fw_discover();
        /* restore */
        g_set = keep_set;
        g_ovmf_saved = keep_saved;
        DeleteFileW(g_set_path);
        g_st_fw_dir[0] = 0;
        join_w(fw, fwd, L"OVMF_CODE.fd"); DeleteFileW(fw);
        join_w(fw, fwd, L"OVMF_VARS.fd"); DeleteFileW(fw);
        join_w(fw, fwd, L"OVMF_VARS_4M.ms.fd"); DeleteFileW(fw);
        join_w(fw, fwd, L"OVMF.fd"); DeleteFileW(fw);
        RemoveDirectoryW(fwd);
        fw_discover();
    }
    /* New VM with an existing disk (0.5): Keep (default) and Move into the
     * VM's folder; a .vbox and a disk with snapshots.cfg beside it enforced
     * in place; rollback of a move that fails half way */
    {
        wchar_t ext[WPATH], f[WPATH], dirout[WPATH], cfgw[WPATH], rd[WPATH];
        char e8[1500], w8[700];
        join_w(ext, lib, L"..\\st-ext");
        CreateDirectoryW(ext, NULL);
        join_w(f, ext, L"ext.img");       write_file_w(f, "EXTDISK", 7);
        join_w(f, ext, L"ext2.img");      write_file_w(f, "EXT2", 4);
        join_w(f, ext, L"ext2.img.tpm");  write_file_w(f, "TPM2", 4);
        wchar_t snaps[WPATH];
        join_w(snaps, ext, L"snaps");
        CreateDirectoryW(snaps, NULL);
        join_w(f, snaps, L"snap.img");      write_file_w(f, "SNAPDISK", 8);
        join_w(f, snaps, L"snapshots.cfg"); write_file_w(f, "format = 1\n", 11);
        join_w(f, ext, L"box.VBOX");      write_file_w(f, "VBOXDATA", 8);
        join_w(f, ext, L"rb.img");        write_file_w(f, "RBDISK", 6);
        join_w(f, ext, L"rb.img.tpm");    write_file_w(f, "TPM", 3);
        /* the disk's own metadata (0.5 review): a differencing VDI, a base
         * with a child beside it, a read-only disk, and disks for the
         * vm.cfg-save-failure cases */
        static const uint8_t uuid_b[16] = { 0xB0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
        static const uint8_t uuid_d[16] = { 0xD0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
        static const uint8_t uuid_p[16] = { 0x90,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
        static const uint8_t uuid_c[16] = { 0xC0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
        wchar_t snapshots[WPATH];
        join_w(snapshots, ext, L"Snapshots");
        CreateDirectoryW(snapshots, NULL);
        join_w(f, ext, L"diff.vdi");      st_make_vdi(f, 4, uuid_d, uuid_p);
        join_w(f, ext, L"base.vdi");      st_make_vdi(f, 1, uuid_b, NULL);
        join_w(f, snapshots, L"child.vdi"); st_make_vdi(f, 4, uuid_c, uuid_b);
        join_w(f, ext, L"ro2.img");       write_file_w(f, "RO", 2);
        join_w(f, ext, L"ext3.img");      write_file_w(f, "E3", 2);
        join_w(f, ext, L"ext3.img.tpm");  write_file_w(f, "T3", 2);
        join_w(f, ext, L"ext4.img");      write_file_w(f, "E4", 2);
        join_w(f, ext, L"ext4.img.tpm");  write_file_w(f, "T4", 2);
        join_w(f, ext, L"ext5.img");      write_file_w(f, "E5", 2);
        join_w(f, ext, L"ext5.img.tpm");  write_file_w(f, "T5", 2);
        join_w(f, ext, L"ext6.img");      write_file_w(f, "E6", 2);
        join_w(f, ext, L"ext6.img.tpm");  write_file_w(f, "T6", 2);
        /* a raw disk whose name is a config writer's temporary name */
        join_w(f, ext, L"vm.cfg.new");    write_file_w(f, "ORIGDISK", 8);
        /* a clean VDI in its own folder (parent has box.VBOX: media registry) */
        wchar_t plaind[WPATH];
        join_w(plaind, ext, L"plain");
        CreateDirectoryW(plaind, NULL);
        static const uint8_t uuid_e[16] = { 0xE0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
        join_w(f, plaind, L"plain.vdi");  st_make_vdi(f, 1, uuid_e, NULL);
        /* a VDI signature with a damaged header (block size 0): fail closed
         * (in its own folder, so it does not fail-closed the other scans) */
        wchar_t badsub[WPATH];
        join_w(badsub, ext, L"badsub");
        CreateDirectoryW(badsub, NULL);
        join_w(f, badsub, L"bad.vdi");
        {
            uint8_t bh[0x2000];
            memset(bh, 0, sizeof bh);
            memcpy(bh, "<<< Oracle VM VirtualBox Disk Image >>>\n", 40);
            st_wr32(bh + 0x40, 0xBEDA107Fu);
            st_wr32(bh + 0x44, 0x00010001u);
            st_wr32(bh + 0x48, 0x180);
            st_wr32(bh + 0x4C, 1);
            write_file_w(f, (const char *)bh, sizeof bh);
        }
        /* a clean folder (no .vbox anywhere near, no unreadable images) for
         * the child-in-a-subfolder and registry checks, and a stand-in
         * VBOX_USER_HOME holding VirtualBox.xml */
        wchar_t clean2[WPATH], vboxhome[WPATH], sub2[WPATH];
        join_w(clean2, lib, L"..\\st-clean2");
        CreateDirectoryW(clean2, NULL);
        join_w(vboxhome, lib, L"..\\st-vboxhome");
        CreateDirectoryW(vboxhome, NULL);
        join_w(f, vboxhome, L"VirtualBox.xml"); write_file_w(f, "<VBox/>", 7);
        /* a base VDI whose only child sits in a DIRECT SUBFOLDER of the
         * base's folder (disk_vdi.c resolves the parent through the folder
         * above the child, with no registry) */
        static const uint8_t uuid_f[16] = { 0xF0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
        static const uint8_t uuid_g[16] = { 0xA0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1 };
        join_w(sub2, clean2, L"sub2");
        CreateDirectoryW(sub2, NULL);
        join_w(f, clean2, L"base2.vdi");   st_make_vdi(f, 1, uuid_f, NULL);
        join_w(f, sub2, L"child2.vdi");   st_make_vdi(f, 4, uuid_g, uuid_f);
        join_w(f, clean2, L"reg.vdi");     st_make_vdi(f, 1, uuid_g, NULL);
        join_w(f, ext, L"ro2.img");
        ST(SetFileAttributesW(f, FILE_ATTRIBUTE_READONLY) || GetFileAttributesW(f) & FILE_ATTRIBUTE_READONLY, "ro2.img made read-only");
        NewVm nvx;
        size_t cn = 0;
        char *cfg;
        /* Keep: the original path is kept, nothing moves */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StKeep");
        nvx.os = MGR_OS_LINUX;
        snprintf(nvx.ovmf, sizeof nvx.ovmf, "OVMF.fd");
        nvx.disk = 1;
        join_w(f, ext, L"ext.img"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 0;
        ST(create_vm(&nvx, dirout, e8, sizeof e8), "New VM Keep: %s", e8);
        join_w(cfgw, dirout, L"vm.cfg");
        cfg = read_file_w(cfgw, 1 << 20, &cn);
        ST(cfg && strstr(cfg, nvx.disk_path), "Keep: vm.cfg names the original path:\n%s", cfg ? cfg : "");
        free(cfg);
        join_w(f, ext, L"ext.img");
        ST(file_exists_w(f), "Keep: the disk stays where it is");
        join_w(cfgw, dirout, L"disk.img");
        ST(!file_exists_w(cfgw), "Keep: nothing moved into the VM's folder");
        /* Move: the disk and its default TPM state are renamed into the folder */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StMove");
        nvx.os = MGR_OS_LINUX;
        snprintf(nvx.ovmf, sizeof nvx.ovmf, "OVMF.fd");
        nvx.disk = 1;
        join_w(f, ext, L"ext2.img"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 1;
        ST(create_vm(&nvx, dirout, e8, sizeof e8), "New VM Move: %s", e8);
        join_w(cfgw, dirout, L"ext2.img");
        ST(file_exists_w(cfgw), "Move: the disk is in the VM's folder");
        join_w(cfgw, dirout, L"ext2.img.tpm");
        ST(file_exists_w(cfgw), "Move: the default TPM state followed into the folder");
        join_w(f, ext, L"ext2.img");
        ST(!file_exists_w(f), "Move: the source is gone (a rename, not a copy)");
        join_w(f, ext, L"ext2.img.tpm");
        ST(!file_exists_w(f), "Move: the TPM state's source is gone");
        join_w(cfgw, dirout, L"vm.cfg");
        cfg = read_file_w(cfgw, 1 << 20, &cn);
        ST(cfg && strstr(cfg, "hda = ext2.img"), "Move: vm.cfg names the disk in the folder:\n%s", cfg ? cfg : "");
        free(cfg);
        /* a .vbox (mixed case), asked to move: enforced in place at creation */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StBox");
        nvx.os = MGR_OS_OTHER;
        nvx.disk = 1;
        join_w(f, ext, L"box.VBOX"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 1;
        ST(create_vm(&nvx, dirout, e8, sizeof e8), "New VM .vbox: %s", e8);
        join_w(f, ext, L"box.VBOX");
        ST(file_exists_w(f), ".vbox stays where it is even when Move was asked");
        join_w(cfgw, dirout, L"box.VBOX");
        ST(!file_exists_w(cfgw), ".vbox not moved into the VM's folder");
        join_w(cfgw, dirout, L"vm.cfg");
        cfg = read_file_w(cfgw, 1 << 20, &cn);
        ST(cfg && strstr(cfg, nvx.disk_path), ".vbox: vm.cfg names the original path:\n%s", cfg ? cfg : "");
        free(cfg);
        /* snapshots.cfg beside the disk: enforced in place too */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StSnap");
        nvx.os = MGR_OS_OTHER;
        nvx.disk = 1;
        join_w(f, snaps, L"snap.img"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 1;
        ST(!create_vm(&nvx, dirout, e8, sizeof e8), "an explicit Move of a disk with snapshots.cfg beside it is refused: %s", e8);
        ST(strstr(e8, "snapshots.cfg"), "the refusal names snapshots.cfg: %s", e8);
        join_w(f, snaps, L"snap.img");
        ST(file_exists_w(f), "a disk with snapshots.cfg beside it stays where it is");
        join_w(rd, lib, L"StSnap");
        ST(!dir_exists_w(rd), "nothing was created (snapshots beside)");
        /* a directly selected differencing VDI asked to move: enforced in place */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StDiff");
        nvx.os = MGR_OS_OTHER;
        nvx.disk = 1;
        join_w(f, ext, L"diff.vdi"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 1;
        ST(!create_vm(&nvx, dirout, e8, sizeof e8), "an explicit Move of a differencing VDI is refused at creation: %s", e8);
        ST(strstr(e8, "differencing"), "the refusal names the differencing image: %s", e8);
        join_w(f, ext, L"diff.vdi");
        ST(file_exists_w(f), "a differencing VDI stays where it is even when Move was asked");
        join_w(cfgw, dirout, L"diff.vdi");
        ST(!file_exists_w(cfgw), "a differencing VDI is not moved into the VM's folder");
        join_w(rd, lib, L"StDiff");
        ST(!dir_exists_w(rd), "nothing was created");
        /* a base image with a dependent child: enforced in place too */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StBase");
        nvx.os = MGR_OS_OTHER;
        nvx.disk = 1;
        join_w(f, ext, L"base.vdi"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 1;
        ST(!create_vm(&nvx, dirout, e8, sizeof e8), "an explicit Move of a base with children is refused at creation: %s", e8);
        ST(strstr(e8, "parent"), "the refusal names the parent role: %s", e8);
        join_w(f, ext, L"base.vdi");
        ST(file_exists_w(f), "a base with dependent children stays where it is even when Move was asked");
        join_w(f, snapshots, L"child.vdi");
        ST(file_exists_w(f), "the child image is untouched");
        join_w(rd, lib, L"StBase");
        ST(!dir_exists_w(rd), "nothing was created (base)");
        /* a read-only disk: enforced in place too */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StRo");
        nvx.os = MGR_OS_OTHER;
        nvx.disk = 1;
        join_w(f, ext, L"ro2.img"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 1;
        ST(!create_vm(&nvx, dirout, e8, sizeof e8), "an explicit Move of a read-only disk is refused at creation: %s", e8);
        ST(strstr(e8, "read-only"), "the refusal says read-only: %s", e8);
        join_w(f, ext, L"ro2.img");
        ST(file_exists_w(f), "a read-only disk stays where it is even when Move was asked");
        join_w(rd, lib, L"StRo");
        ST(!dir_exists_w(rd), "nothing was created (read-only)");
        join_w(f, ext, L"ro2.img");
        SetFileAttributesW(f, FILE_ATTRIBUTE_NORMAL);
        /* vm.cfg cannot be saved after the rename: the move is rolled back
         * and the message says so (selftest hook) */
        {
            wchar_t blk[WPATH];
            join_w(blk, ext, L"blocker.tmp");
            wcscpy(g_st_save_hook, blk);
            memset(&nvx, 0, sizeof nvx);
            snprintf(nvx.name, sizeof nvx.name, "StSave1");
            nvx.os = MGR_OS_LINUX;
            snprintf(nvx.ovmf, sizeof nvx.ovmf, "OVMF.fd");
            nvx.disk = 1;
            join_w(f, ext, L"ext3.img"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
            nvx.disk_move = 1;
            int ok3 = create_vm(&nvx, dirout, e8, sizeof e8);
            ST(!ok3, "a vm.cfg save failure after the rename is refused: %s", e8);
            ST(strstr(e8, "vm.cfg"), "the error names vm.cfg: %s", e8);
            ST(strstr(e8, "rolled back"), "the error says the move was rolled back: %s", e8);
            ST(!strstr(e8, "still at"), "nothing was left behind, and the error does not claim any: %s", e8);
            join_w(f, ext, L"ext3.img");
            ST(file_exists_w(f), "save failure: the disk is back at its source");
            join_w(f, ext, L"ext3.img.tpm");
            ST(file_exists_w(f), "save failure: the TPM state is back at its source");
            join_w(rd, lib, L"StSave1");
            ST(!dir_exists_w(rd), "save failure: the VM's folder is removed");
            join_w(f, ext, L"blocker.tmp");
            DeleteFileW(f);
            /* the save fails and the rollback of the .tpm fails too (a file
             * blocks its source path): the message says where it stayed */
            join_w(blk, ext, L"ext4.img.tpm");
            wcscpy(g_st_save_hook, blk);
            memset(&nvx, 0, sizeof nvx);
            snprintf(nvx.name, sizeof nvx.name, "StSave2");
            nvx.os = MGR_OS_LINUX;
            snprintf(nvx.ovmf, sizeof nvx.ovmf, "OVMF.fd");
            nvx.disk = 1;
            join_w(f, ext, L"ext4.img"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
            nvx.disk_move = 1;
            int ok4 = create_vm(&nvx, dirout, e8, sizeof e8);
            ST(!ok4, "a vm.cfg save failure with a failed rollback is refused: %s", e8);
            ST(strstr(e8, "still at"), "the error says which file is still at the destination: %s", e8);
            ST(!strstr(e8, "Nothing was changed"), "the error does not claim nothing changed when a file stayed: %s", e8);
            join_w(f, ext, L"ext4.img");
            ST(file_exists_w(f), "save failure, rollback blocked: the disk is back at its source");
            join_w(rd, lib, L"StSave2");
            join_w(cfgw, rd, L"ext4.img.tpm");
            ST(file_exists_w(cfgw), "save failure, rollback blocked: the TPM state is still in the VM's folder");
            DeleteFileW(cfgw);
            RemoveDirectoryW(rd);
            join_w(f, ext, L"ext4.img.tpm");
            DeleteFileW(f);
            g_st_save_hook[0] = 0;
        }
        /* a damaged VDI header fails closed: enforced in place at creation */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StBad");
        nvx.os = MGR_OS_OTHER;
        nvx.disk = 1;
        join_w(f, badsub, L"bad.vdi"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 1;
        ST(!create_vm(&nvx, dirout, e8, sizeof e8), "an explicit Move of a damaged VDI is refused at creation: %s", e8);
        ST(strstr(e8, "damaged"), "the refusal says the header is damaged: %s", e8);
        join_w(f, badsub, L"bad.vdi");
        ST(file_exists_w(f), "a damaged VDI stays where it is even when Move was asked");
        join_w(rd, lib, L"StBad");
        ST(!dir_exists_w(rd), "nothing was created (damaged)");
        /* An explicit Move of a disk named like the config writer's
         * temporary file is refused before creating the VM. */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StRes");
        nvx.os = MGR_OS_OTHER;
        nvx.disk = 1;
        join_w(f, ext, L"vm.cfg.new"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 1;
        ST(!create_vm(&nvx, dirout, e8, sizeof e8), "Move of a disk named vm.cfg.new is refused: %s", e8);
        ST(strstr(e8, "vm.cfg.new") && strstr(e8, "the VM's own files use"),
           "the refusal explains the reserved filename: %s", e8);
        cfg = read_file_w(f, 1 << 20, &cn);
        ST(cfg && cn == 8 && !memcmp(cfg, "ORIGDISK", 8), "the source disk keeps its original bytes");
        free(cfg);
        join_w(rd, lib, L"StRes");
        ST(!dir_exists_w(rd), "no VM folder was created for the refused Move");
        /* A moved disk must not occupy the bundled UEFI variable store. */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StVarsName");
        nvx.os = MGR_OS_OTHER;
        nvx.disk = 1;
        nvx.disk_move = 1;
        join_w(f, ext, L"OVMF_VARS.fd");
        ST(write_file_w(f, "VARSNAME", 8), "create a disk named like the private UEFI store");
        w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        ST(!create_vm(&nvx, dirout, e8, sizeof e8), "Move of a disk named OVMF_VARS.fd is refused: %s", e8);
        ST(strstr(e8, "OVMF_VARS.fd") && strstr(e8, "the VM's own files use"),
           "the refusal explains the reserved UEFI filename: %s", e8);
        cfg = read_file_w(f, 1 << 20, &cn);
        ST(cfg && cn == 8 && !memcmp(cfg, "VARSNAME", 8), "the source disk keeps its original bytes");
        free(cfg);
        join_w(rd, lib, L"StVarsName");
        ST(!dir_exists_w(rd), "no VM folder was created for the refused Move");
        /* a partial dependency scan fails closed: cap the scan at 1 candidate */
        g_st_cand_cap = 1;
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StScan");
        nvx.os = MGR_OS_OTHER;
        nvx.disk = 1;
        join_w(f, ext, L"base.vdi"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 1;
        ST(!create_vm(&nvx, dirout, e8, sizeof e8), "a partial dependency scan refuses the Move: %s", e8);
        ST(strstr(e8, "could not all be checked"), "the refusal says the scan was incomplete: %s", e8);
        join_w(rd, lib, L"StScan");
        ST(!dir_exists_w(rd), "nothing was created (partial scan)");
        g_st_cand_cap = 0;
        /* a VDI near a .vbox (media registry may reference it): kept */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StReg");
        nvx.os = MGR_OS_OTHER;
        nvx.disk = 1;
        join_w(f, plaind, L"plain.vdi"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 1;
        ST(!create_vm(&nvx, dirout, e8, sizeof e8), "a VDI with a .vbox nearby is kept (media registry): %s", e8);
        ST(strstr(e8, "VirtualBox"), "the refusal names the registry possibility: %s", e8);
        join_w(f, plaind, L"plain.vdi");
        ST(file_exists_w(f), "the registry-suspect VDI stays where it is");
        join_w(rd, lib, L"StReg");
        ST(!dir_exists_w(rd), "nothing was created (registry)");
        /* a child VDI in a DIRECT SUBFOLDER of the base's folder: the base
         * cannot move (disk_vdi.c finds the parent through the folder above
         * the child, no registry involved) */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StSub");
        nvx.os = MGR_OS_OTHER;
        nvx.disk = 1;
        join_w(f, clean2, L"base2.vdi"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 1;
        ST(!create_vm(&nvx, dirout, e8, sizeof e8), "a base with a child in a direct subfolder is kept: %s", e8);
        ST(strstr(e8, "parent"), "the refusal names the child-parent link: %s", e8);
        join_w(f, clean2, L"base2.vdi");
        ST(file_exists_w(f), "the base stays where it is");
        join_w(rd, lib, L"StSub");
        ST(!dir_exists_w(rd), "nothing was created (subfolder child)");
        /* the user's VirtualBox.xml via VBOX_USER_HOME: a VDI with no .vbox
         * near is still kept while that registry exists; without it the same
         * VDI may move */
        memset(&nvx, 0, sizeof nvx);
        snprintf(nvx.name, sizeof nvx.name, "StHome");
        nvx.os = MGR_OS_OTHER;
        nvx.disk = 1;
        join_w(f, clean2, L"reg.vdi"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
        nvx.disk_move = 1;
        {
            char home8[MGR_PATH];
            w2u(vboxhome, home8, sizeof home8);
            SetEnvironmentVariableA("VBOX_USER_HOME", home8);
        }
        ST(!create_vm(&nvx, dirout, e8, sizeof e8), "VBOX_USER_HOME with VirtualBox.xml: the VDI is kept: %s", e8);
        ST(strstr(e8, "VirtualBox"), "the refusal names the media registry: %s", e8);
        SetEnvironmentVariableA("VBOX_USER_HOME", NULL);
        {
            MgrVm base; ImpPlan pl2; MgrVm out2; char w2[700];
            memset(&base, 0, sizeof base);
            snprintf(base.hda, sizeof base.hda, "%s", nvx.disk_path);
            ST(nv_move_why(nvx.disk_path, &base, 0, &out2, &pl2, w2, sizeof w2), "without the registry env the same VDI may move: %s", w2);
        }
        join_w(f, clean2, L"reg.vdi");
        ST(file_exists_w(f), "the registry-suspect VDI stays where it is");
        join_w(rd, lib, L"StHome");
        ST(!dir_exists_w(rd), "nothing was created (VBOX_USER_HOME)");
        /* an explicit Move that goes stale between selection and confirmation:
         * IDOK shows the reason and asks; create_vm refuses */
        {
            NewVm nvd;
            HWND nd9 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NEW), mw, new_proc, (LPARAM)&nvd);
            if (nd9) {
                wchar_t wv[WPATH];
                ShowWindow(nd9, SW_SHOW);
                SendDlgItemMessageW(nd9, IDC_OS, CB_SETCURSEL, MGR_OS_OTHER, 0);
                CheckRadioButton(nd9, IDC_DISK_NEW, IDC_DISK_NONE, IDC_DISK_OLD);
                join_w(wv, ext, L"stale.img"); write_file_w(wv, "STALE", 5);
                SetDlgItemTextW(nd9, IDC_DISK_PATH, wv);
                SendMessageW(nd9, WM_COMMAND, MAKEWPARAM(IDC_DISK_PATH, EN_CHANGE), 0);
                CheckDlgButton(nd9, IDC_DISK_MOVE, BST_CHECKED);
                get_text8(nd9, IDC_DISK_MOVE_WHY, w8, sizeof w8);
                ST(IsWindowEnabled(GetDlgItem(nd9, IDC_DISK_MOVE)), "stale.img movable at selection (why: %s)", w8);
                /* it goes stale: snapshots.cfg appears beside it */
                join_w(f, ext, L"snapshots.cfg"); write_file_w(f, "format = 1\n", 11);
                SendMessageW(nd9, WM_COMMAND, MAKEWPARAM(IDC_DISK_PATH, EN_CHANGE), 0);
                ST(!IsWindowEnabled(GetDlgItem(nd9, IDC_DISK_MOVE)), "snapshots.cfg beside: Move disabled after the change");
                SetDlgItemTextW(nd9, IDC_NAME, L"StStale");
                g_st_last_ask[0] = 0;
                SendMessageW(nd9, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                ST(strstr(g_st_last_ask, "cannot be moved"), "IDOK shows the actual reason for the stale Move: %s", g_st_last_ask);
                ST(strstr(g_st_last_ask, "snapshots.cfg"), "the reason names snapshots.cfg: %s", g_st_last_ask);
                ST(nvd.disk == 1 && nvd.disk_move == 0, "IDOK: the owner explicitly chose Keep (disk=%d move=%d)", nvd.disk, nvd.disk_move);
                DestroyWindow(nd9);
                DeleteFileW(f);
            }
            /* and create_vm refuses an explicit Move that is stale (not .vbox) */
            memset(&nvx, 0, sizeof nvx);
            snprintf(nvx.name, sizeof nvx.name, "StStale2");
            nvx.os = MGR_OS_OTHER;
            nvx.disk = 1;
            join_w(f, snaps, L"snap.img"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
            nvx.disk_move = 1;
            ST(!create_vm(&nvx, dirout, e8, sizeof e8), "create_vm refuses a stale explicit Move: %s", e8);
            ST(strstr(e8, "snapshots.cfg"), "the creation error names the reason: %s", e8);
            join_w(rd, lib, L"StStale2");
            ST(!dir_exists_w(rd), "nothing was created (stale move)");
            join_w(f, snaps, L"snap.img");
            ST(file_exists_w(f), "the disk is intact at its source");
        }
        /* a REAL second-write failure (manager.cfg) after a move: refused,
         * rolled back, no folder left, not discoverable in the library list */
        {
            wchar_t blk2[WPATH];
            list_refresh(NULL);
            int before = g_nvms;
            g_st_block_mgrcfg = 1;
            memset(&nvx, 0, sizeof nvx);
            snprintf(nvx.name, sizeof nvx.name, "St2nd");
            nvx.os = MGR_OS_LINUX;
            snprintf(nvx.ovmf, sizeof nvx.ovmf, "OVMF.fd");
            nvx.disk = 1;
            join_w(f, ext, L"ext5.img"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
            nvx.disk_move = 1;
            ST(!create_vm(&nvx, dirout, e8, sizeof e8), "a real manager.cfg write failure is refused: %s", e8);
            ST(strstr(e8, "manager.cfg"), "the error names the second write: %s", e8);
            join_w(f, ext, L"ext5.img");
            ST(file_exists_w(f), "second write failed: the disk is back at its source");
            join_w(f, ext, L"ext5.img.tpm");
            ST(file_exists_w(f), "second write failed: the TPM state is back at its source");
            join_w(rd, lib, L"St2nd");
            ST(!dir_exists_w(rd), "second write failed: no VM folder is left");
            list_refresh(NULL);
            ST(g_nvms == before, "the failed VM is not discoverable in the list (%d -> %d)", before, g_nvms);
            /* the same with the rollback blocked (a file at the TPM's source):
             * the folder may stay, but without vm.cfg it is not a VM */
            join_w(blk2, ext, L"ext6.img.tpm");
            wcscpy(g_st_save_hook, blk2);
            memset(&nvx, 0, sizeof nvx);
            snprintf(nvx.name, sizeof nvx.name, "St2ndB");
            nvx.os = MGR_OS_LINUX;
            snprintf(nvx.ovmf, sizeof nvx.ovmf, "OVMF.fd");
            nvx.disk = 1;
            join_w(f, ext, L"ext6.img"); w2u(f, nvx.disk_path, sizeof nvx.disk_path);
            nvx.disk_move = 1;
            ST(!create_vm(&nvx, dirout, e8, sizeof e8), "a real second-write failure with a blocked rollback is refused: %s", e8);
            ST(strstr(e8, "still at"), "the blocked rollback is reported with the destination: %s", e8);
            join_w(rd, lib, L"St2ndB");
            join_w(cfgw, rd, L"vm.cfg");
            ST(!file_exists_w(cfgw), "no vm.cfg remains: the partial VM is undiscoverable");
            list_refresh(NULL);
            ST(g_nvms == before, "still not discoverable with a blocked rollback (%d -> %d)", before, g_nvms);
            join_w(cfgw, rd, L"ext6.img.tpm");
            DeleteFileW(cfgw);
            RemoveDirectoryW(rd);
            DeleteFileW(blk2);
            g_st_save_hook[0] = 0;
            g_st_block_mgrcfg = 0;
        }
        /* the dialog: a .vbox path hides the move choice and checks Keep; a
         * real disk enables Move; snapshots beside, a differencing VDI, a
         * base with children, a read-only disk and a missing file disable
         * it with the reason; IDOK yields the right disk_move */
        {
            NewVm nvd;
            HWND nd2 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NEW), mw, new_proc, (LPARAM)&nvd);
            ST(nd2 != NULL, "new VM dialog for the move choice");
            if (nd2) ShowWindow(nd2, SW_SHOW);   /* CreateDialogParam leaves it hidden without WS_VISIBLE; children report not visible then */
            if (nd2) {
                wchar_t wv[WPATH];
                CheckRadioButton(nd2, IDC_DISK_NEW, IDC_DISK_NONE, IDC_DISK_OLD);
                SendMessageW(nd2, WM_COMMAND, MAKEWPARAM(IDC_DISK_OLD, BN_CLICKED), 0);
                join_w(wv, ext, L"box.VBOX");
                SetDlgItemTextW(nd2, IDC_DISK_PATH, wv);
                SendMessageW(nd2, WM_COMMAND, MAKEWPARAM(IDC_DISK_PATH, EN_CHANGE), 0);
                ST(!IsWindowVisible(GetDlgItem(nd2, IDC_DISK_MOVE)), ".vbox path: the move choice is hidden");
                ST(IsDlgButtonChecked(nd2, IDC_DISK_KEEP) == BST_CHECKED, ".vbox path: Keep checked (a stale Move cleared)");
                join_w(wv, ext, L"ext2b.img"); write_file_w(wv, "Y", 1);
                SetDlgItemTextW(nd2, IDC_DISK_PATH, wv);
                SendMessageW(nd2, WM_COMMAND, MAKEWPARAM(IDC_DISK_PATH, EN_CHANGE), 0);
                {
                    char dbg[MGR_PATH], dbg2[MGR_PATH];
                    get_text8(nd2, IDC_DISK_PATH, dbg, sizeof dbg);
                    w2u(wv, dbg2, sizeof dbg2);
                    ST(!strcmp(dbg, dbg2), "path read back after EN_CHANGE: [%s] vs [%s]", dbg, dbg2);
                    ST(IsDlgButtonChecked(nd2, IDC_DISK_OLD) == BST_CHECKED, "OLD radio checked in the dialog");
                    ST(GetDlgItem(nd2, IDC_DISK_MOVE) != NULL, "the move radio exists in the template");
                }
                ST(IsWindowVisible(GetDlgItem(nd2, IDC_DISK_MOVE)), "a real disk on the library's drive: Move shown");
                get_text8(nd2, IDC_DISK_MOVE_WHY, w8, sizeof w8);
                ST(IsWindowEnabled(GetDlgItem(nd2, IDC_DISK_MOVE)), "a real disk on the library's drive: Move enabled (why: %s)", w8);
                CheckDlgButton(nd2, IDC_DISK_MOVE, BST_CHECKED);
                join_w(wv, snaps, L"snap.img");
                SetDlgItemTextW(nd2, IDC_DISK_PATH, wv);
                SendMessageW(nd2, WM_COMMAND, MAKEWPARAM(IDC_DISK_PATH, EN_CHANGE), 0);
                ST(!IsWindowEnabled(GetDlgItem(nd2, IDC_DISK_MOVE)), "snapshots.cfg beside: Move disabled");
                get_text8(nd2, IDC_DISK_MOVE_WHY, w8, sizeof w8);
                ST(strstr(w8, "snapshots.cfg"), "the reason names snapshots.cfg: %s", w8);
                ST(IsDlgButtonChecked(nd2, IDC_DISK_MOVE) == BST_CHECKED, "an unavailable Move stays checked but disabled; IDOK asks for explicit Keep");
                join_w(wv, ext, L"diff.vdi");
                SetDlgItemTextW(nd2, IDC_DISK_PATH, wv);
                SendMessageW(nd2, WM_COMMAND, MAKEWPARAM(IDC_DISK_PATH, EN_CHANGE), 0);
                ST(!IsWindowEnabled(GetDlgItem(nd2, IDC_DISK_MOVE)), "a differencing VDI: Move disabled");
                get_text8(nd2, IDC_DISK_MOVE_WHY, w8, sizeof w8);
                ST(strstr(w8, "differencing"), "the reason names the differencing image: %s", w8);
                join_w(wv, ext, L"base.vdi");
                SetDlgItemTextW(nd2, IDC_DISK_PATH, wv);
                SendMessageW(nd2, WM_COMMAND, MAKEWPARAM(IDC_DISK_PATH, EN_CHANGE), 0);
                ST(!IsWindowEnabled(GetDlgItem(nd2, IDC_DISK_MOVE)), "a base with dependent children: Move disabled");
                get_text8(nd2, IDC_DISK_MOVE_WHY, w8, sizeof w8);
                ST(strstr(w8, "parent"), "the reason names the parent role: %s", w8);
                join_w(wv, ext, L"ro2.img");
                SetFileAttributesW(wv, FILE_ATTRIBUTE_READONLY);
                SetDlgItemTextW(nd2, IDC_DISK_PATH, wv);
                SendMessageW(nd2, WM_COMMAND, MAKEWPARAM(IDC_DISK_PATH, EN_CHANGE), 0);
                ST(!IsWindowEnabled(GetDlgItem(nd2, IDC_DISK_MOVE)), "a read-only disk: Move disabled");
                get_text8(nd2, IDC_DISK_MOVE_WHY, w8, sizeof w8);
                ST(strstr(w8, "read-only"), "the reason says read-only: %s", w8);
                SetFileAttributesW(wv, FILE_ATTRIBUTE_NORMAL);
                join_w(wv, badsub, L"bad.vdi");
                SetDlgItemTextW(nd2, IDC_DISK_PATH, wv);
                SendMessageW(nd2, WM_COMMAND, MAKEWPARAM(IDC_DISK_PATH, EN_CHANGE), 0);
                ST(!IsWindowEnabled(GetDlgItem(nd2, IDC_DISK_MOVE)), "a damaged VDI: Move disabled (fail closed)");
                get_text8(nd2, IDC_DISK_MOVE_WHY, w8, sizeof w8);
                ST(strstr(w8, "damaged"), "the reason says the header is damaged: %s", w8);
                SetDlgItemTextW(nd2, IDC_DISK_PATH, L"Q:\\no\\such.img");
                SendMessageW(nd2, WM_COMMAND, MAKEWPARAM(IDC_DISK_PATH, EN_CHANGE), 0);
                ST(!IsWindowEnabled(GetDlgItem(nd2, IDC_DISK_MOVE)), "a missing file: Move disabled");
                get_text8(nd2, IDC_DISK_MOVE_WHY, w8, sizeof w8);
                ST(strstr(w8, "does not exist"), "the reason says the file is missing: %s", w8);
                SetDlgItemTextW(nd2, IDC_NAME, L"StDlg");
                SendMessageW(nd2, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                ST(nvd.disk == 1 && nvd.disk_move == 0, "IDOK: disk_move = 0 when Move is unavailable (disk=%d move=%d)", nvd.disk, nvd.disk_move);
                DestroyWindow(nd2);
                HWND nd3 = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_NEW), mw, new_proc, (LPARAM)&nvd);
                if (nd3) { ShowWindow(nd3, SW_SHOW);
                    join_w(wv, ext, L"ext2b.img");
                    SetDlgItemTextW(nd3, IDC_DISK_PATH, wv);
                    CheckRadioButton(nd3, IDC_DISK_NEW, IDC_DISK_NONE, IDC_DISK_OLD);
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDC_DISK_OLD, BN_CLICKED), 0);
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDC_DISK_PATH, EN_CHANGE), 0);
                    CheckDlgButton(nd3, IDC_DISK_MOVE, BST_CHECKED);
                    SetDlgItemTextW(nd3, IDC_NAME, L"StDlg2");
                    SendMessageW(nd3, WM_COMMAND, MAKEWPARAM(IDOK, BN_CLICKED), 0);
                    ST(nvd.disk == 1 && nvd.disk_move == 1, "IDOK: disk_move = 1 for a movable disk (disk=%d move=%d)", nvd.disk, nvd.disk_move);
                    DestroyWindow(nd3);
                }
            }
        }
        /* rollback: the default TPM state held open - the disk moves, the
         * .tpm is found in use, everything goes back, the folder is gone */
        {
            wchar_t rb[WPATH], wv[WPATH];
            join_w(rb, ext, L"rb.img.tpm");
            HANDLE hold = CreateFileW(rb, GENERIC_READ, 0, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            ST(hold != INVALID_HANDLE_VALUE, "hold rb.img.tpm open to make the second move fail");
            memset(&nvx, 0, sizeof nvx);
            snprintf(nvx.name, sizeof nvx.name, "StRoll");
            nvx.os = MGR_OS_LINUX;
            snprintf(nvx.ovmf, sizeof nvx.ovmf, "OVMF.fd");
            nvx.disk = 1;
            join_w(wv, ext, L"rb.img"); w2u(wv, nvx.disk_path, sizeof nvx.disk_path);
            nvx.disk_move = 1;
            int okr = create_vm(&nvx, dirout, e8, sizeof e8);
            ST(!okr, "a failed move is refused: %s", e8);
            ST(strstr(e8, "Nothing was changed"), "the error says nothing was changed: %s", e8);
            join_w(f, ext, L"rb.img");
            ST(file_exists_w(f), "rollback: the disk is back at its source");
            join_w(rd, lib, L"StRoll");
            ST(!dir_exists_w(rd), "rollback: the VM's folder is removed");
            if (hold != INVALID_HANDLE_VALUE) CloseHandle(hold);
        }
    }
    st_labels_cmdline(mw, lib, name1, dir1);
    st_settings_refresh(mw, lib, name1, dir1);
    st_hcs(mw, lib);
    show_log(dir1);
    if (g_logdlg) { SetWindowPos(g_logdlg, NULL, 0, 0, 700, 300, SWP_NOZORDER | SWP_NOMOVE); join_w(p, lib, L"log.bmp"); ST(save_bmp(g_logdlg, p), "log picture"); }
    upd_selftest(mw, lib);
    DestroyWindow(mw);

    pump(500, NULL);   /* stand-ins told to stop get to exit */
    g_st_fail += st_reap();
    if (g_st_fail) { printf("selftest: FAIL %d of %d checks\n", g_st_fail, g_st_checks); return 1; }
    printf("selftest: PASS %d checks\n", g_st_checks);
    return 0;
}

/* ------------------------------------------------------- main */
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show)
{
    (void)prev; (void)cmdline;
    win_keep_resident();   /* runs on when the drive with it goes away (win_resident.h) */
    win_crash_note_init("vslop-manager");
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
        else if (!wcscmp(argv[i], L"--vslop-check") && i + 1 < argc) GetFullPathNameW(argv[++i], WPATH, g_vslop_check, NULL);
        else if (!wcscmp(argv[i], L"--snap-vslop") && i + 1 < argc) GetFullPathNameW(argv[++i], WPATH, g_sn_vslop, NULL);
        else if (!wcscmp(argv[i], L"--usbipd") && i + 1 < argc) GetFullPathNameW(argv[++i], WPATH, g_st_usbipd, NULL);
        else if (!wcscmp(argv[i], L"--library") && i + 1 < argc) { wchar_t f[WPATH]; GetFullPathNameW(argv[++i], WPATH, f, NULL); w2u(f, g_set.library, sizeof g_set.library); }
    }
    if (svc_op) {   /* the elevated step of Install as service / Remove service (manager_service_win.h) */
        if (dry && AttachConsole(ATTACH_PARENT_PROCESS)) { freopen("CONOUT$", "w", stdout); freopen("CONOUT$", "w", stderr); }
        g_selftest = dry != NULL;   /* a dry run asks nothing */
        return svc_op == 1 ? svc_helper_install(svc_dir, svc_sid, dry) : svc_helper_remove(svc_dir, dry);
    }
    if (!g_vslop_check[0]) wcscpy(g_vslop_check, g_vslop);
    if (st_lib) {
        wchar_t stlog[MAX_PATH];   /* CI: a runner gives a GUI program no console to print to */
        if (GetEnvironmentVariableW(L"VSLOP_SELFTEST_LOG", stlog, MAX_PATH) - 1u < MAX_PATH - 1u) {
            _wfreopen(stlog, L"w", stdout);
            setvbuf(stdout, NULL, _IONBF, 0);
        } else if (AttachConsole(ATTACH_PARENT_PROCESS)) { freopen("CONOUT$", "w", stdout); freopen("CONOUT$", "w", stderr); }
        g_selftest = 1;
        SetUnhandledExceptionFilter(st_crashed);
        HANDLE wd = CreateThread(NULL, 0, st_watchdog, NULL, 0, NULL);
        if (wd) CloseHandle(wd);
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
    if (!mw) { MessageBoxW(NULL, L"Cannot create the main window.", L"VirtualSlop VM Manager", MB_ICONERROR); return 1; }
    scan_library();
    reattach_all();
    list_refresh(NULL);
    ShowWindow(mw, show);
    SetFocus(g_list);
    upd_start(mw);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (g_logdlg && IsDialogMessageW(g_logdlg, &msg)) continue;
        if (IsDialogMessageW(mw, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
