/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vslop-manager: operations on one VM (0.4) - the VM list's right-click
 * menu, Save state, Clone..., and Settings > Storage's Size.... Each one
 * runs vslop.exe (`vslop stop DIR --save`, `vslop clone DIR NEWNAME`,
 * `vslop -resize FILE SIZE`): the checks and the work are vslop's, the
 * manager shows the question, the progress and the answer.
 *
 * Inputs: the names and sizes the user types (passed as arguments,
 * vslop checks them), vslop.exe's output (shown as text; a progress line
 * is parsed only for its number, bounded), and a disk image's first 512
 * bytes (its size, shown; a file the user opened, read bounded).
 * Included once, by manager_win.c (after manager_snap_win.h). */
#ifndef VSLOP_MANAGER_VMOPS_WIN_H
#define VSLOP_MANAGER_VMOPS_WIN_H

#define WM_APP_VMOPDONE (WM_APP + 8)    /* lParam: VoJob *, Save state finished */
#define WM_APP_CLPROG   (WM_APP + 9)    /* wParam: percent; lParam: a malloc'd line or NULL */
#define WM_APP_CLDONE   (WM_APP + 10)   /* lParam: VoJob *, the clone finished */

static wchar_t g_vo_cmd[8192];   /* the last command (--selftest) */

/* the vslop.exe these run: the Snapshots window's (--selftest: --snap-vslop) */
static const wchar_t *vo_vslop(void) { return g_sn_vslop[0] ? g_sn_vslop : g_vslop; }

typedef struct {
    HWND to;                  /* gets the progress and the end */
    HANDLE proc, rd;          /* the running vslop.exe and its output */
    wchar_t dir[WPATH];       /* the VM */
    char out[8192];           /* its output (the end of it) */
    long code;
    volatile LONG cancel;
} VoJob;

