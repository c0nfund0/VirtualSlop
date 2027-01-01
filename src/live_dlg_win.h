/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * live_dlg_win.h - the dialog that changes a running VM: a slider per
 * value (its CPUs, its CPU limit; its memory), what it is now and what was
 * chosen beside each, the reason under one that cannot change, and what
 * came of Apply at the bottom. The VM window and vslop-manager both use
 * it, with live_cpu_win.h's and live_mem_win.h's rows.
 *
 * LdOps does the work, on a thread of the dialog's own: read() about every
 * 0.7 s and apply() after Apply or OK may take seconds and never hold up
 * the window's thread. The dialog closes at once; the thread ends when its
 * call returns, and the last user frees the state. A slider counts in
 * steps: value = min + position * step.
 *
 * Tests: test_vmwin_win.c, vslop-manager --selftest (pictures).
 */
#ifndef VSLOP_LIVE_DLG_WIN_H
#define VSLOP_LIVE_DLG_WIN_H
#include <windows.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LD_ROWS 3
#define LD_POLL_MS 700
#define LD_MSG (WM_APP + 60)       /* the thread has news */
#define LD_ID(row, k) (100 + (row) * 10 + (k))   /* k: 0 name, 1 slider, 2 now, 3 new, 4 the line below */
#define LD_STATUS 190
#define LD_APPLY 191

typedef struct {
    int min, max, step, tick;      /* the values; a tick mark every `tick` steps */
    int now, asked;                /* the value there is, and the one asked for (the same once it is done) */
    int can;                       /* 0: greyed, why says it */
    int aux;                       /* the ops' own */
    char why[240];
    char note[200];                /* while now != asked: why it waits (empty: "waiting for the guest"); else said by itself */
} LdRow;
typedef struct {
    const wchar_t *title;
    int nrow;
    const wchar_t *name[LD_ROWS];  /* "&CPUs:" */
    /* on the dialog's thread, no lock held; 1 = r[0..nrow-1] filled, 0 = err says why not */
    int (*read)(void *ctx, LdRow *r, char *err, size_t n);
    /* 1 = taken (msg empty, or something the user must know), 0 = msg says why not */
    int (*apply)(void *ctx, int row, int val, char *msg, size_t n);
    /* row's value as text: the short one ("4 CPUs"), or the line below the slider */
    void (*text)(const LdRow *r, int row, int val, int below, char *out, size_t n);
    void (*done)(void *ctx);       /* frees ctx; or NULL */
} LdOps;

typedef struct {
    const LdOps *ops;
    void *ctx;
    LONG refs;                     /* ld_run(), the dialog, the thread */
    CRITICAL_SECTION cs;           /* the fields up to the blank line */
    HANDLE wake;
    HWND dlg;                      /* NULL: closed */
    LdRow row[LD_ROWS];
    int have;                      /* row[] is filled */
    char err[400];                 /* the last read() failed */
    int job[LD_ROWS];              /* apply this value... */
    unsigned jobs;                 /* ... to these rows */
    int result;                    /* 1 = applied, 2 = refused; 0 once the dialog has seen it */
    char msg[600];

    /* the dialog's own */
    LdRow r[LD_ROWS];
    int shown, touched[LD_ROWS], busy, sent[LD_ROWS], closing, applied, bad;
    unsigned sent_rows;
    char said[600];
} LdState;

static int ld_font_pt = 9;         /* tests: 14 draws it as at 150 % */

static void ld_release(LdState *s)
{
    if (InterlockedDecrement(&s->refs)) return;
    if (s->ops->done) s->ops->done(s->ctx);
    DeleteCriticalSection(&s->cs);
    if (s->wake) CloseHandle(s->wake);
    free(s);
}
static DWORD WINAPI ld_thread(LPVOID p)
{
    LdState *s = (LdState *)p;
    for (;;) {
        int job[LD_ROWS], result = 0, open;
        unsigned jobs;
        char msg[600] = "", err[400] = "";
        LdRow row[LD_ROWS];
        EnterCriticalSection(&s->cs);
        open = s->dlg != NULL;
        jobs = s->jobs;
        s->jobs = 0;
        memcpy(job, s->job, sizeof job);
        LeaveCriticalSection(&s->cs);
        if (!open && !jobs) break;
        for (int i = 0; i < s->ops->nrow; i++) {
            char m[300] = "";
            if (!(jobs >> i & 1)) continue;
            int ok = s->ops->apply(s->ctx, i, job[i], m, sizeof m);
            if (!ok) result = 2;
            else if (!result) result = 1;
            size_t o = strlen(msg);
            if (m[0] && o < sizeof msg - 1) snprintf(msg + o, sizeof msg - o, "%s%s", o ? " " : "", m);
        }
        memset(row, 0, sizeof row);
        int have = s->ops->read(s->ctx, row, err, sizeof err);
        EnterCriticalSection(&s->cs);
        if (have) { memcpy(s->row, row, sizeof row); s->have = 1; s->err[0] = 0; }
        else snprintf(s->err, sizeof s->err, "%s", err[0] ? err : "The VM does not answer.");
        if (result) { s->result = result; memcpy(s->msg, msg, sizeof msg); }
        if (s->dlg) PostMessageW(s->dlg, LD_MSG, 0, 0);
        LeaveCriticalSection(&s->cs);
        WaitForSingleObject(s->wake, LD_POLL_MS);
    }
    ld_release(s);
    return 0;
}

