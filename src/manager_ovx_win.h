/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vslop-manager: a VM's Export... (0.7.0), the counterpart of Import >
 * Appliance (manager_ova_win.h). vslop.exe does the work: `vslop export
 * FOLDER FILE.ova --dry-run` says what the appliance will hold, the
 * commands that convert the VM's own disks by hand for QEMU, VirtualBox
 * and VMware, and what does not travel (a TPM's state, snapshots, a saved
 * state); `vslop export FOLDER FILE.ova [--force]` writes it (disk/
 * ova_export.h, ctl/vmlib.c). The manager asks for the file (Save As,
 * which asks before replacing one: then --force), shows the summary, a
 * progress bar from vslop's "exporting NAME: ... (N%)" lines and the
 * answer; the window keeps painting (the dry run under mgr_job_run(), the
 * export read by a worker thread).
 *
 * Inputs: the VM is the user's own, the file the user's choice; vslop.exe's
 * output (names through term_filter()) is shown as text, its progress lines
 * parsed for a number. Cancel stops vslop.exe and removes its temporary
 * file, ".NAME.ova.part" beside the appliance (a plain file only).
 * Included once, by manager_win.c (after manager_ova_win.h). */
#ifndef VSLOP_MANAGER_OVX_WIN_H
#define VSLOP_MANAGER_OVX_WIN_H

#define WM_APP_OVXDONE (WM_APP + 13)   /* lParam: VoJob *, the export finished */

typedef struct {
    char dir8[WPATH];         /* the VM's folder */
    char file8[WPATH];        /* the appliance */
    int force;                /* the user agreed to replace it */
    char summary[8192];       /* vslop export --dry-run's output */
    VoJob *job;
    int done;
    long code;                /* 0 ok, -2 cancelled */
    char msg[8192];
} OvxExp;
static OvxExp g_ox;

/* vslop export's arguments (a[0] left for vslop.exe); their count */
static int ovx_args(const char **a, int dry, char *lib8, size_t libn)
{
    snprintf(lib8, libn, "%s", g_set.library);
    int n = 0;
    a[n++] = "";
    a[n++] = "export";
    a[n++] = g_ox.dir8;
    a[n++] = g_ox.file8;
    if (dry) a[n++] = "--dry-run";
    else if (g_ox.force) a[n++] = "--force";
    if (lib8[0]) { a[n++] = "--library"; a[n++] = lib8; }
    return n;
}

/* vslop export --dry-run (on a worker, with a Cancel window over owner):
 * its exit code (MGR_JOB_CANCELLED), its output in out */
static long ovx_dry_run(HWND owner, char *out, size_t outn)
{
    char exe8[WPATH], lib8[WPATH];
    const char *a[8];
    int n = ovx_args(a, 1, lib8, sizeof lib8);
    w2u(vo_vslop(), exe8, sizeof exe8);
    a[0] = exe8;
    if (!build_cmdline(a, n, g_vo_cmd, 8192)) { snprintf(out, outn, "The command line is too long."); return -1; }
    wchar_t cmd[8192];
    wcscpy(cmd, g_vo_cmd);
    return mgr_job_run(owner, vo_vslop(), cmd, "Reading the VM's disks...", out, outn);
}

static DWORD WINAPI vo_ovx_reader(LPVOID p) { return vo_reader(p, WM_APP_OVXDONE); }

