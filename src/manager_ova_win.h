/* SPDX-License-Identifier: GPL-3.0-or-later */
/* vslop-manager: Import > Appliance (OVA/OVF)... (0.7.0). vslop.exe does
 * the work, as for Clone...: `vslop import FILE --dry-run` reads the
 * appliance and says what the VM will be (the summary shown here, with the
 * name it would take), then `vslop import FILE --name NAME` checks the
 * manifest's digests, converts the disks into VDI files in the new VM's
 * folder and writes vm.cfg (disk/ova.h, ctl/vmlib.c). The manager shows
 * the summary, the progress and the answer; the window keeps painting
 * (the dry run under mgr_job_run(), the import read by a worker thread).
 *
 * Inputs: the appliance is untrusted, and only vslop.exe reads it; its
 * output (whose text from the package went through term_filter()) is shown
 * as text, its first line parsed for the VM's name (bounded, checked with
 * mgr_name_ok() before use) and its progress lines for a number. Cancel
 * stops vslop.exe and removes what it left, ".NAME.import" in the library
 * (plain files only, as after a cancelled clone).
 * Included once, by manager_win.c (after manager_vmops_win.h). */
#ifndef VSLOP_MANAGER_OVA_WIN_H
#define VSLOP_MANAGER_OVA_WIN_H

#define WM_APP_OVADONE (WM_APP + 12)   /* lParam: VoJob *, the import finished */

typedef struct {
    char file8[WPATH];        /* the .ova or .ovf */
    int no_sb;                /* --no-secure-boot (the user said yes to importing without) */
    char summary[8192];       /* vslop import --dry-run's output */
    char name[MGR_NAME];      /* the name it offered, then the one used */
    VoJob *job;
    int done;
    long code;                /* 0 ok, -2 cancelled */
    char msg[8192];
} OvaImp;
static OvaImp g_oi;

/* vslop import's first line, "Would import "NAME" into FOLDER:" -> NAME */
static int ova_dry_name(const char *out, char *name, size_t n)
{
    static const char lead[] = "Would import \"";
    const char *p = strstr(out, lead);
    if (!p) return 0;
    p += sizeof lead - 1;
    const char *nl = strchr(p, '\n'), *q = strstr(p, "\" into ");
    if (!q || q == p || (nl && nl < q) || (size_t)(q - p) >= n) return 0;
    memcpy(name, p, (size_t)(q - p));
    name[q - p] = 0;
    return 1;
}

/* text with \n line ends, for an edit control (\r\n) */
static void ova_crlf(const char *in, char *out, size_t n)
{
    size_t k = 0;
    for (const char *p = in; *p && k + 3 < n; p++) {
        if (*p == '\r') continue;
        if (*p == '\n') out[k++] = '\r';
        out[k++] = *p;
    }
    out[k] = 0;
}

/* vslop import FILE --dry-run (on a worker, with a Cancel window over
 * owner): its exit code (MGR_JOB_CANCELLED), its output in out */
static long ova_dry_run(HWND owner, char *out, size_t outn)
{
    char exe8[WPATH], lib8[WPATH];
    w2u(vo_vslop(), exe8, sizeof exe8);
    snprintf(lib8, sizeof lib8, "%s", g_set.library);
    const char *a[8] = { exe8, "import", g_oi.file8, "--dry-run" };
    int n = 4;
    if (g_oi.no_sb) a[n++] = "--no-secure-boot";
    if (lib8[0]) { a[n++] = "--library"; a[n++] = lib8; }
    if (!build_cmdline(a, n, g_vo_cmd, 8192)) { snprintf(out, outn, "The command line is too long."); return -1; }
    wchar_t cmd[8192];
    wcscpy(cmd, g_vo_cmd);
    return mgr_job_run(owner, vo_vslop(), cmd, "Reading the appliance...", out, outn);
}

