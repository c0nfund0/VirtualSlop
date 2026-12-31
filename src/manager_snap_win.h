/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_snap_win.h - the manager's Snapshots window (toolbar button
 * "Snapshots"), included by src/manager_win.c (one translation unit).
 *
 * Disk snapshots (src/disk/disk_snap.h): the tree of
 * snapshots with the current state under the one it builds on, a
 * snapshot's details, and Take / Restore / Delete. The window reads the
 * VM's snapshots.cfg itself, with vm.cfg's lexer (cfg_lex_lim()), only to
 * show it; every change runs `vslop.exe -snapshot DIR ...` - the same code
 * as on the command line, so there is one implementation of the format and
 * of the crash-safe order - in a worker thread (a delete merges images and
 * may take minutes), the window disabled meanwhile, vslop's answer shown.
 *
 * While the VM runs (started by this manager, or as a service) Take and
 * Restore run `vslop.exe snapshot DIR take|restore ...` instead (ctl/vmlib.c):
 * the running VM takes them itself, through its control pipe, with the
 * running state (live snapshots, 0.3). Delete stays off and the window
 * says why, as does Restore of a snapshot taken powered off (it has no
 * running state).
 *
 * Restore asks first what to do with the current state's changes: keep
 * them as a snapshot of their own ("save current state first", as
 * VirtualBox asks), discard them, or cancel.
 *
 * Combine (0.7) deletes every snapshot and leaves each disk one image with
 * its current state (`vslop -snapshot DIR combine -yes`), after a question
 * that lists the snapshots it deletes. Delete and Combine read the
 * snapshot images: vslop says how far on its progress line ("Merging: 1.2
 * GB of 3.4 GB (35%)", disk_snap_ops.c), which the window shows on its
 * reason line and as a determinate bar (the marquee until the first one).
 */

#define SN_MAX 200
typedef struct {
    int id, parent, state;   /* state: taken running (a "state =" line) */
    char name[104], time[44], note[2004];
    HTREEITEM item;
} SnItem;
typedef struct {
    SnItem s[SN_MAX];
    int n, current, pending, have;
    char err[300];
} SnList;

typedef struct { SnList *l; SnItem *cur; } SnParse;
static int sn_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    SnParse *p = (SnParse *)ctx;
    (void)line; (void)err; (void)errn;
    if (!val) return 1;
    if (!strcmp(key, "current")) p->l->current = atoi(val);
    else if (!strcmp(key, "pending")) p->l->pending = 1;
    else if (!strcmp(key, "snapshot") && p->l->n < SN_MAX) {
        p->cur = &p->l->s[p->l->n++];
        memset(p->cur, 0, sizeof *p->cur);
        p->cur->id = atoi(val);
    } else if (p->cur && !strcmp(key, "parent")) p->cur->parent = atoi(val);
    else if (p->cur && !strcmp(key, "name")) snprintf(p->cur->name, sizeof p->cur->name, "%s", val);
    else if (p->cur && !strcmp(key, "state")) p->cur->state = 1;
    else if (p->cur && !strcmp(key, "time")) snprintf(p->cur->time, sizeof p->cur->time, "%s", val);
    else if (p->cur && !strcmp(key, "note")) {
        size_t k = strlen(p->cur->note);
        snprintf(p->cur->note + k, sizeof p->cur->note - k, "%s%s", k ? "\r\n" : "", strcmp(val, " ") ? val : "");
    }
    return 1;
}
/* the VM's snapshots.cfg, for showing (vslop checks it in full) */
static void sn_load(const VmItem *it, SnList *l)
{
    memset(l, 0, sizeof *l);
    wchar_t p[WPATH];
    join_w(p, it->dir, L"snapshots.cfg");
    size_t n = 0;
    char *b = read_file_w(p, 512 * 1024, &n);
    if (!b) return;
    SnParse ps = { l, NULL };
    l->have = cfg_lex_lim(b, n, 512 * 1024, 8192, sn_item, &ps, l->err, sizeof l->err);
    free(b);
}
static const SnItem *sn_find(const SnList *l, int id)
{
    for (int i = 0; i < l->n; i++) if (l->s[i].id == id) return &l->s[i];
    return NULL;
}

/* 1 = the VM runs (this manager's, or its service): Take and Restore go
 * through it (live snapshots), Delete waits */
static int sn_running(const VmItem *it)
{
    if (run_find(it->dir) >= 0) return 1;
    int svc = svc_query(it);
    return svc >= 0 && svc != SERVICE_STOPPED;
}

/* A running VM without a control pipe was started by an older vslop
 * (or by hand without -control pipe:ID): live snapshots cannot reach it. Said on the reason line,
 * with Take and Restore off, rather than failing on a click (owner's bench,
 * 2026-12-20); `vslop snapshot NAME take` says the same (VMLIB_OLD_VSLOP). */