/* start vslop.exe with ARGS (args[0] is the program), its output to j->rd */
static int vo_spawn(VoJob *j, const char *const *args, int n, char *err, size_t errn)
{
    char exe8[WPATH];
    const char *a[12];
    w2u(vo_vslop(), exe8, sizeof exe8);
    a[0] = exe8;
    for (int i = 1; i < n && i < 12; i++) a[i] = args[i];
    if (!build_cmdline(a, n < 12 ? n : 12, g_vo_cmd, 8192)) return snprintf(err, errn, "The command line is too long."), 0;
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    HANDLE wr;
    if (!CreatePipe(&j->rd, &wr, &sa, 0)) return snprintf(err, errn, "Cannot make a pipe (error %lu).", GetLastError()), 0;
    SetHandleInformation(j->rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    PROCESS_INFORMATION pi;
    wchar_t cmd[8192];
    wcscpy(cmd, g_vo_cmd);
    if (!spawn_with(vo_vslop(), cmd, CREATE_NO_WINDOW, NULL, NULL, &si, &wr, 1, &pi)) {
        snprintf(err, errn, "Cannot run vslop.exe (error %lu).", GetLastError());
        CloseHandle(j->rd); CloseHandle(wr);
        return 0;
    }
    CloseHandle(wr);
    CloseHandle(pi.hThread);
    j->proc = pi.hProcess;
    return 1;
}

/* "copying NAME: N%" (and an import's "checking NAME: N%") -> N, else -1 */
static int vo_percent(const char *ln)
{
    if (strncmp(ln, "copying ", 8) && strncmp(ln, "checking ", 9) && strncmp(ln, "exporting ", 10)) return -1;
    const char *e = strrchr(ln, '%'), *p = e;
    if (!e) return -1;
    while (p > ln && p[-1] >= '0' && p[-1] <= '9' && e - p < 3) p--;
    if (p == e || (p[-1] != ' ' && p[-1] != '(')) return -1;   /* "copying x: 40%", "exporting x: 1 MB of 2 MB (50%)" */
    int v = atoi(p);
    return v >= 0 && v <= 100 ? v : -1;
}

/* the worker: read the output, a line at a time (progress to j->to), until
 * vslop.exe ends; then DONE to j->to */
static DWORD WINAPI vo_reader(LPVOID p, UINT done)
{
    VoJob *j = (VoJob *)p;
    size_t o = 0;
    char line[600];
    size_t ln = 0;
    for (;;) {
        char b[512];
        DWORD n = 0;
        if (!ReadFile(j->rd, b, sizeof b, &n, NULL) || !n) break;
        for (DWORD i = 0; i < n; i++) {
            char c = b[i];
            if (c == '\r') continue;
            if (o + 1 < sizeof j->out) j->out[o++] = c, j->out[o] = 0;
            if (c != '\n') { if (ln + 1 < sizeof line) line[ln++] = c; continue; }
            line[ln] = 0;
            ln = 0;
            int pct = vo_percent(line);
            char *copy = (char *)malloc(strlen(line) + 1);
            if (copy) strcpy(copy, line);
            if (!PostMessageW(j->to, WM_APP_CLPROG, (WPARAM)(pct < 0 ? 101 : pct), (LPARAM)copy)) free(copy);
        }
    }
    CloseHandle(j->rd);
    WaitForSingleObject(j->proc, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(j->proc, &code);
    j->code = (long)code;
    PostMessageW(j->to, done, 0, (LPARAM)j);
    return 0;
}
static DWORD WINAPI vo_save_reader(LPVOID p) { return vo_reader(p, WM_APP_VMOPDONE); }
static DWORD WINAPI vo_clone_reader(LPVOID p) { return vo_reader(p, WM_APP_CLDONE); }

/* vslop's messages for a box: the "vslop: ", "vslop clone: ", "vslop import: " and "vslop export: " prefixes dropped */
static void vo_tidy(const char *in, char *out, size_t n)
{
    size_t k = 0;
    for (const char *p = in; *p && k + 1 < n; ) {
        if (!strncmp(p, "vslop clone: ", 13)) { p += 13; continue; }
        if (!strncmp(p, "vslop import: ", 14)) { p += 14; continue; }
        if (!strncmp(p, "vslop export: ", 14)) { p += 14; continue; }
        if (!strncmp(p, "vslop: ", 7)) { p += 7; continue; }
        out[k++] = *p++;
    }
    out[k] = 0;
}

/* ------------------------------------------------------------ Save state */
static int g_vo_saving;   /* a Save state runs (one at a time) */
static void do_savestate(void)
{
    int i = selected(), r = i >= 0 ? run_find(g_vms[i].dir) : -1;
    if (r < 0 || g_run[r].stopping || g_vo_saving) return;
    MgrEngineUi eu;
    vm_engine_ui(i, &eu);
    if (!eu.on[MUI_SAVESTATE]) { ask(g_main, MB_OK | MB_ICONINFORMATION, "Save state: %s.", eu.why[MUI_SAVESTATE]); return; }
    char dir8[WPATH], lib8[WPATH], err[600];
    w2u(g_vms[i].dir, dir8, sizeof dir8);
    snprintf(lib8, sizeof lib8, "%s", g_set.library);
    const char *a[] = { "", "stop", dir8, "--save", "--library", lib8 };
    VoJob *j = (VoJob *)calloc(1, sizeof *j);
    if (!j) return;
    j->to = g_main;
    wcscpy(j->dir, g_vms[i].dir);
    if (!vo_spawn(j, a, lib8[0] ? 6 : 4, err, sizeof err)) { free(j); ask(g_main, MB_OK | MB_ICONERROR, "%s", err); return; }
    g_vo_saving = 1;
    g_run[r].stopping = 1;   /* no second stop meanwhile; on_exited() ends it */
    set_state_text(g_vms[i].dir, L"saving the state");
    HANDLE th = CreateThread(NULL, 0, vo_save_reader, j, 0, NULL);
    if (th) CloseHandle(th);
    else vo_save_reader(j);
}
static void vo_save_done(VoJob *j)
{
    g_vo_saving = 0;
    char msg[8192];
    vo_tidy(j->out, msg, sizeof msg);
    if (g_selftest) say("save state: exit %ld: %s", j->code, msg);
    int r = run_find(j->dir);
    if (j->code != 0) {
        if (r >= 0) { g_run[r].stopping = 0; set_state_text(j->dir, L"running"); }
        ask(g_main, MB_OK | MB_ICONWARNING, "The state was not saved; the VM runs on.\n\n%s", msg[0] ? msg : "vslop stop --save failed.");
    }
    CloseHandle(j->proc);
    free(j);
}

/* ------------------------------------------------------------ Clone */
typedef struct { const VmItem *it; VoJob *job; char name[MGR_NAME], snap[104]; int done; long code; char msg[8192]; } VoClone;
static VoClone g_vc;
/* the plain files of dir, then dir; a linked clone's Snapshots folder
 * (sub) too, one level; other folders and links are left alone */
static void vo_rm_plain(const wchar_t *dir, int sub)
{
    wchar_t pat[WPATH], f[WPATH];
    join_w(pat, dir, L"*");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {   /* vslop made only plain files there, and Snapshots for a linked clone */
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            join_w(f, dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (sub && !_wcsicmp(fd.cFileName, L"Snapshots")) vo_rm_plain(f, 0);
                continue;
            }
            SetFileAttributesW(f, FILE_ATTRIBUTE_NORMAL);
            DeleteFileW(f);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}
static void vo_clone_leftover(void)   /* a cancelled clone's ".NAME.clone" folder: its files, then itself */
{
    wchar_t lib[WPATH], tn[MGR_NAME + 16], tmp[WPATH];
    char t8[MGR_NAME + 16];
    snprintf(t8, sizeof t8, ".%s.clone", g_vc.name);
    if (!u2w(g_set.library, lib, WPATH) || !lib[0] || !u2w(t8, tn, MGR_NAME + 16)) return;
    join_w(tmp, lib, tn);
    vo_rm_plain(tmp, 1);
}
static void vo_clone_start(HWND d)
{
    char n[MGR_NAME * 3], why[600], dir8[WPATH], lib8[WPATH], err[600];
    get_text8(d, IDC_CL_NAME, n, sizeof n);
    if (!mgr_name_ok(n, why, sizeof why)) { ask(d, MB_OK | MB_ICONWARNING, "\"%s\": %s", n, why); return; }
    snprintf(g_vc.name, sizeof g_vc.name, "%s", n);
    w2u(g_vc.it->dir, dir8, sizeof dir8);
    snprintf(lib8, sizeof lib8, "%s", g_set.library);
    g_vc.snap[0] = 0;
    if (IsDlgButtonChecked(d, IDC_CL_LINKED) == BST_CHECKED) {
        int sel = (int)SendDlgItemMessageW(d, IDC_CL_SNAP, CB_GETCURSEL, 0, 0);
        wchar_t sw[104];
        if (sel < 0 || SendDlgItemMessageW(d, IDC_CL_SNAP, CB_GETLBTEXTLEN, (WPARAM)sel, 0) >= 104 ||
            SendDlgItemMessageW(d, IDC_CL_SNAP, CB_GETLBTEXT, (WPARAM)sel, (LPARAM)sw) <= 0 || !w2u(sw, g_vc.snap, sizeof g_vc.snap)) {
            ask(d, MB_OK | MB_ICONWARNING, "Choose the snapshot the linked clone builds on.");
            return;
        }
    }
    const char *a[] = { "", "clone", dir8, g_vc.name, "--linked", g_vc.snap, "--library", lib8 };
    const char *b[] = { "", "clone", dir8, g_vc.name, "--library", lib8 };
    VoJob *j = (VoJob *)calloc(1, sizeof *j);
    if (!j) return;
    j->to = d;
    int ok = g_vc.snap[0] ? vo_spawn(j, a, lib8[0] ? 8 : 6, err, sizeof err) : vo_spawn(j, b, lib8[0] ? 6 : 4, err, sizeof err);
    if (!ok) { free(j); ask(d, MB_OK | MB_ICONERROR, "%s", err); return; }
    g_vc.job = j;
    EnableWindow(GetDlgItem(d, IDC_CL_NAME), FALSE);
    EnableWindow(GetDlgItem(d, IDC_CL_LINKED), FALSE);
    EnableWindow(GetDlgItem(d, IDC_CL_SNAP), FALSE);
    EnableWindow(GetDlgItem(d, IDOK), FALSE);
    SetDlgItemTextW(d, IDC_CL_STATUS, L"Checking the disks and the free space...");
    HANDLE th = CreateThread(NULL, 0, vo_clone_reader, j, 0, NULL);
    if (th) CloseHandle(th);
    else vo_clone_reader(j);
}
static INT_PTR CALLBACK vo_clone_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_INITDIALOG: {
        char n[MGR_NAME + 16];
        snprintf(n, sizeof n, "%.*s copy", MGR_NAME - 8, g_vc.it->vm.name[0] ? g_vc.it->vm.name : g_vc.it->dir8);
        set_text8(d, IDC_CL_NAME, n);
        SendDlgItemMessageW(d, IDC_CL_NAME, EM_LIMITTEXT, MGR_NAME - 1, 0);
        SendDlgItemMessageW(d, IDC_CL_PROGRESS, PBM_SETRANGE32, 0, 100);
        /* Linked clone: offered when the VM has snapshots (not its saved
         * state, which the next start uses up); the current one first */
        static SnList sl;
        sn_load(g_vc.it, &sl);
        int cur = -1;
        for (int i = 0; sl.have && !sl.pending && i < sl.n; i++) {
            wchar_t sw[104];
            if (!sl.s[i].name[0] || !strcmp(sl.s[i].name, MGR_SAVED_NAME) || !u2w(sl.s[i].name, sw, 104)) continue;
            int at = (int)SendDlgItemMessageW(d, IDC_CL_SNAP, CB_ADDSTRING, 0, (LPARAM)sw);
            if (sl.s[i].id == sl.current) cur = at;
        }
        int nsn = (int)SendDlgItemMessageW(d, IDC_CL_SNAP, CB_GETCOUNT, 0, 0);
        SendDlgItemMessageW(d, IDC_CL_SNAP, CB_SETCURSEL, cur >= 0 ? (WPARAM)cur : 0, 0);
        EnableWindow(GetDlgItem(d, IDC_CL_LINKED), nsn > 0);
        EnableWindow(GetDlgItem(d, IDC_CL_SNAP), FALSE);
        return TRUE;
    }
    case WM_APP_CLPROG: {
        char *ln = (char *)l;
        if (w <= 100) SendDlgItemMessageW(d, IDC_CL_PROGRESS, PBM_SETPOS, w, 0);
        if (ln && ln[0]) { char t[600]; vo_tidy(ln, t, sizeof t); set_text8(d, IDC_CL_STATUS, t); }
        free(ln);
        return TRUE;
    }
    case WM_APP_CLDONE: {
        VoJob *j = (VoJob *)l;
        g_vc.code = j->cancel ? -2 : j->code;
        vo_tidy(j->out, g_vc.msg, sizeof g_vc.msg);
        CloseHandle(j->proc);
        free(j);
        g_vc.job = NULL;
        g_vc.done = 1;
        if (g_vc.code == -2) vo_clone_leftover();
        EndDialog(d, g_vc.code == 0 ? IDOK : IDCANCEL);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDOK && !g_vc.job) { vo_clone_start(d); return TRUE; }
        if (LOWORD(w) == IDC_CL_LINKED && !g_vc.job) {
            EnableWindow(GetDlgItem(d, IDC_CL_SNAP), IsDlgButtonChecked(d, IDC_CL_LINKED) == BST_CHECKED);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) {
            if (!g_vc.job) { EndDialog(d, IDCANCEL); return TRUE; }
            if (g_selftest || ask(d, MB_YESNO | MB_ICONQUESTION, "Stop the copy? What was copied so far is deleted.") == IDYES) {
                InterlockedExchange(&g_vc.job->cancel, 1);
                TerminateProcess(g_vc.job->proc, 1);   /* WM_APP_CLDONE follows */
                SetDlgItemTextW(d, IDC_CL_STATUS, L"Stopping...");
            }
            return TRUE;
        }
        break;
    }
    return FALSE;
}
static void do_clone(void)
{
    int i = selected();
    if (i < 0 || !g_vms[i].ok || sn_running(&g_vms[i])) return;
    memset(&g_vc, 0, sizeof g_vc);
    static VmItem copy;   /* g_vms is read again by list_refresh() meanwhile */
    copy = g_vms[i];
    g_vc.it = &copy;
    DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_CLONE), g_main, vo_clone_proc, 0);
    if (!g_vc.done) return;
    if (g_vc.code == 0) {
        wchar_t lib[WPATH], nw[MGR_NAME], dst[WPATH];
        u2w(g_set.library, lib, WPATH);
        u2w(g_vc.name, nw, MGR_NAME);
        join_w(dst, lib, nw);
        list_refresh(dst);
        SetDlgItemTextW(g_main, IDC_STATUS, L"Cloned.");
        const char *tn = strstr(g_vc.msg, "the TPM's state is not copied");   /* vslop clone's note (src/ctl/vmlib.c) */
        if (tn) ask(g_main, MB_OK | MB_ICONINFORMATION, "Cloned. Note: %s", tn);
    } else if (g_vc.code != -2) {
        ask(g_main, MB_OK | MB_ICONWARNING, "The VM was not cloned.\n\n%s", g_vc.msg[0] ? g_vc.msg : "vslop clone failed.");
    }
}