static void ld_set(HWND d, int id, const char *t)   /* only when it differs: no flicker */
{
    wchar_t w[700], o[700] = L"";
    if (!MultiByteToWideChar(CP_UTF8, 0, t, -1, w, 700)) return;
    GetDlgItemTextW(d, id, o, 700);
    if (wcscmp(w, o)) SetDlgItemTextW(d, id, w);
}
static int ld_value(HWND d, const LdState *s, int i)
{
    return s->r[i].min + (int)SendDlgItemMessageW(d, LD_ID(i, 1), TBM_GETPOS, 0, 0) * s->r[i].step;
}
static unsigned ld_changed(HWND d, const LdState *s)
{
    unsigned c = 0;
    for (int i = 0; s->shown && i < s->ops->nrow; i++)
        if (s->r[i].can && s->touched[i] && ld_value(d, s, i) != s->r[i].asked) c |= 1u << i;
    return c;
}
static void ld_show(HWND d, LdState *s)
{
    char t[300], u[420], st[700] = "";
    for (int i = 0; s->shown && i < s->ops->nrow; i++) {
        const LdRow *r = &s->r[i];
        int v = ld_value(d, s, i);
        s->ops->text(r, i, r->now, 0, t, sizeof t);
        snprintf(u, sizeof u, "Now: %s", t);
        ld_set(d, LD_ID(i, 2), u);
        s->ops->text(r, i, v, 0, t, sizeof t);
        snprintf(u, sizeof u, "New: %s", t);
        ld_set(d, LD_ID(i, 3), r->can ? u : "");
        if (r->can) s->ops->text(r, i, v, 1, t, sizeof t);
        ld_set(d, LD_ID(i, 4), r->can ? t : r->why);
        int want = s->busy && (s->sent_rows >> i & 1) ? s->sent[i] : r->asked;
        if (want != r->now && !st[0]) {
            char w[100];
            s->ops->text(r, i, r->now, 0, t, sizeof t);
            s->ops->text(r, i, want, 0, w, sizeof w);
            snprintf(st, sizeof st, "%.100s now, %.90s asked for: %s", t, w, r->note[0] && !s->busy ? r->note : "waiting for the guest");
        } else if (want == r->now && r->note[0] && !st[0]) snprintf(st, sizeof st, "%s", r->note);
    }
    if (s->said[0]) snprintf(st, sizeof st, "%s", s->said);
    else if (!s->busy && s->bad) snprintf(st, sizeof st, "%s", s->err);
    else if ((s->busy && !st[0]) || !s->shown) snprintf(st, sizeof st, "Asking the VM...");
    else if (!st[0] && s->applied) snprintf(st, sizeof st, "Done.");
    ld_set(d, LD_STATUS, st);
    HWND a = GetDlgItem(d, LD_APPLY);
    int on = !s->busy && ld_changed(d, s) != 0;
    if (!on && GetFocus() == a) SendMessageW(d, WM_NEXTDLGCTL, (WPARAM)GetDlgItem(d, IDOK), TRUE);
    if (IsWindowEnabled(a) != on) EnableWindow(a, on);
}
/* the thread's news, on the dialog's thread */
static void ld_news(HWND d, LdState *s)
{
    EnterCriticalSection(&s->cs);
    int result = s->result, have = s->have;
    s->result = 0;
    if (have) memcpy(s->r, s->row, sizeof s->r);
    s->bad = s->err[0] != 0;
    if (result) snprintf(s->said, sizeof s->said, "%s", s->msg);
    LeaveCriticalSection(&s->cs);
    if (result) {
        s->busy = 0;
        s->applied = result == 1;
        for (int i = 0; result == 1 && i < s->ops->nrow; i++)   /* a slider moved meanwhile stays where it is */
            if ((s->sent_rows >> i & 1) && ld_value(d, s, i) == s->sent[i]) s->touched[i] = 0;
        if (result == 1 && s->closing && !s->said[0]) { EndDialog(d, IDOK); return; }
        s->closing = 0;
    }
    for (int i = 0; have && i < s->ops->nrow; i++) {
        const LdRow *r = &s->r[i];
        HWND b = GetDlgItem(d, LD_ID(i, 1));
        int n = r->step > 0 && r->max > r->min ? (r->max - r->min) / r->step : 0;
        if (!s->shown || SendMessageW(b, TBM_GETRANGEMAX, 0, 0) != n) {
            SendMessageW(b, TBM_SETRANGEMIN, FALSE, 0);
            SendMessageW(b, TBM_SETRANGEMAX, TRUE, n);
            SendMessageW(b, TBM_SETTICFREQ, (WPARAM)(r->tick > 0 ? r->tick : 1), 0);
            SendMessageW(b, TBM_SETPAGESIZE, 0, r->tick > 1 ? r->tick : 1);
        }
        if (!s->touched[i] && r->step > 0 && !(s->busy && (s->sent_rows >> i & 1)))
            SendMessageW(b, TBM_SETPOS, TRUE, (r->asked - r->min) / r->step);
        if (IsWindowEnabled(b) != (r->can != 0)) EnableWindow(b, r->can != 0);
    }
    if (have && !s->shown) {   /* the first answer: the keyboard starts on the first slider that moves */
        s->shown = 1;
        for (int i = 0; i < s->ops->nrow; i++)
            if (s->r[i].can) { SendMessageW(d, WM_NEXTDLGCTL, (WPARAM)GetDlgItem(d, LD_ID(i, 1)), TRUE); break; }
    }
    ld_show(d, s);
}
static void ld_apply(HWND d, LdState *s, int close)
{
    if (s->busy) { s->closing |= close; return; }
    unsigned c = ld_changed(d, s);
    if (!c) { if (close) EndDialog(d, IDOK); return; }
    EnterCriticalSection(&s->cs);
    for (int i = 0; i < s->ops->nrow; i++) if (c >> i & 1) s->job[i] = s->sent[i] = ld_value(d, s, i);
    s->jobs = s->sent_rows = c;
    LeaveCriticalSection(&s->cs);
    s->busy = 1;
    s->closing = close;
    s->applied = 0;
    s->said[0] = 0;
    SetEvent(s->wake);
    ld_show(d, s);
}
static INT_PTR CALLBACK ld_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    LdState *s = (LdState *)GetWindowLongPtrW(d, DWLP_USER);
    if (m == WM_INITDIALOG) {
        s = (LdState *)l;
        SetWindowLongPtrW(d, DWLP_USER, (LONG_PTR)s);
        s->dlg = d;
        s->refs += 2;   /* the dialog's and the thread's */
        for (int i = 0; i < s->ops->nrow; i++) EnableWindow(GetDlgItem(d, LD_ID(i, 1)), FALSE);
        HANDLE t = CreateThread(NULL, 0, ld_thread, s, 0, NULL);
        if (t) CloseHandle(t);
        else { InterlockedDecrement(&s->refs); snprintf(s->said, sizeof s->said, "Cannot ask the VM (no thread)."); }
        ld_show(d, s);
        return TRUE;
    }
    if (!s) return FALSE;
    switch (m) {
    case LD_MSG: ld_news(d, s); return TRUE;
    case WM_HSCROLL:
        for (int i = 0; i < s->ops->nrow; i++)
            if ((HWND)l == GetDlgItem(d, LD_ID(i, 1))) s->touched[i] = 1;
        s->said[0] = 0;
        s->applied = 0;
        ld_show(d, s);
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) ld_apply(d, s, 1);
        else if (LOWORD(w) == LD_APPLY) ld_apply(d, s, 0);
        else if (LOWORD(w) == IDCANCEL) EndDialog(d, IDCANCEL);
        return TRUE;
    case WM_NCDESTROY:   /* also when the owner goes */
        SetWindowLongPtrW(d, DWLP_USER, 0);
        EnterCriticalSection(&s->cs);
        s->dlg = NULL;
        LeaveCriticalSection(&s->cs);
        SetEvent(s->wake);
        ld_release(s);
        return FALSE;
    }
    return FALSE;
}