#define SN_OLD_VSLOP "This VM was started by an older vslop: power it off and start it again from this manager to take live snapshots"
/* 1 = the VM's control pipe (\\.\pipe\vslop-ID, the id vm_media() uses)
 * is there. WaitNamedPipeW only looks: it does not connect, so the VM sees
 * no session; a busy pipe (another session) is there too. */
static int sn_has_pipe(const VmItem *it)
{
    char id[MGR_ID_MAX + 1], fname[MGR_NAME * 3];
    w2u(vm_folder_name(it), fname, sizeof fname);
    mgr_attach_id(it->vm.name[0] ? it->vm.name : fname, id, sizeof id);
    wchar_t pn[MGR_ID_MAX + 40];
    _snwprintf(pn, MGR_ID_MAX + 39, L"\\\\.\\pipe\\vslop-%hs", id);
    pn[MGR_ID_MAX + 39] = 0;
    if (WaitNamedPipeW(pn, 1)) return 1;
    return GetLastError() != ERROR_FILE_NOT_FOUND;
}
/* the VM runs, but without its control pipe */
static int sn_old_vslop(const VmItem *it) { return sn_running(it) && !sn_has_pipe(it); }

static wchar_t g_sn_vslop[WPATH];   /* the vslop.exe the window runs (--selftest: --snap-vslop) */
typedef struct {
    HWND dlg;          /* the window told when it ends (NULL: run on its thread) */
    HWND pdlg;         /* the window its progress goes to */
    int sync;          /* on the window's own thread (--selftest): progress shown at once */
    wchar_t cmd[8192];
    char out[8192];
    long code;
} SnJob;
#define WM_APP_SNDONE (WM_APP + 7)
#define WM_APP_SNPROG (WM_APP + 15)  /* wParam percent, lParam the line (malloc'ed: the window frees it) */
static void sn_progress(HWND d, int pct, const char *text);
/* rc_run()'s line hook: vslop's "Merging: A of B (P%)" lines */
static void sn_line(void *ctx, const char *s, size_t n)
{
    SnJob *j = (SnJob *)ctx;
    char t[120];
    if (n < 9 || strncmp(s, "Merging: ", 9)) return;
    size_t k = n < sizeof t - 1 ? n : sizeof t - 1;
    memcpy(t, s, k);
    while (k && (t[k - 1] == '\n' || t[k - 1] == ' ')) k--;
    t[k] = 0;
    const char *pc = strrchr(t, '(');
    int pct = pc ? atoi(pc + 1) : -1;
    if (pct < 0 || pct > 100) return;
    if (j->sync) { sn_progress(j->pdlg, pct, t); return; }
    char *c = (char *)malloc(k + 1);
    if (!c) return;
    memcpy(c, t, k + 1);
    if (!PostMessageW(j->pdlg, WM_APP_SNPROG, (WPARAM)pct, (LPARAM)c)) free(c);
}
static DWORD WINAPI sn_worker(LPVOID p)
{
    SnJob *j = (SnJob *)p;
    RcCancel rc;
    memset(&rc, 0, sizeof rc);
    InitializeCriticalSection(&rc.cs);
    rc.line = sn_line;
    rc.line_ctx = j;
    j->code = rc_run(g_vslop, j->cmd, j->out, sizeof j->out, &rc);
    DeleteCriticalSection(&rc.cs);
    if (j->dlg) PostMessageW(j->dlg, WM_APP_SNDONE, 0, (LPARAM)j);
    return 0;
}

/* it points at the window's own copy of the VM's entry: g_vms is freed
 * and read again by every list_refresh() (a VM that exits, the manager
 * activated again), which may happen while this window is open */
typedef struct {
    VmItem *it, item; SnList l; int busy; char last[8192]; char check[1400];
    HWND bar;          /* a marquee while vslop works (0.5): a running VM cannot say how far it is; */
                       /* a delete's or combine's progress makes it determinate (0.7) */
    char what[200];    /* ... and what it does */
} SnWin;
static SnWin g_sn;
/* --selftest: the progress lines shown since it was reset - count, the
 * highest percent, whether one went back, whether the bar was determinate */
