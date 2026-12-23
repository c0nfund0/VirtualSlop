/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_cmdline_win.h - "Show command line..." (0.6): the command
 * vslop-manager starts the selected VM with, ready to copy, for cmd.exe or
 * PowerShell, as run (-config) or expanded (the options vm.cfg holds). The
 * text is manager_cmdline.h's, from the very arguments vm_start() runs
 * (vm_run_strings(), mgr_run_args()); credentials show as <hidden>.
 * Opened from the list's right-click menu and from the details pane's
 * "Command line" link.
 *
 * Included once by src/manager_win.c, before manager_vmops_win.h (its menu).
 */
#ifndef VSLOP_MANAGER_CMDLINE_WIN_H
#define VSLOP_MANAGER_CMDLINE_WIN_H
#include "manager_cmdline.h"

/* it's command for shell (MGR_SH_*), expanded or not, into out. 1 = ok,
 * *fl the notes' flags; 0 = err says why. vm.cfg is read again for the
 * expanded form: the file vslop would read. */
static int cl_text_for(const VmItem *it, int shell, int expanded, char *out, size_t outn, unsigned *fl, char *err, size_t errn)
{
    static char exe8[WPATH], cfg8[WPATH];
    char fname[MGR_NAME * 3];
    *fl = 0;
    if (!it->ok) { snprintf(err, errn, "%s", it->err); return 0; }
    vm_run_strings(it, exe8, cfg8, fname);
    char *cfgt = NULL;
    size_t n = 0;
    if (expanded) {
        wchar_t p[WPATH];
        join_w(p, it->dir, L"vm.cfg");
        cfgt = read_file_w(p, CFG_MAX_FILE, &n);
        if (!cfgt) { snprintf(err, errn, "vm.cfg cannot be read (or is larger than 64 KB)"); return 0; }
    }
    int ok = mgr_show_cmdline(&it->vm, fname, exe8, cfg8, cfgt ? cfgt : "", n, shell, expanded, out, outn, fl, err, errn);
    free(cfgt);
    return ok;
}

typedef struct { const VmItem *it; int shell, expanded; } ClDlg;
static ClDlg g_cl;
static char g_cl_text[40000];   /* what Copy copies: the text shown */
static HFONT g_cl_font;
static void cl_show(HWND d)
{
    static char notes[2000];
    char err[600];
    unsigned fl = 0;
    if (!cl_text_for(g_cl.it, g_cl.shell, g_cl.expanded, g_cl_text, sizeof g_cl_text, &fl, err, sizeof err)) {
        snprintf(g_cl_text, sizeof g_cl_text, "%s", "");
        set_text8(d, IDC_CMD_TEXT, "");
        set_text8(d, IDC_CMD_NOTE, err);
        EnableWindow(GetDlgItem(d, IDC_CMD_COPY), FALSE);
        return;
    }
    mgr_show_notes(fl, notes, sizeof notes);
    set_text8(d, IDC_CMD_TEXT, g_cl_text);
    set_text8(d, IDC_CMD_NOTE, notes);
    EnableWindow(GetDlgItem(d, IDC_CMD_COPY), TRUE);
}
/* text to the clipboard as Unicode. 1 = done */
static int cl_copy(HWND owner, const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return 0;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (size_t)n * sizeof(wchar_t));
    if (!g) return 0;
    wchar_t *w = (wchar_t *)GlobalLock(g);
    int ok = w && MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) > 0;
    GlobalUnlock(g);
    if (!ok || !OpenClipboard(owner)) { GlobalFree(g); return 0; }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, g)) { GlobalFree(g); ok = 0; }
    CloseClipboard();
    return ok;
}
static INT_PTR CALLBACK cl_proc(HWND d, UINT m, WPARAM w, LPARAM l)
{
    (void)l;
    switch (m) {
    case WM_INITDIALOG: {
        char intro[MGR_PATH * 2 + 300];
        const VmItem *it = g_cl.it;
        snprintf(intro, sizeof intro, "vslop-manager starts \"%s\" with this command. vslop start \"%s\" runs the same, and also finds its USB devices.",
                 lbl_name(it), lbl_name(it));
        set_text8(d, IDC_CMD_INTRO, intro);
        CheckRadioButton(d, IDC_CMD_SHCMD, IDC_CMD_SHPS, g_cl.shell == MGR_SH_PS ? IDC_CMD_SHPS : IDC_CMD_SHCMD);
        CheckDlgButton(d, IDC_CMD_EXPAND, g_cl.expanded ? BST_CHECKED : BST_UNCHECKED);
        if (g_cl_font) DeleteObject(g_cl_font);
        g_cl_font = CreateFontW(-MulDiv(9, (int)dpi_of(d), 72), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY,
                                FIXED_PITCH | FF_MODERN, L"Consolas");
        SendDlgItemMessageW(d, IDC_CMD_TEXT, WM_SETFONT, (WPARAM)g_cl_font, FALSE);
        cl_show(d);
        return TRUE;
    }
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case IDC_CMD_SHCMD: case IDC_CMD_SHPS: case IDC_CMD_EXPAND:
            g_cl.shell = IsDlgButtonChecked(d, IDC_CMD_SHPS) == BST_CHECKED ? MGR_SH_PS : MGR_SH_CMD;
            g_cl.expanded = IsDlgButtonChecked(d, IDC_CMD_EXPAND) == BST_CHECKED;
            cl_show(d);
            return TRUE;
        case IDC_CMD_COPY:
            if (g_cl_text[0] && cl_copy(d, g_cl_text)) SetDlgItemTextW(d, IDC_CMD_COPY, L"Copied");
            return TRUE;
        case IDOK: case IDCANCEL: EndDialog(d, IDCANCEL); return TRUE;
        }
        break;
    }
    return FALSE;
}
static void do_cmdline(void)
{
    int i = selected();
    if (i < 0) return;
    static VmItem copy;   /* g_vms is read again by list_refresh() meanwhile */
    copy = g_vms[i];
    g_cl.it = &copy;
    DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_CMDLINE), g_main, cl_proc, 0);
}

#endif /* VSLOP_MANAGER_CMDLINE_WIN_H */