/* ---- the template, built in memory: both programs have it without a
 * resource of their own. Dialog units, so the font's size scales it. */
typedef struct { union { ULONGLONG align; BYTE b[4096]; }; size_t n; WORD items; } LdTpl;   /* the union: aligned (MSVC has no _Alignas in C) */
static void ld_put(LdTpl *t, const void *p, size_t n) { if (t->n + n <= sizeof t->b) { memcpy(t->b + t->n, p, n); t->n += n; } }
static void ld_word(LdTpl *t, WORD v) { ld_put(t, &v, 2); }
static void ld_str(LdTpl *t, const wchar_t *s) { ld_put(t, s, (wcslen(s) + 1) * 2); }
static void ld_item(LdTpl *t, const wchar_t *cls, WORD atom, DWORD style, int x, int y, int cx, int cy, WORD id, const wchar_t *text)
{
    DLGITEMTEMPLATE i = { style | WS_CHILD | WS_VISIBLE, 0, (short)x, (short)y, (short)cx, (short)cy, id };
    t->n = (t->n + 3) & ~(size_t)3;
    ld_put(t, &i, 18);
    if (cls) ld_str(t, cls);
    else { ld_word(t, 0xFFFF); ld_word(t, atom); }
    ld_str(t, text);
    ld_word(t, 0);
    t->items++;
}
#define LD_ROW_H 58
static void ld_template(LdTpl *t, const LdOps *o)
{
    int y = 7;
    memset(t, 0, sizeof *t);
    DLGTEMPLATE h = { DS_SETFONT | DS_MODALFRAME | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU, 0, 0, 0, 0, 300, (short)(7 + o->nrow * LD_ROW_H + 46) };
    ld_put(t, &h, 18);
    ld_word(t, 0);
    ld_word(t, 0);
    ld_str(t, o->title);
    ld_word(t, (WORD)ld_font_pt);
    ld_str(t, L"Segoe UI");
    for (int i = 0; i < o->nrow; i++, y += LD_ROW_H) {
        ld_item(t, NULL, 0x82, SS_LEFT, 7, y, 190, 9, (WORD)LD_ID(i, 0), o->name[i]);
        ld_item(t, TRACKBAR_CLASSW, 0, TBS_HORZ | TBS_AUTOTICKS | TBS_BOTTOM | WS_TABSTOP, 3, y + 9, 200, 20, (WORD)LD_ID(i, 1), L"");
        ld_item(t, NULL, 0x82, SS_LEFT | SS_NOPREFIX, 208, y + 9, 85, 9, (WORD)LD_ID(i, 2), L"");
        ld_item(t, NULL, 0x82, SS_LEFT | SS_NOPREFIX, 208, y + 19, 85, 9, (WORD)LD_ID(i, 3), L"");
        ld_item(t, NULL, 0x82, SS_LEFT | SS_NOPREFIX, 7, y + 31, 286, 26, (WORD)LD_ID(i, 4), L"");
    }
    ld_item(t, NULL, 0x82, SS_LEFT | SS_NOPREFIX, 7, y + 2, 286, 18, LD_STATUS, L"");
    y += 25;
    ld_item(t, NULL, 0x80, BS_DEFPUSHBUTTON | WS_TABSTOP, 131, y, 50, 14, IDOK, L"OK");
    ld_item(t, NULL, 0x80, BS_PUSHBUTTON | WS_TABSTOP, 187, y, 50, 14, IDCANCEL, L"Cancel");
    ld_item(t, NULL, 0x80, BS_PUSHBUTTON | WS_TABSTOP | WS_DISABLED, 243, y, 50, 14, LD_APPLY, L"&Apply");
    ((DLGTEMPLATE *)t->b)->cdit = t->items;
}
/* ctx is the dialog's from here on (ops->done()). modeless: the dialog's
 * window at once, for tests; else NULL when it has closed. */