static int g_st_sn_pn, g_st_sn_pmax = -1, g_st_sn_pback, g_st_sn_pdet;
static wchar_t g_st_sn_shot[WPATH];   /* --selftest: a picture of the window at the first line past 30% */
/* the bar back to a marquee (before each action, and after it) */
static void sn_bar_marquee(void)
{
    if (!g_sn.bar) return;
    LONG_PTR st = GetWindowLongPtrW(g_sn.bar, GWL_STYLE);
    if (!(st & PBS_MARQUEE)) { SetWindowLongPtrW(g_sn.bar, GWL_STYLE, st | PBS_MARQUEE); SendMessageW(g_sn.bar, PBM_SETPOS, 0, 0); }
}
static void sn_progress(HWND d, int pct, const char *text)
{
    if (!g_sn.busy) return;
    if (g_sn.bar) {
        LONG_PTR st = GetWindowLongPtrW(g_sn.bar, GWL_STYLE);
        if (st & PBS_MARQUEE) {
            SendMessageW(g_sn.bar, PBM_SETMARQUEE, FALSE, 0);
            SetWindowLongPtrW(g_sn.bar, GWL_STYLE, st & ~(LONG_PTR)PBS_MARQUEE);
            SendMessageW(g_sn.bar, PBM_SETRANGE32, 0, 100);
        }
        SendMessageW(g_sn.bar, PBM_SETPOS, (WPARAM)pct, 0);
    }
    snprintf(g_sn.what, sizeof g_sn.what, "%s", text);
    set_text8(d, IDC_SN_REASON, text);
    if (g_selftest) {
        g_st_sn_pn++;
        if (pct < g_st_sn_pmax) g_st_sn_pback = 1;
        if (pct > g_st_sn_pmax) g_st_sn_pmax = pct;
        if (g_sn.bar && !(GetWindowLongPtrW(g_sn.bar, GWL_STYLE) & PBS_MARQUEE) && SendMessageW(g_sn.bar, PBM_GETPOS, 0, 0) == pct)
            g_st_sn_pdet = 1;
        if (g_st_sn_shot[0] && pct >= 30) { save_bmp(d, g_st_sn_shot); g_st_sn_shot[0] = 0; }
    }
}

/* What stands in the way of a live snapshot, from the running VM itself
 * (control "snapshot check", 0.5): asked when the window opens or comes to
 * the front and after each action, so Take says why before it is clicked
 * (owner's finding on 0.4.3: the guest's 3D in use). check "" = nothing,
 * or not known (an older vslop, no answer): Take stays on and the VM's own
 * refusal says it. */
static const char *g_sn_check_fake;   /* --selftest: the VM's answer to "snapshot check" */
static void sn_check(void)
{
    g_sn.check[0] = 0;
    if (!sn_running(g_sn.it)) return;
    char id[MGR_ID_MAX + 1], fname[MGR_NAME * 3], err[1400] = "";
    int k;
    if (g_sn_check_fake) {
        k = strncmp(g_sn_check_fake, "ERR ", 4) ? 1 : 0;
        snprintf(err, sizeof err, "%s", k ? "" : g_sn_check_fake + 4);
    } else {
        if (!sn_has_pipe(g_sn.it)) return;
        w2u(vm_folder_name(g_sn.it), fname, sizeof fname);
        mgr_attach_id(g_sn.it->vm.name[0] ? g_sn.it->vm.name : fname, id, sizeof id);
        g_pipe_wait = 800;   /* the UI thread: a short wait */
        k = ctl_pipe_ask(id, "snapshot check", NULL, 0, err, sizeof err);
        g_pipe_wait = 5000;
    }
    static const char pre[] = "snapshot not possible now: ";
    if (k == 0 && !strncmp(err, pre, sizeof pre - 1)) snprintf(g_sn.check, sizeof g_sn.check, "%s", err + sizeof pre - 1);
}