#include "manager_disk.h"
/* ------------------------------------------------------------ Size... */
/* a disk image's size for the dialog: a VDI's virtual size, else the file's */
static unsigned long long vo_disk_size(const wchar_t *path)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    unsigned char b[0x180];
    DWORD got = 0;
    LARGE_INTEGER sz;
    unsigned long long v = GetFileSizeEx(h, &sz) ? (unsigned long long)sz.QuadPart : 0;
    if (ReadFile(h, b, sizeof b, &got, NULL) && got == sizeof b && b[0x40] == 0x7F && b[0x41] == 0x10 && b[0x42] == 0xDA && b[0x43] == 0xBE) {
        v = 0;
        for (int k = 7; k >= 0; k--) v = v << 8 | b[0x170 + k];
    }
    CloseHandle(h);
    return v;
}
typedef struct { wchar_t path[WPATH]; unsigned long long now; unsigned gb; } VoSize;
static INT_PTR CALLBACK vo_size_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    static VoSize *s;
    switch (m) {
    case WM_INITDIALOG: {
        s = (VoSize *)l;
        wchar_t t[WPATH + 80];
        const wchar_t *base = wcsrchr(s->path, L'\\');
        _snwprintf(t, WPATH + 79, L"%ls: %.1f GB now.", base ? base + 1 : s->path, (double)s->now / (1024.0 * 1024 * 1024));
        t[WPATH + 79] = 0;
        SetDlgItemTextW(d, IDC_DS_NOW, t);
        SetDlgItemInt(d, IDC_DS_GB, (UINT)((s->now >> 30) + 1 + ((s->now >> 30) + 1) / 2), FALSE);
        SendDlgItemMessageW(d, IDC_DS_GB, EM_LIMITTEXT, 5, 0);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            BOOL ok = FALSE;
            UINT gb = GetDlgItemInt(d, IDC_DS_GB, &ok, FALSE);
            if (!ok || !gb || gb > 16384 || ((unsigned long long)gb << 30) <= s->now) {
                ask(d, MB_OK | MB_ICONWARNING, "Give a size larger than now, at most 16384 GB.");
                return TRUE;
            }
            s->gb = gb;
            EndDialog(d, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(d, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}
/* Settings > Storage > Size...: FILE (as vm.cfg names it) of the VM at
 * vmdir8, made larger by vslop -resize at once (not on the dialog's OK:
 * an image cannot be made smaller again); while the VM runs, by the VM
 * itself (`disk grow` on its control pipe) */
static void disk_size_dialog_run(HWND d, const wchar_t *path, unsigned gb);
static int mgd_grow_ask(const VmItem *it, const char *file, MgdGrow *g, char *why, size_t n, DWORD wait);   /* manager_disk_win.h */
static void mgd_grow_run(HWND d, const VmItem *it, const MgdGrow *g, unsigned gb);
static void disk_size_dialog(HWND d, const VmItem *it, const char *file)
{
    char full[MGR_PATH];
    VoSize s;
    memset(&s, 0, sizeof s);
    if (sn_running(it)) {
        MgdGrow g;
        char why[1400];
        if (!mgd_grow_ask(it, file, &g, why, sizeof why, 5000)) { ask(d, MB_OK | MB_ICONINFORMATION, "%s", why[0] ? why : "The VM did not answer: try again."); return; }
        if (!g.grow) { ask(d, MB_OK | MB_ICONINFORMATION, "%s: %s.", g.name, g.why[0] ? g.why : "its size cannot change while the VM runs"); return; }
        u2w(g.name, s.path, WPATH);
        s.now = g.mb << 20;
        if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_DISKSIZE), d, vo_size_proc, (LPARAM)&s) == IDOK) mgd_grow_run(d, it, &g, s.gb);
        return;
    }
    if (!full_path8(it->dir8, file, full, sizeof full) || !u2w(full, s.path, WPATH)) { ask(d, MB_OK | MB_ICONERROR, "The path is too long."); return; }
    if (!file_exists_w(s.path)) { ask(d, MB_OK | MB_ICONWARNING, "%s does not exist.", full); return; }
    s.now = vo_disk_size(s.path);
    if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_DISKSIZE), d, vo_size_proc, (LPARAM)&s) != IDOK) return;
    disk_size_dialog_run(d, s.path, s.gb);
}
static void disk_size_dialog_run(HWND d, const wchar_t *path, unsigned gb)
{
    char full[MGR_PATH], arg[16], out[8192], msg[8192];
    w2u(path, full, sizeof full);
    snprintf(arg, sizeof arg, "%uG", gb);
    char exe8[WPATH];
    w2u(vo_vslop(), exe8, sizeof exe8);
    const char *a[] = { exe8, "-resize", full, arg };
    if (!build_cmdline(a, 4, g_vo_cmd, 8192)) return;
    wchar_t cmd[8192];
    wcscpy(cmd, g_vo_cmd);
    /* off the UI thread (0.6.1): a raw image on a drive without sparse
     * files is written out to its new size, which takes minutes */
    char text[120];
    snprintf(text, sizeof text, "Making the disk larger (%u GB)...", gb);
    long code = mgr_job_run(d, vo_vslop(), cmd, text, out, sizeof out);
    if (code == MGR_JOB_CANCELLED) {   /* -resize is safe to stop at any point (disk_resize.h) */
        if (g_selftest) say("resize: cancelled");
        ask(d, MB_OK | MB_ICONINFORMATION, "Stopped. The disk is whole, at its old size or the new one; Size... again finishes the change.");
        return;
    }
    vo_tidy(out, msg, sizeof msg);
    if (g_selftest) say("resize: exit %ld: %s", code, msg);
    ask(d, MB_OK | (code == 0 ? MB_ICONINFORMATION : MB_ICONWARNING), "%s", msg[0] ? msg : code == 0 ? "Done." : "vslop -resize failed.");
}