static void ovx_leftover(void)   /* a cancelled export's ".NAME.ova.part" beside the appliance */
{
    wchar_t f[WPATH], t[WPATH];
    if (!u2w(g_ox.file8, f, WPATH)) return;
    wchar_t *b = f;
    for (wchar_t *p = f; *p; p++) if (*p == L'\\' || *p == L'/') b = p + 1;
    if (wcslen(f) + 8 >= WPATH) return;
    swprintf(t, WPATH, L"%.*ls.%ls.part", (int)(b - f), f, b);
    DWORD at = GetFileAttributesW(t);
    if (at == INVALID_FILE_ATTRIBUTES || (at & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) return;
    for (int i = 0; i < 20 && !DeleteFileW(t) && GetLastError() == ERROR_SHARING_VIOLATION; i++) Sleep(100);   /* vslop.exe's handle closing */
}

static void ovx_start(HWND d)
{
    char lib8[WPATH], err[600];
    const char *a[8];
    int k = ovx_args(a, 0, lib8, sizeof lib8);
    VoJob *j = (VoJob *)calloc(1, sizeof *j);
    if (!j) return;
    j->to = d;
    if (!vo_spawn(j, a, k, err, sizeof err)) { free(j); ask(d, MB_OK | MB_ICONERROR, "%s", err); return; }
    g_ox.job = j;
    EnableWindow(GetDlgItem(d, IDOK), FALSE);
    SetDlgItemTextW(d, IDC_OVX_STATUS, L"Exporting...");
    HANDLE th = CreateThread(NULL, 0, vo_ovx_reader, j, 0, NULL);
    if (th) CloseHandle(th);
    else vo_ovx_reader(j);
}

static INT_PTR CALLBACK ovx_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_INITDIALOG: {
        static char t[sizeof g_ox.summary * 2];
        ova_crlf(g_ox.summary, t, sizeof t);
        set_text8(d, IDC_OVX_SUMMARY, t);
        SendDlgItemMessageW(d, IDC_OVX_PROGRESS, PBM_SETRANGE32, 0, 100);
        SetFocus(GetDlgItem(d, IDOK));   /* not the summary, whose text would show selected */
        return FALSE;
    }
    case WM_APP_CLPROG: {
        char *ln = (char *)l;
        if (w <= 100) SendDlgItemMessageW(d, IDC_OVX_PROGRESS, PBM_SETPOS, w, 0);
        if (ln && ln[0]) { char t[600]; vo_tidy(ln, t, sizeof t); set_text8(d, IDC_OVX_STATUS, t); }
        free(ln);
        return TRUE;
    }
    case WM_APP_OVXDONE: {
        VoJob *j = (VoJob *)l;
        g_ox.code = j->cancel ? -2 : j->code;
        vo_tidy(j->out, g_ox.msg, sizeof g_ox.msg);
        CloseHandle(j->proc);
        free(j);
        g_ox.job = NULL;
        g_ox.done = 1;
        if (g_ox.code == -2) ovx_leftover();
        EndDialog(d, g_ox.code == 0 ? IDOK : IDCANCEL);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDOK && !g_ox.job) { ovx_start(d); return TRUE; }
        if (LOWORD(w) == IDCANCEL) {
            if (!g_ox.job) { EndDialog(d, IDCANCEL); return TRUE; }
            if (g_selftest || ask(d, MB_YESNO | MB_ICONQUESTION, "Stop the export? The unfinished file is deleted.") == IDYES) {
                InterlockedExchange(&g_ox.job->cancel, 1);
                TerminateProcess(g_ox.job->proc, 1);   /* WM_APP_OVXDONE follows */
                SetDlgItemTextW(d, IDC_OVX_STATUS, L"Stopping...");
            }
            return TRUE;
        }
        break;
    }
    return FALSE;
}

/* the dry run, its summary, the export of the VM in folder dir8 to file8.
 * 1 = the appliance is written */
static int ovx_export_file(const char *dir8, const char *file8, int force)
{
    static char out[8192], msg[8192];
    memset(&g_ox, 0, sizeof g_ox);
    snprintf(g_ox.dir8, sizeof g_ox.dir8, "%s", dir8);
    snprintf(g_ox.file8, sizeof g_ox.file8, "%s", file8);
    g_ox.force = force;
    long code = ovx_dry_run(g_main, out, sizeof out);
    if (code == MGR_JOB_CANCELLED) return 0;
    if (code != 0) {
        vo_tidy(out, msg, sizeof msg);
        ask(g_main, MB_OK | MB_ICONWARNING, "The VM cannot be exported.\n\n%s", msg[0] ? msg : "vslop export failed.");
        return 0;
    }
    snprintf(g_ox.summary, sizeof g_ox.summary, "%s", out);
    DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_OVX), g_main, ovx_proc, 0);
    if (!g_ox.done) return 0;
    if (g_ox.code != 0) {
        if (g_ox.code != -2) ask(g_main, MB_OK | MB_ICONWARNING, "The VM was not exported.\n\n%s", g_ox.msg[0] ? g_ox.msg : "vslop export failed.");
        return 0;
    }
    SetDlgItemTextW(g_main, IDC_STATUS, L"Exported.");
    return 1;
}

static void do_export(void)
{
    int i = selected();
    if (i < 0 || !g_vms[i].ok || sn_running(&g_vms[i])) return;
    wchar_t f[WPATH] = L"";
    char f8[WPATH], n8[MGR_NAME + 8], dir8[WPATH];
    const char *nm = g_vms[i].vm.name[0] ? g_vms[i].vm.name : "vm";
    size_t k = 0;
    for (const char *p = nm; *p && k + 5 < sizeof n8; p++)   /* a file name the dialog offers: no path characters */
        n8[k++] = strchr("\\/:*?\"<>|", *p) || (unsigned char)*p < 0x20 ? '_' : *p;
    snprintf(n8 + k, sizeof n8 - k, ".ova");
    u2w(n8, f, WPATH);
    w2u(g_vms[i].dir, dir8, sizeof dir8);
    OPENFILENAMEW o;
    memset(&o, 0, sizeof o);
    o.lStructSize = sizeof o;
    o.hwndOwner = g_main;
    o.lpstrFilter = L"Appliances (*.ova)\0*.ova\0";
    o.lpstrFile = f;
    o.nMaxFile = WPATH;
    o.lpstrDefExt = L"ova";
    o.lpstrTitle = L"Export the VM as an appliance (VirtualBox, VMware...)";
    o.Flags = OFN_EXPLORER | OFN_HIDEREADONLY | OFN_NOCHANGEDIR | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameW(&o)) return;
    if (!w2u(f, f8, sizeof f8)) { ask(g_main, MB_OK | MB_ICONERROR, "The path is too long."); return; }
    DWORD at = GetFileAttributesW(f);
    ovx_export_file(dir8, f8, at != INVALID_FILE_ATTRIBUTES);   /* Save As asked before replacing it */
}

#endif /* VSLOP_MANAGER_OVX_WIN_H */