static void sn_info(HWND d);
static void sn_fill_tree(HWND d)
{
    HWND tv = GetDlgItem(d, IDC_SN_TREE);
    TreeView_DeleteAllItems(tv);
    sn_load(g_sn.it, &g_sn.l);
    SnList *l = &g_sn.l;
    /* parents before children: a few passes over the list */
    int placed[SN_MAX] = { 0 }, left = l->n;
    for (int pass = 0; pass < SN_MAX && left; pass++)
        for (int i = 0; i < l->n; i++) {
            if (placed[i]) continue;
            const SnItem *par = l->s[i].parent ? sn_find(l, l->s[i].parent) : NULL;
            if (l->s[i].parent && (!par || !par->item)) continue;
            wchar_t t[200];
            u2w(l->s[i].name, t, 200);
            TVINSERTSTRUCTW is;
            memset(&is, 0, sizeof is);
            is.hParent = par ? par->item : TVI_ROOT;
            is.hInsertAfter = TVI_LAST;
            is.item.mask = TVIF_TEXT | TVIF_PARAM;
            is.item.pszText = t;
            is.item.lParam = l->s[i].id;
            l->s[i].item = (HTREEITEM)SendMessageW(tv, TVM_INSERTITEMW, 0, (LPARAM)&is);
            placed[i] = 1; left--;
        }
    const SnItem *cur = sn_find(l, l->current);
    TVINSERTSTRUCTW is;
    memset(&is, 0, sizeof is);
    is.hParent = cur && cur->item ? cur->item : TVI_ROOT;
    is.hInsertAfter = TVI_LAST;
    is.item.mask = TVIF_TEXT | TVIF_PARAM | TVIF_STATE;
    is.item.pszText = (wchar_t *)L"Current state";
    is.item.lParam = 0;
    is.item.state = is.item.stateMask = TVIS_BOLD;
    HTREEITEM ci = (HTREEITEM)SendMessageW(tv, TVM_INSERTITEMW, 0, (LPARAM)&is);
    for (int i = 0; i < l->n; i++) if (l->s[i].item) TreeView_Expand(tv, l->s[i].item, TVE_EXPAND);
    TreeView_SelectItem(tv, ci);
    TreeView_EnsureVisible(tv, ci);
    sn_info(d);
}
/* the selected snapshot's id; 0 = the current state */
static int sn_selected(HWND d)
{
    HWND tv = GetDlgItem(d, IDC_SN_TREE);
    HTREEITEM h = TreeView_GetSelection(tv);
    if (!h) return 0;
    TVITEMW it;
    memset(&it, 0, sizeof it);
    it.mask = TVIF_PARAM;
    it.hItem = h;
    SendMessageW(tv, TVM_GETITEMW, 0, (LPARAM)&it);
    return (int)it.lParam;
}
static void sn_info(HWND d)
{
    int id = sn_selected(d);
    const SnItem *s = sn_find(&g_sn.l, id);
    const SnItem *cur = sn_find(&g_sn.l, g_sn.l.current);
    static char t[12000];
    int o = 0;
    if (!g_sn.l.have && g_sn.l.err[0]) o = snprintf(t, sizeof t, "snapshots.cfg cannot be read: %s\r\n", g_sn.l.err);
    if (s) {
        o += snprintf(t + o, sizeof t - (size_t)o, "%s\r\nTaken %s (#%d)%s\r\n", s->name, s->time[0] ? s->time : "(no time)", s->id,
                      s->id == g_sn.l.current ? "; the current state builds on it" : "");
        o += snprintf(t + o, sizeof t - (size_t)o, "%s\r\n", s->state ? "Taken while the VM ran: disks and running state" : "Taken powered off: disks only");
        if (s->note[0]) o += snprintf(t + o, sizeof t - (size_t)o, "\r\n%s\r\n", s->note);
    } else {
        o += snprintf(t + o, sizeof t - (size_t)o, "Current state%s%s%s\r\n", cur ? ": the disks as they are now, built on \"" : ": ",
                      cur ? cur->name : "no snapshots yet", cur ? "\"" : "");
        o += snprintf(t + o, sizeof t - (size_t)o, "\r\nA snapshot holds the VM's disks (not CDs, not read-only disks) as they are when it is taken. "
                      "Taken while the VM runs, it holds the running machine too: restoring it goes back to that moment, running.\r\n");
    }
    if (g_sn.check[0] && !g_sn.busy)
        o += snprintf(t + o, sizeof t - (size_t)o, "\r\nTake is off: %s.\r\n", g_sn.check);
    if (g_sn.l.pending) o += snprintf(t + o, sizeof t - (size_t)o, "\r\nAn operation was interrupted; the next action finishes it.\r\n");
    if (g_sn.last[0] && o < (int)sizeof t) snprintf(t + o, sizeof t - (size_t)o, "\r\nLast action:\r\n%s", g_sn.last);
    /* the edit control wants \r\n */
    static char u[16000];
    size_t k = 0;
    for (const char *p = t; *p && k + 2 < sizeof u; p++) {
        if (*p == '\n' && (p == t || p[-1] != '\r')) u[k++] = '\r';
        u[k++] = *p;
    }
    u[k] = 0;
    static wchar_t w[16000];
    u2w(u, w, 16000);
    SetDlgItemTextW(d, IDC_SN_INFO, w);
    int run = !g_sn.busy && sn_running(g_sn.it);
    /* an HCS VM has no live snapshots (Hyper-V's disk is open and its
     * state is Hyper-V's): Take, Restore and Delete only powered off */
    int hcs_run = run && mgr_vm_engine(&g_sn.it->vm) == ENGINE_HCS;
    int old = run && !hcs_run && !sn_has_pipe(g_sn.it);
    static char why[400];
    if (g_sn.busy) snprintf(why, sizeof why, "%s", g_sn.what[0] ? g_sn.what : "Working...");
    else if (hcs_run) snprintf(why, sizeof why, "The VM runs on the HCS engine (Hyper-V): shut it down to take, restore, delete or combine snapshots.");
    else if (old) snprintf(why, sizeof why, "%s.", SN_OLD_VSLOP);
    else if (run && g_sn.check[0]) snprintf(why, sizeof why, "Take is off: the running VM cannot be snapshotted now (why, and what to do: on the right).");
    else if (run && s && !s->state)
        snprintf(why, sizeof why, "The VM is running. \"%.100s\" was taken powered off (disks only): power the VM off to restore it. "
                 "Delete and Combine need the VM powered off.", s->name);
    else if (run) snprintf(why, sizeof why, "The VM is running: Take and Restore include its running state. Delete and Combine need the VM powered off.");
    else why[0] = 0;
    set_text8(d, IDC_SN_REASON, why);
    EnableWindow(GetDlgItem(d, IDC_SN_TAKE), !g_sn.busy && !old && !hcs_run && !(run && g_sn.check[0]));
    EnableWindow(GetDlgItem(d, IDC_SN_RESTORE), !g_sn.busy && !old && !hcs_run && s && (!run || s->state));
    EnableWindow(GetDlgItem(d, IDC_SN_DELETE), !g_sn.busy && s && !run);
    EnableWindow(GetDlgItem(d, IDC_SN_COMBINE), !g_sn.busy && g_sn.l.n > 0 && !run);
    EnableWindow(GetDlgItem(d, IDC_SN_TREE), !g_sn.busy);
    if (g_sn.bar) {   /* the marquee runs only while it shows (a determinate bar ignores it) */
        ShowWindow(g_sn.bar, g_sn.busy ? SW_SHOWNA : SW_HIDE);
        SendMessageW(g_sn.bar, PBM_SETMARQUEE, g_sn.busy && (GetWindowLongPtrW(g_sn.bar, GWL_STYLE) & PBS_MARQUEE) ? TRUE : FALSE, 30);
    }
}

