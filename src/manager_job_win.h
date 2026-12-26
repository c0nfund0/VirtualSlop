/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_job_win.h - a vslop.exe command that may take a while (vslop
 * -create, -resize) run off the UI thread, with a small modal window: what
 * it does, a marquee bar and Cancel. Included once by manager_win.c, after
 * rc_run().
 *
 * Why (owner, 2026-12-25): New VM with a 30 GB disk on a USB drive froze
 * the manager for minutes - vslop -create ran on the UI thread, and a drive
 * without sparse files (exFAT) has the whole size written out. The main
 * window now keeps painting; its input waits, as under any modal dialog.
 *
 * Cancel stops the child (TerminateProcess, rc_cancel()); the caller then
 * cleans up as on a failure. The worker owns nothing but the job, and the
 * UI thread waits for it before the job leaves its stack.
 */
#ifndef VSLOP_MANAGER_JOB_WIN_H
#define VSLOP_MANAGER_JOB_WIN_H

#define WM_APP_JOBDONE (WM_APP + 11)
#define MGR_JOB_CANCELLED (-2)   /* mgr_job_run(): Cancel was pressed */

typedef struct {
    const wchar_t *exe;
    wchar_t *cmd;
    char *out;
    size_t outn;
    long code;
    RcCancel rc;
    HWND win;
    int done;              /* UI thread: WM_APP_JOBDONE arrived */
    DWORD worker_tid;      /* --selftest: the thread that ran it */
} MgrJob;

/* --selftest hooks: press Cancel as soon as the child runs; the thread the
 * last job ran on and how many timer ticks its window had while the child
 * ran (the UI thread kept handling messages); a picture of the window */
static int g_st_job_cancel;
static DWORD g_st_job_tid;
static int g_st_job_ticks;
static wchar_t g_st_job_shot[WPATH];
static int save_bmp(HWND h, const wchar_t *path);

static DWORD WINAPI job_worker(LPVOID p)
{
    MgrJob *j = (MgrJob *)p;
    j->worker_tid = GetCurrentThreadId();
    j->code = rc_run(j->exe, j->cmd, j->out, j->outn, &j->rc);
    PostMessageW(j->win, WM_APP_JOBDONE, 0, 0);
    return 0;
}

static int job_child_runs(MgrJob *j)
{
    EnterCriticalSection(&j->rc.cs);
    int r = j->rc.proc != NULL;
    LeaveCriticalSection(&j->rc.cs);
    return r;
}

static INT_PTR CALLBACK job_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    MgrJob *j = (MgrJob *)GetWindowLongPtrW(d, DWLP_USER);
    switch (m) {
    case WM_INITDIALOG:
        SetWindowLongPtrW(d, DWLP_USER, l);
        SendDlgItemMessageW(d, IDC_JOB_BAR, PBM_SETMARQUEE, TRUE, 30);
        if (g_selftest) SetTimer(d, 1, 100, NULL);
        return TRUE;
    case WM_TIMER:
        if (!j || !job_child_runs(j)) return TRUE;
        g_st_job_ticks++;
        if (g_st_job_shot[0] && g_st_job_ticks == 3) { save_bmp(d, g_st_job_shot); g_st_job_shot[0] = 0; }
        if (g_st_job_cancel && g_st_job_ticks >= 3) { g_st_job_cancel = 0; PostMessageW(d, WM_COMMAND, IDCANCEL, 0); }
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(w) == IDCANCEL && j && !j->done) {
            rc_cancel(&j->rc);
            EnableWindow(GetDlgItem(d, IDCANCEL), FALSE);
            SetDlgItemTextW(d, IDC_JOB_TEXT, L"Stopping...");
        }
        return TRUE;
    case WM_CLOSE:
        PostMessageW(d, WM_COMMAND, IDCANCEL, 0);
        return TRUE;
    case WM_APP_JOBDONE:
        if (j) j->done = 1;
        return TRUE;
    }
    return FALSE;
}

/* Run exe with cmd (as run_capture_exe()) on a worker thread while a modal
 * window over owner says text (UTF-8). Exit code, -1 when it could not
 * start, MGR_JOB_CANCELLED after Cancel (the child stopped). */
static long mgr_job_run(HWND owner, const wchar_t *exe, wchar_t *cmd, const char *text, char *out, size_t outn)
{
    MgrJob j;
    memset(&j, 0, sizeof j);
    j.exe = exe; j.cmd = cmd; j.out = out; j.outn = outn;
    out[0] = 0;
    InitializeCriticalSection(&j.rc.cs);
    HWND top = owner ? owner : g_main;
    j.win = CreateDialogParamW(g_inst, MAKEINTRESOURCEW(IDD_JOB), top, job_proc, (LPARAM)&j);
    HANDLE t = NULL;
    if (j.win) {
        set_text8(j.win, IDC_JOB_TEXT, text);
        t = CreateThread(NULL, 0, job_worker, &j, 0, NULL);
    }
    if (!t) {   /* no window or no thread: as before, on this thread */
        if (j.win) DestroyWindow(j.win);
        HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
        long code = rc_run(exe, cmd, out, outn, NULL);
        SetCursor(old);
        DeleteCriticalSection(&j.rc.cs);
        g_st_job_tid = GetCurrentThreadId();
        return code;
    }
    int enabled = top && IsWindowEnabled(top);
    if (enabled) EnableWindow(top, FALSE);
    ShowWindow(j.win, SW_SHOW);
    int quit = 0;
    WPARAM quit_code = 0;
    while (!j.done) {
        MSG msg;
        BOOL r = GetMessageW(&msg, NULL, 0, 0);
        if (r <= 0) {   /* WM_QUIT: stop the child, end the job, quit after */
            quit = 1; quit_code = r == 0 ? msg.wParam : 0;
            rc_cancel(&j.rc);
            break;
        }
        if (!IsDialogMessageW(j.win, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    if (enabled) EnableWindow(top, TRUE);   /* before the window goes: activation returns to top */
    DestroyWindow(j.win);
    int cancelled = j.rc.cancel;
    DeleteCriticalSection(&j.rc.cs);
    g_st_job_tid = j.worker_tid;
    if (quit) PostQuitMessage((int)quit_code);
    return cancelled ? MGR_JOB_CANCELLED : j.code;
}

#endif /* VSLOP_MANAGER_JOB_WIN_H */