static HWND ld_run(HWND owner, const LdOps *ops, void *ctx, int modeless)
{
    typedef BOOL (WINAPI *icc_fn)(const INITCOMMONCONTROLSEX *);
    HMODULE cc = LoadLibraryW(L"comctl32.dll");   /* stays loaded: the slider's class */
    FARPROC p = cc ? GetProcAddress(cc, "InitCommonControlsEx") : NULL;
    icc_fn icc;
    INITCOMMONCONTROLSEX ic = { sizeof ic, ICC_BAR_CLASSES };
    memcpy(&icc, &p, sizeof icc);
    if (icc) icc(&ic);
    LdState *s = (LdState *)calloc(1, sizeof *s);
    HWND d = NULL;
    if (!s) { if (ops->done) ops->done(ctx); return NULL; }
    s->ops = ops;
    s->ctx = ctx;
    s->refs = 1;
    InitializeCriticalSection(&s->cs);
    s->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    LdTpl t;
    ld_template(&t, ops);
    if (modeless) d = CreateDialogIndirectParamW(GetModuleHandleW(NULL), (DLGTEMPLATE *)t.b, owner, ld_proc, (LPARAM)s);
    else DialogBoxIndirectParamW(GetModuleHandleW(NULL), (DLGTEMPLATE *)t.b, owner, ld_proc, (LPARAM)s);
    ld_release(s);
    return d;
}

#endif /* VSLOP_LIVE_DLG_WIN_H */