/* Run vslop -snapshot DIR args... (a running VM: vslop snapshot DIR
 * args..., which asks the VM through its control pipe); in --selftest at
 * once (with --snap-vslop's program), else in the worker thread. */
static wchar_t g_sn_cmd[8192];   /* the last command (--selftest) */
static void sn_run(HWND d, const char *const *args, int n)
{
    const char *a[12];
    char exe8[WPATH], dir8[WPATH];
    w2u(g_sn_vslop[0] ? g_sn_vslop : g_vslop, exe8, sizeof exe8);
    w2u(g_sn.it->dir, dir8, sizeof dir8);
    int k = 0;
    a[k++] = exe8; a[k++] = sn_running(g_sn.it) ? "snapshot" : "-snapshot"; a[k++] = dir8;
    for (int i = 0; i < n && k < 12; i++) a[k++] = args[i];
    SnJob *j = (SnJob *)calloc(1, sizeof *j);
    if (!j) return;
    if (!build_cmdline(a, k, j->cmd, 8192)) { free(j); ask(d, MB_ICONERROR, "The command line is too long."); return; }
    wcscpy(g_sn_cmd, j->cmd);
    int run = sn_running(g_sn.it), take = n > 0 && !strcmp(args[0], "take"), del = n > 0 && !strcmp(args[0], "delete");
    int comb = n > 0 && !strcmp(args[0], "combine");
    snprintf(g_sn.what, sizeof g_sn.what, "%s%s", take ? "Taking the snapshot..." : del ? "Deleting the snapshot (its disks are merged)..." :
             comb ? "Combining the disks (every snapshot is deleted)..." : "Restoring the snapshot...",
             run && !del && !comb ? " The running VM writes or reads all its memory: this can take a minute." : "");
    g_sn.busy = 1;
    sn_bar_marquee();
    j->pdlg = d;
    sn_info(d);
    if (g_selftest) {
        wchar_t old[WPATH];
        wcscpy(old, g_vslop);
        if (g_sn_vslop[0]) wcscpy(g_vslop, g_sn_vslop);
        j->sync = 1;
        sn_worker(j);
        wcscpy(g_vslop, old);
        SendMessageW(d, WM_APP_SNDONE, 0, (LPARAM)j);
        return;
    }
    j->dlg = d;
    HANDLE th = CreateThread(NULL, 0, sn_worker, j, 0, NULL);
    if (th) CloseHandle(th);
    else { j->dlg = NULL; j->sync = 1; sn_worker(j); SendMessageW(d, WM_APP_SNDONE, 0, (LPARAM)j); }
}
static void sn_done(HWND d, SnJob *j)
{
    g_sn.busy = 0;
    sn_bar_marquee();
    /* drop vslop's "vslop: snapshot: " prefixes for reading */
    size_t k = 0;
    for (const char *p = j->out; *p && k + 1 < sizeof g_sn.last; ) {
        if (!strncmp(p, "vslop: snapshot: ", 17)) { p += 17; continue; }
        if (!strncmp(p, "vslop: ", 7)) { p += 7; continue; }
        const char *e = strchr(p, '\n');
        size_t l = e ? (size_t)(e - p) + 1 : strlen(p);
        char ln[600];
        snprintf(ln, sizeof ln, "%.*s", (int)(l < 599 ? l : 599), p);
        if (strstr(ln, " is a snapshot image: ")) { p += l; continue; }   /* vdi_open's note on each chain it opens */
        if (k + l >= sizeof g_sn.last) l = sizeof g_sn.last - k - 1;
        memcpy(g_sn.last + k, p, l);
        k += l; p += l;
    }
    g_sn.last[k] = 0;
    sn_check();
    if (g_selftest) say("snapshot command: exit %ld: %s", j->code, g_sn.last);
    if (j->code != 0) ask(d, MB_ICONWARNING, "%s", g_sn.last[0] ? g_sn.last : "vslop -snapshot failed.");
    free(j);
    sn_fill_tree(d);
}