/* ------------------------------------------------------------ the menu */
#include "manager_disk_win.h"   /* Attach disk... / Detach disk... (0.6) */
#include "manager_cpu_win.h"    /* a running VM's CPUs and CPU limit (0.7) */
#include "manager_mem_win.h"    /* a running VM's memory (0.7) */
static int vo_saved_dir(const wchar_t *dir);
static void do_export(void);   /* manager_ovx_win.h */
static void do_vm_menu(void)
{
    int i = selected();
    if (i < 0) return;
    int r = run_find(g_vms[i].dir), up = sn_running(&g_vms[i]);
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | (up || !g_vms[i].ok ? MF_GRAYED : 0), IDM_VM_START, vo_saved_dir(g_vms[i].dir) ? L"&Start (resume the saved state)" : L"&Start");
    AppendMenuW(m, MF_STRING | (g_vms[i].ok ? 0 : MF_GRAYED), IDM_VM_SETTINGS, L"S&ettings...");
    MgrEngineUi eu;   /* the engine's limits, with its reason in the item (manager_engine.h) */
    vm_engine_ui(i, &eu);
    wchar_t snt[200], svt[200];
    if (eu.on[MUI_SNAPSHOTS]) wcscpy(snt, L"Snaps&hots..."); else { _snwprintf(snt, 199, L"Snaps&hots... (%hs)", eu.why[MUI_SNAPSHOTS]); snt[199] = 0; }
    if (eu.on[MUI_SAVESTATE]) wcscpy(svt, L"Sa&ve state and power off"); else { _snwprintf(svt, 199, L"Sa&ve state (%hs)", eu.why[MUI_SAVESTATE]); svt[199] = 0; }
    AppendMenuW(m, MF_STRING | (g_vms[i].ok && (eu.on[MUI_SNAPSHOTS] || vm_has_snaps(g_vms[i].dir)) ? 0 : MF_GRAYED), IDM_VM_SNAPS, snt);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (r >= 0 && !g_run[r].stopping ? 0 : MF_GRAYED), IDM_VM_PAUSE, r >= 0 && g_run[r].paused ? L"&Resume" : L"&Pause");
    AppendMenuW(m, MF_STRING | (r >= 0 && !g_run[r].stopping && !g_vo_saving && eu.on[MUI_SAVESTATE] ? 0 : MF_GRAYED), IDM_VM_SAVE, svt);
    wchar_t dat[200], ddt[200];   /* attaching while it runs: not every engine */
    if (eu.on[MUI_DISK_HOTPLUG]) { wcscpy(dat, L"Attach &disk..."); wcscpy(ddt, L"De&tach disk..."); }
    else {
        _snwprintf(dat, 199, L"Attach &disk... (%hs)", eu.why[MUI_DISK_HOTPLUG]); dat[199] = 0;
        _snwprintf(ddt, 199, L"De&tach disk... (%hs)", eu.why[MUI_DISK_HOTPLUG]); ddt[199] = 0;
    }
    AppendMenuW(m, MF_STRING | (r >= 0 && !g_run[r].stopping && eu.on[MUI_DISK_HOTPLUG] ? 0 : MF_GRAYED), IDM_VM_DISK_ATTACH, dat);
    AppendMenuW(m, MF_STRING | (r >= 0 && !g_run[r].stopping && eu.on[MUI_DISK_HOTPLUG] ? 0 : MF_GRAYED), IDM_VM_DISK_DETACH, ddt);
    wchar_t cpt[200];
    if (eu.on[MUI_CPU_LIMIT]) wcscpy(cpt, L"CP&Us..."); else { _snwprintf(cpt, 199, L"CP&Us... (%hs)", eu.why[MUI_CPU_LIMIT]); cpt[199] = 0; }
    AppendMenuW(m, MF_STRING | (up && eu.on[MUI_CPU_LIMIT] ? 0 : MF_GRAYED), IDM_VM_CPUS, cpt);
    if (eu.on[MUI_MEMORY]) wcscpy(cpt, L"&Memory..."); else { _snwprintf(cpt, 199, L"&Memory... (%hs)", eu.why[MUI_MEMORY]); cpt[199] = 0; }
    AppendMenuW(m, MF_STRING | (up && eu.on[MUI_MEMORY] ? 0 : MF_GRAYED), IDM_VM_MEMORY, cpt);
    AppendMenuW(m, MF_STRING | (!up && g_vms[i].ok ? 0 : MF_GRAYED), IDM_VM_CLONE, L"&Clone...");
    AppendMenuW(m, MF_STRING | (!up && g_vms[i].ok ? 0 : MF_GRAYED), IDM_VM_EXPORT, L"E&xport as appliance (OVA)...");
    AppendMenuW(m, MF_STRING | (g_vms[i].ok ? 0 : MF_GRAYED), IDM_VM_CMDLINE, L"Show command &line...");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (up ? MF_GRAYED : 0), IDM_VM_DELETE, L"&Delete...");
    SetMenuDefaultItem(m, IDM_VM_SETTINGS, FALSE);
    POINT pt;
    GetCursorPos(&pt);
    int c = (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_main, NULL);
    DestroyMenu(m);
    switch (c) {
    case IDM_VM_START: do_start(); break;
    case IDM_VM_SETTINGS: do_settings(); break;
    case IDM_VM_SNAPS: do_snapshots(); break;
    case IDM_VM_SAVE: do_savestate(); break;
    case IDM_VM_PAUSE: do_pause(); break;
    case IDM_VM_DISK_ATTACH: do_disk_attach(); break;
    case IDM_VM_DISK_DETACH: do_disk_detach(); break;
    case IDM_VM_CPUS: do_cpus(); break;
    case IDM_VM_MEMORY: do_memory(); break;
    case IDM_VM_CLONE: do_clone(); break;
    case IDM_VM_EXPORT: do_export(); break;
    case IDM_VM_CMDLINE: do_cmdline(); break;
    case IDM_VM_DELETE: do_delete(); break;
    default: break;
    }
}

#endif /* VSLOP_MANAGER_VMOPS_WIN_H */