static DWORD WINAPI vo_ova_reader(LPVOID p) { return vo_reader(p, WM_APP_OVADONE); }

static void ova_leftover(void)   /* a cancelled import's ".NAME.import" folder: its files, then itself */
{
    wchar_t lib[WPATH], tn[MGR_NAME + 16], tmp[WPATH];
    char t8[MGR_NAME + 16];
    snprintf(t8, sizeof t8, ".%s.import", g_oi.name);
    if (!u2w(g_set.library, lib, WPATH) || !lib[0] || !u2w(t8, tn, MGR_NAME + 16)) return;
    join_w(tmp, lib, tn);
    vo_rm_plain(tmp, 0);
}

static void ova_start(HWND d)
{
    char n[MGR_NAME * 3], why[600], lib8[WPATH], err[600];
    get_text8(d, IDC_OVA_NAME, n, sizeof n);
    if (!mgr_name_ok(n, why, sizeof why)) { ask(d, MB_OK | MB_ICONWARNING, "\"%s\": %s", n, why); return; }
    snprintf(g_oi.name, sizeof g_oi.name, "%s", n);
    snprintf(lib8, sizeof lib8, "%s", g_set.library);
    const char *a[9] = { "", "import", g_oi.file8, "--name", g_oi.name };
    int k = 5;
    if (g_oi.no_sb) a[k++] = "--no-secure-boot";
    if (lib8[0]) { a[k++] = "--library"; a[k++] = lib8; }
    VoJob *j = (VoJob *)calloc(1, sizeof *j);
    if (!j) return;
    j->to = d;
    if (!vo_spawn(j, a, k, err, sizeof err)) { free(j); ask(d, MB_OK | MB_ICONERROR, "%s", err); return; }
    g_oi.job = j;
    EnableWindow(GetDlgItem(d, IDC_OVA_NAME), FALSE);
    EnableWindow(GetDlgItem(d, IDOK), FALSE);
    SetDlgItemTextW(d, IDC_OVA_STATUS, L"Checking the appliance's files and the free space...");
    HANDLE th = CreateThread(NULL, 0, vo_ova_reader, j, 0, NULL);
    if (th) CloseHandle(th);
    else vo_ova_reader(j);
}

static INT_PTR CALLBACK ova_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_INITDIALOG: {
        static char t[sizeof g_oi.summary * 2];
        ova_crlf(g_oi.summary, t, sizeof t);
        set_text8(d, IDC_OVA_SUMMARY, t);
        set_text8(d, IDC_OVA_NAME, g_oi.name);
        SendDlgItemMessageW(d, IDC_OVA_NAME, EM_LIMITTEXT, MGR_NAME - 1, 0);
        SendDlgItemMessageW(d, IDC_OVA_PROGRESS, PBM_SETRANGE32, 0, 100);
        SetFocus(GetDlgItem(d, IDC_OVA_NAME));   /* not the summary, whose text would show selected */
        SendDlgItemMessageW(d, IDC_OVA_NAME, EM_SETSEL, 0, -1);
        return FALSE;
    }
    case WM_APP_CLPROG: {
        char *ln = (char *)l;
        if (w <= 100) SendDlgItemMessageW(d, IDC_OVA_PROGRESS, PBM_SETPOS, w, 0);
        if (ln && ln[0]) { char t[600]; vo_tidy(ln, t, sizeof t); set_text8(d, IDC_OVA_STATUS, t); }
        free(ln);
        return TRUE;
    }
    case WM_APP_OVADONE: {
        VoJob *j = (VoJob *)l;
        g_oi.code = j->cancel ? -2 : j->code;
        vo_tidy(j->out, g_oi.msg, sizeof g_oi.msg);
        CloseHandle(j->proc);
        free(j);
        g_oi.job = NULL;
        g_oi.done = 1;
        if (g_oi.code == -2) ova_leftover();
        EndDialog(d, g_oi.code == 0 ? IDOK : IDCANCEL);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDOK && !g_oi.job) { ova_start(d); return TRUE; }
        if (LOWORD(w) == IDCANCEL) {
            if (!g_oi.job) { EndDialog(d, IDCANCEL); return TRUE; }
            if (g_selftest || ask(d, MB_YESNO | MB_ICONQUESTION, "Stop the import? What was converted so far is deleted.") == IDYES) {
                InterlockedExchange(&g_oi.job->cancel, 1);
                TerminateProcess(g_oi.job->proc, 1);   /* WM_APP_OVADONE follows */
                SetDlgItemTextW(d, IDC_OVA_STATUS, L"Stopping...");
            }
            return TRUE;
        }
        break;
    }
    return FALSE;
}