typedef struct { char name[104]; char note[2004]; } SnTake;
static INT_PTR CALLBACK sn_take_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    static SnTake *t;
    switch (m) {
    case WM_INITDIALOG:
        t = (SnTake *)l;
        set_text8(d, IDC_SN_NAME, t->name);
        SendDlgItemMessageW(d, IDC_SN_NAME, EM_LIMITTEXT, 100, 0);
        SendDlgItemMessageW(d, IDC_SN_NOTE, EM_LIMITTEXT, 1900, 0);
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            get_text8(d, IDC_SN_NAME, t->name, sizeof t->name);
            wchar_t wn[2000];
            GetDlgItemTextW(d, IDC_SN_NOTE, wn, 2000);
            char n8[4000];
            w2u(wn, n8, sizeof n8);
            /* line breaks as "\n" for -note; a backslash before an n stays itself */
            size_t k = 0;
            for (const char *p = n8; *p && k + 3 < sizeof t->note; p++) {
                if (*p == '\r') continue;
                if (*p == '\n') { t->note[k++] = '\\'; t->note[k++] = 'n'; continue; }
                if ((unsigned char)*p < 0x20 && *p != '\t') continue;
                t->note[k++] = *p;
            }
            t->note[k] = 0;
            if (!t->name[0]) { ask(d, MB_ICONWARNING, "Give the snapshot a name."); return TRUE; }
            EndDialog(d, IDOK);
            return TRUE;
        }
        if (LOWORD(w) == IDCANCEL) { EndDialog(d, IDCANCEL); return TRUE; }
        break;
    }
    return FALSE;
}
static void sn_default_name(char *out, size_t n)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    snprintf(out, n, "Snapshot %04u-%02u-%02u %02u.%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
}
/* Take: with t given (the selftest) no dialog */
static void sn_take(HWND d, SnTake *given)
{
    if (sn_old_vslop(g_sn.it)) { ask(d, MB_ICONINFORMATION, "%s.", SN_OLD_VSLOP); return; }
    SnTake t;
    if (given) t = *given;
    else {
        memset(&t, 0, sizeof t);
        sn_default_name(t.name, sizeof t.name);
        if (DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_SNAPTAKE), d, sn_take_proc, (LPARAM)&t) != IDOK) return;
    }
    const char *a[4] = { "take", t.name, "-note", t.note };
    sn_run(d, a, t.note[0] ? 4 : 2);
}
static void sn_restore(HWND d)
{
    const SnItem *s = sn_find(&g_sn.l, sn_selected(d)), *cur = sn_find(&g_sn.l, g_sn.l.current);
    if (!s) return;
    if (sn_old_vslop(g_sn.it)) { ask(d, MB_ICONINFORMATION, "%s.", SN_OLD_VSLOP); return; }
    int run = sn_running(g_sn.it);
    int r = ask(d, MB_YESNOCANCEL | MB_ICONWARNING,
                "Restore \"%s\"?\n\nThe VM's disks go back to how they were when it was taken%s. The changes made to them since \"%s\" "
                "(the current state) are lost, unless you keep them.\n\nYes: keep them as a snapshot first, then restore.\n"
                "No: discard them and restore.\nCancel: change nothing.", s->name,
                run ? ", and the running VM to that moment (what it does now is lost too, unless kept)" : "", cur ? cur->name : "?");
    if (r == IDCANCEL) return;
    char name[104];
    if (r == IDYES) {
        char t[60];
        sn_default_name(t, sizeof t);
        snprintf(name, sizeof name, "Before restoring %.60s (%s)", s->name, t + 9);
        const char *a[4] = { "restore", s->name, "-keep", name };
        sn_run(d, a, 4);
    } else {
        const char *a[2] = { "restore", s->name };
        sn_run(d, a, 2);
    }
}
static void sn_delete(HWND d)
{
    const SnItem *s = sn_find(&g_sn.l, sn_selected(d));
    if (!s) return;
    if (ask(d, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2,
            "Delete the snapshot \"%s\"?\n\nThe disks of the current state and of the other snapshots do not change: what only this "
            "snapshot held is merged into the state that follows it. That copies data and can take a while for a large disk; it "
            "needs free space on the drive (vslop checks first, and keeps 2 GB free).", s->name) != IDYES && !g_selftest) return;
    const char *a[2] = { "delete", s->name };
    sn_run(d, a, 2);
}
/* Combine: every snapshot goes, each disk one image with its current state */
static void sn_combine(HWND d)
{
    if (!g_sn.l.n) return;
    char list[1200];
    size_t k = 0;
    list[0] = 0;
    for (int i = 0; i < g_sn.l.n; i++) {
        int r = i == 12 ? snprintf(list + k, sizeof list - k, "  ... and %d more\n", g_sn.l.n - i)
                        : snprintf(list + k, sizeof list - k, "  - %.60s%s\n", g_sn.l.s[i].name, g_sn.l.s[i].state ? " (and its saved running state)" : "");
        if (r < 0 || (size_t)r >= sizeof list - k) break;
        k += (size_t)r;
        if (i == 12) break;
    }
    /* disks set aside (detach-disk keep, 0.7): merged into their own files
     * too, and no longer part of the snapshots */
    char aside[700];
    aside[0] = 0;
    {
        wchar_t sp[WPATH];
        static char ad[MGR_SNAP_DISKS][MGR_PATH];
        size_t n = 0;
        join_w(sp, g_sn.it->dir, L"snapshots.cfg");
        char *b = read_file_w(sp, 512 * 1024, &n);
        int na = b ? mgr_snap_disks_key(b, n, "aside", ad, MGR_SNAP_DISKS) : 0;
        free(b);
        size_t k2 = 0;
        for (int i = 0; i < na; i++) {
            int r = snprintf(aside + k2, sizeof aside - k2, "%s  - %.80s\n", i ? "" :
                             "\nThese disks were set aside (taken out of the VM with their snapshots kept): each is merged into its own file, "
                             "which then holds the disk as it was last, and leaves the snapshots:\n\n", imp_base(ad[i]));
            if (r < 0 || (size_t)r >= sizeof aside - k2) break;
            k2 += (size_t)r;
        }
    }
    if (ask(d, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2,
            "Combine the disks into one image each?\n\nEvery disk keeps its current state, and every snapshot is deleted - this cannot "
            "be undone. %s %d snapshot%s go%s:\n\n%s%s\nvslop writes a new copy of each disk next to it first and removes the old files "
            "only after switching over, so it needs free space for the disk's data (it checks first) and can take a while.",
            g_sn.l.n == 1 ? "This" : "These", g_sn.l.n, g_sn.l.n == 1 ? "" : "s", g_sn.l.n == 1 ? "es" : "", list, aside) != IDYES && !g_selftest) return;
    const char *a[2] = { "combine", "-yes" };
    sn_run(d, a, 2);
}

static void sn_layout(HWND d)
{
    RECT rc;
    GetClientRect(d, &rc);
    int m = ui_px(d, 10), bw = ui_px(d, 90), bh = ui_px(d, 26), w = rc.right, h = rc.bottom;
    int tw = (w - 3 * m) * 45 / 100, rh = ui_px(d, 34);
    MoveWindow(GetDlgItem(d, IDC_SN_TREE), m, m, tw, h - 3 * m - bh - rh, TRUE);
    MoveWindow(GetDlgItem(d, IDC_SN_INFO), 2 * m + tw, m, w - 3 * m - tw, h - 3 * m - bh - rh, TRUE);
    int pw = g_sn.bar ? (w - 2 * m) / 3 : 0;   /* the marquee at the reason line's right end */
    MoveWindow(GetDlgItem(d, IDC_SN_REASON), m, h - 2 * m - bh - rh, w - 2 * m - (pw ? pw + m : 0), rh, TRUE);
    if (g_sn.bar) MoveWindow(g_sn.bar, w - m - pw, h - 2 * m - bh - rh + rh / 4, pw, rh / 2, TRUE);
    int x = m;
    MoveWindow(GetDlgItem(d, IDC_SN_TAKE), x, h - m - bh, bw, bh, TRUE); x += bw + m / 2;
    MoveWindow(GetDlgItem(d, IDC_SN_RESTORE), x, h - m - bh, bw, bh, TRUE); x += bw + m / 2;
    MoveWindow(GetDlgItem(d, IDC_SN_DELETE), x, h - m - bh, bw, bh, TRUE); x += bw + m / 2;
    MoveWindow(GetDlgItem(d, IDC_SN_COMBINE), x, h - m - bh, bw, bh, TRUE);
    MoveWindow(GetDlgItem(d, IDCANCEL), w - m - bw, h - m - bh, bw, bh, TRUE);
}
static INT_PTR CALLBACK sn_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_INITDIALOG: {
        g_sn.item = *(const VmItem *)l;
        g_sn.it = &g_sn.item;
        g_sn.busy = 0;
        g_sn.last[0] = 0;
        char t[MGR_NAME + 40];
        char fname[MGR_NAME * 3];
        w2u(vm_folder_name(g_sn.it), fname, sizeof fname);
        snprintf(t, sizeof t, "Snapshots of %s", g_sn.it->vm.name[0] ? g_sn.it->vm.name : fname);
        wchar_t wt[MGR_NAME + 40];
        u2w(t, wt, MGR_NAME + 40);
        SetWindowTextW(d, wt);
        ui_explorer_theme(GetDlgItem(d, IDC_SN_TREE));
        g_sn.check[0] = 0;
        g_sn.what[0] = 0;
        g_sn.bar = CreateWindowExW(0, PROGRESS_CLASSW, NULL, WS_CHILD | PBS_MARQUEE, 0, 0, 10, 10, d, NULL, g_inst, NULL);
        sn_check();
        sn_layout(d);
        sn_fill_tree(d);
        return TRUE;
    }
    case WM_ACTIVATE:   /* back to the front: the guest may have started (or stopped) its 3D meanwhile */
        if (LOWORD(w) != WA_INACTIVE && !g_sn.busy && g_sn.it) { sn_check(); sn_info(d); }
        break;
    case WM_SIZE: sn_layout(d); return TRUE;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)l;
        mm->ptMinTrackSize.x = ui_px(d, 520); mm->ptMinTrackSize.y = ui_px(d, 320);
        return TRUE;
    }
    case WM_NOTIFY:
        if (((NMHDR *)l)->idFrom == IDC_SN_TREE && ((NMHDR *)l)->code == TVN_SELCHANGEDW) sn_info(d);
        break;
    case WM_APP_SNDONE: sn_done(d, (SnJob *)l); return TRUE;
    case WM_APP_SNPROG: sn_progress(d, (int)w, (const char *)l); free((void *)l); return TRUE;
    case WM_COMMAND:
        if (g_sn.busy && LOWORD(w) != IDCANCEL) return TRUE;
        switch (LOWORD(w)) {
        case IDC_SN_TAKE: sn_take(d, NULL); return TRUE;
        case IDC_SN_RESTORE: sn_restore(d); return TRUE;
        case IDC_SN_DELETE: sn_delete(d); return TRUE;
        case IDC_SN_COMBINE: sn_combine(d); return TRUE;
        case IDCANCEL:
            if (g_sn.busy) { ask(d, MB_ICONINFORMATION, "vslop is still working on the snapshots; wait for it to finish."); return TRUE; }
            EndDialog(d, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}
static void do_snapshots(void)
{
    int i = selected();
    if (i < 0) return;
    if (!vm_load(&g_vms[i])) { ask(g_main, MB_ICONWARNING, "%s", g_vms[i].err); return; }
    MgrEngineUi eu;   /* an engine without snapshots: the window only for deleting the ones the VM has */
    vm_engine_ui(i, &eu);
    if (!eu.on[MUI_SNAPSHOTS]) {
        if (!vm_has_snaps(g_vms[i].dir)) { ask(g_main, MB_OK | MB_ICONINFORMATION, "Snapshots: %s.", eu.why[MUI_SNAPSHOTS]); return; }
        if (ask(g_main, MB_OKCANCEL | MB_ICONINFORMATION, "Snapshots: %s. The window opens for the snapshots this VM has: the HCS engine runs a "
                "VHD or VHDX disk's snapshots (taken, restored and deleted powered off; the vTPM's state is not part of them), not a VDI's "
                "or a saved state from %s.", eu.why[MUI_SNAPSHOTS], engine_desc(ENGINE_NATIVE)) != IDOK) return;
    }
    DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_SNAPS), g_main, sn_proc, (LPARAM)&g_vms[i]);
    list_refresh(g_vms[i].dir);
}