/* the dry run, its summary, the import: file8 is the appliance (UTF-8).
 * 1 = a new VM is in the library */
static int ova_import_file(const char *file8)
{
    static char out[8192], msg[8192];
    memset(&g_oi, 0, sizeof g_oi);
    snprintf(g_oi.file8, sizeof g_oi.file8, "%s", file8);
    long code = ova_dry_run(g_main, out, sizeof out);
    if (code == MGR_JOB_CANCELLED) return 0;
    if (code != 0 && strstr(out, "--no-secure-boot")) {   /* Secure Boot asked for, no template with Microsoft's keys */
        vo_tidy(out, msg, sizeof msg);
        if (ask(g_main, MB_YESNO | MB_ICONQUESTION, "%s\n\nImport it without Secure Boot?", msg) != IDYES) return 0;
        g_oi.no_sb = 1;
        code = ova_dry_run(g_main, out, sizeof out);
        if (code == MGR_JOB_CANCELLED) return 0;
    }
    if (code != 0 || !ova_dry_name(out, g_oi.name, sizeof g_oi.name)) {
        vo_tidy(out, msg, sizeof msg);
        ask(g_main, MB_OK | MB_ICONWARNING, "The appliance cannot be imported.\n\n%s", msg[0] ? msg : "vslop import failed.");
        return 0;
    }
    snprintf(g_oi.summary, sizeof g_oi.summary, "%s", out);
    DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_OVA), g_main, ova_proc, 0);
    if (!g_oi.done) return 0;
    if (g_oi.code != 0) {
        if (g_oi.code != -2) ask(g_main, MB_OK | MB_ICONWARNING, "The appliance was not imported.\n\n%s", g_oi.msg[0] ? g_oi.msg : "vslop import failed.");
        return 0;
    }
    wchar_t lib[WPATH], nw[MGR_NAME], dst[WPATH];
    u2w(g_set.library, lib, WPATH);
    u2w(g_oi.name, nw, MGR_NAME);
    join_w(dst, lib, nw);
    list_refresh(dst);
    SetDlgItemTextW(g_main, IDC_STATUS, L"Imported.");
    return 1;
}

static void do_import_ova(void)
{
    wchar_t f[WPATH] = L"";
    char f8[WPATH];
    OPENFILENAMEW o;
    memset(&o, 0, sizeof o);
    o.lStructSize = sizeof o;
    o.hwndOwner = g_main;
    o.lpstrFilter = L"Appliances (*.ova, *.ovf)\0*.ova;*.ovf\0All files\0*.*\0";
    o.lpstrFile = f;
    o.nMaxFile = WPATH;
    o.lpstrTitle = L"Import an appliance (VirtualBox, VMware...)";
    o.Flags = OFN_EXPLORER | OFN_HIDEREADONLY | OFN_NOCHANGEDIR | OFN_FILEMUSTEXIST;
    if (!GetOpenFileNameW(&o)) return;
    if (!w2u(f, f8, sizeof f8)) { ask(g_main, MB_OK | MB_ICONERROR, "The path is too long."); return; }
    ova_import_file(f8);
}

#endif /* VSLOP_MANAGER_OVA_WIN_H */
