/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_labels_win.h - groups and tags in vslop-manager's window (0.6;
 * the file and its rules: manager_labels.h):
 *   - labels.cfg read with a VM and written with it (vm_load(), vm_save());
 *   - the list's Group column, the order (by group, or by the column
 *     header clicked) and the "Show:" filter above the list (all VMs, one
 *     group, or one tag);
 *   - Settings > General's Group (a drop-down of the library's groups, or a
 *     new one typed) and Tags (comma-separated).
 * The list's rows are no longer the VMs' order in g_vms: each row's lParam
 * is its VM's index (lbl_vm_of(), lbl_row_of()); selected() goes through
 * it.
 *
 * Included once by src/manager_win.c, after manager_ui_win.h.
 */
#ifndef VSLOP_MANAGER_LABELS_WIN_H
#define VSLOP_MANAGER_LABELS_WIN_H

/* ------------------------------------------------------------ the file */
static void lbl_load(VmItem *it)
{
    wchar_t p[WPATH];
    size_t n = 0;
    memset(&it->vm.lbl, 0, sizeof it->vm.lbl);
    join_w(p, it->dir, L"" MGR_LABELS_FILE);
    char *b = read_file_w(p, MGR_LABELS_MAX_FILE + 1, &n);   /* one byte more: a larger file is refused, not cut */
    if (!b) return;
    mgr_labels_parse(b, n, &it->vm.lbl);
    free(b);
}
/* vm's labels into dir's labels.cfg; none: the file is removed. Read-only
 * labels (a newer manager's, a damaged file) leave the file as it is. */
static int lbl_save(const wchar_t *dir, const MgrVm *vm, char *err, size_t errn)
{
    wchar_t p[WPATH];
    char b[MGR_LABELS_MAX_FILE];
    join_w(p, dir, L"" MGR_LABELS_FILE);
    if (vm->lbl.ro) return 1;
    if (mgr_labels_empty(&vm->lbl)) { DeleteFileW(p); return 1; }
    if (!mgr_labels_write(&vm->lbl, b, sizeof b)) { snprintf(err, errn, MGR_LABELS_FILE ": a group or tag breaks the rules"); return 0; }
    if (!write_file_w(p, b, strlen(b))) { snprintf(err, errn, "cannot write " MGR_LABELS_FILE " (error %lu)", GetLastError()); return 0; }
    return 1;
}

/* ------------------------------------------------------------ the list */
#define LCOL_GROUP 1
#define LCOL_STATE 5
static int g_lbl_sort = LCOL_GROUP, g_lbl_desc;   /* the column the list is ordered by */
static int g_lbl_fkind;                           /* the filter: 0 all, 1 a group, 2 a tag */
static char g_lbl_fval[MGR_GROUP_MAX + 1];
static HWND g_lbl_combo, g_lbl_label;

static int lbl_vm_of(int row)
{
    if (row < 0) return -1;
    LVITEMW lv;
    memset(&lv, 0, sizeof lv);
    lv.mask = LVIF_PARAM;
    lv.iItem = row;
    if (!ListView_GetItem(g_list, &lv)) return -1;
    return lv.lParam >= 0 && lv.lParam < g_nvms ? (int)lv.lParam : -1;
}
static int lbl_row_of(int vi)
{
    LVFINDINFOW f;
    memset(&f, 0, sizeof f);
    f.flags = LVFI_PARAM;
    f.lParam = vi;
    return (int)SendMessageW(g_list, LVM_FINDITEMW, (WPARAM)-1, (LPARAM)&f);
}
/* the VM shows under the filter */
static int lbl_shown(const VmItem *it)
{
    if (g_lbl_fkind == 1) return mgr_label_eq(it->vm.lbl.group, g_lbl_fval);
    if (g_lbl_fkind == 2) return mgr_labels_has_tag(&it->vm.lbl, g_lbl_fval);
    return 1;
}
static const char *lbl_name(const VmItem *it) { return it->vm.name[0] ? it->vm.name : it->dir8; }
static int CALLBACK lbl_cmp(LPARAM a, LPARAM b, LPARAM ctx)
{
    (void)ctx;
    if (a < 0 || b < 0 || a >= g_nvms || b >= g_nvms) return 0;
    const VmItem *x = &g_vms[a], *y = &g_vms[b];
    int r = 0;
    switch (g_lbl_sort) {
    case 0: r = mgr_label_cmp(lbl_name(x), lbl_name(y)); break;
    case LCOL_GROUP:   /* no group first, then by group; the library's order inside one */
        r = !!x->vm.lbl.group[0] - !!y->vm.lbl.group[0];
        if (!r) r = mgr_label_cmp(x->vm.lbl.group, y->vm.lbl.group);
        break;
    case 2: r = mgr_label_cmp(x->vm.os, y->vm.os); break;
    case 3: r = (x->vm.ram_mb > y->vm.ram_mb) - (x->vm.ram_mb < y->vm.ram_mb); break;
    case 4: r = x->vm.cpus - y->vm.cpus; break;
    case LCOL_STATE: r = (run_find(y->dir) >= 0) - (run_find(x->dir) >= 0); break;   /* running first */
    }
    if (g_lbl_desc) r = -r;
    return r ? r : (int)(a - b);
}
static void lbl_sort(void) { ListView_SortItems(g_list, lbl_cmp, 0); }
/* a header click: that column, again reversed */
static void lbl_column_click(int col)
{
    if (col < 0 || col > LCOL_STATE) return;
    if (g_lbl_sort == col) g_lbl_desc = !g_lbl_desc;
    else { g_lbl_sort = col; g_lbl_desc = 0; }
    lbl_sort();
}
/* the Group column only when a VM of the library has a group */
static void lbl_group_column(void)
{
    int any = 0;
    for (int i = 0; i < g_nvms && !any; i++) any = g_vms[i].vm.lbl.group[0] != 0;
    int w = ListView_GetColumnWidth(g_list, LCOL_GROUP);
    if (any && !w) {
        RECT r = { 0, 0, 56, 0 };
        MapDialogRect(g_main, &r);
        ListView_SetColumnWidth(g_list, LCOL_GROUP, r.right);
    } else if (!any && w) ListView_SetColumnWidth(g_list, LCOL_GROUP, 0);
    else return;
    ListView_SetColumnWidth(g_list, LCOL_STATE, LVSCW_AUTOSIZE_USEHEADER);
}
static void lbl_row_text(int row, const VmItem *it)
{
    wchar_t g[MGR_GROUP_MAX + 1];
    u2w(it->vm.lbl.group, g, MGR_GROUP_MAX + 1);
    ListView_SetItemText(g_list, row, LCOL_GROUP, g);
}

/* ------------------------------------------------------------ the filter */
/* "Show:" above the list: All VMs, each group, each tag of the library */
static void lbl_filter_create(void)
{
    g_lbl_label = CreateWindowExW(0, L"STATIC", L"Show:", WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE, 0, 0, 10, 10, g_main,
                                  (HMENU)(INT_PTR)IDC_TAGLABEL, g_inst, NULL);
    g_lbl_combo = CreateWindowExW(0, WC_COMBOBOXW, NULL, WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, 0, 0, 10, 200,
                                  g_main, (HMENU)(INT_PTR)IDC_TAGFILTER, g_inst, NULL);
    HFONT f = (HFONT)SendMessageW(g_main, WM_GETFONT, 0, 0);
    SendMessageW(g_lbl_label, WM_SETFONT, (WPARAM)f, FALSE);
    SendMessageW(g_lbl_combo, WM_SETFONT, (WPARAM)f, FALSE);
    SendMessageW(g_lbl_combo, CB_ADDSTRING, 0, (LPARAM)L"All VMs");
    SendMessageW(g_lbl_combo, CB_SETCURSEL, 0, 0);
}
/* The filter row's height: the closed combo box's window height, unless that
 * is still the height it was made with, its list included (200 or 300: the
 * box shrinks to its field a moment later). field: CB_GETITEMHEIGHT -1. */
static int lbl_row_h(int win, int field)
{
    int most = field + field / 2 + 8;
    return field > 0 && (win > most || win < field) ? field + 6 : win;
}
/* the filter row from top; the list's new top */
static int lbl_layout(int top, int m, int width)
{
    if (!g_lbl_combo) return top;
    RECT r;
    int lw = ui_px(g_main, 40), cw = ui_px(g_main, 240);
    if (cw > width - lw - 2 * m) cw = width - lw - 2 * m;
    MoveWindow(g_lbl_combo, m + lw, top, cw, ui_px(g_main, 300), TRUE);
    GetWindowRect(g_lbl_combo, &r);
    int h = lbl_row_h(r.bottom - r.top, (int)SendMessageW(g_lbl_combo, CB_GETITEMHEIGHT, (WPARAM)-1, 0));
    MoveWindow(g_lbl_label, m, top, lw, h, TRUE);
    return top + h + m / 2;
}
/* the combo's entries: name lists of the library, each once, sorted;
 * the entry that was chosen stays chosen, else All VMs */
#define LBL_FILTER_MAX 200
static void lbl_filter_fill(void)
{
    if (!g_lbl_combo) return;
    static char names[LBL_FILTER_MAX][MGR_GROUP_MAX + 1];
    static int kind[LBL_FILTER_MAX];
    int n = 0;
    for (int i = 0; i < g_nvms; i++) {
        const MgrLabels *lb = &g_vms[i].vm.lbl;
        for (int t = -1; t < lb->ntag; t++) {
            const char *s = t < 0 ? lb->group : lb->tag[t];
            int k = t < 0 ? 1 : 2, dup = 0;
            if (!s[0]) continue;
            for (int j = 0; j < n && !dup; j++) dup = kind[j] == k && mgr_label_eq(names[j], s);
            if (dup || n >= LBL_FILTER_MAX) continue;
            snprintf(names[n], sizeof names[n], "%s", s);
            kind[n++] = k;
        }
    }
    for (int i = 1; i < n; i++)   /* groups first, then tags; each by name */
        for (int j = i; j > 0 && (kind[j - 1] > kind[j] || (kind[j - 1] == kind[j] && mgr_label_cmp(names[j - 1], names[j]) > 0)); j--) {
            char t[MGR_GROUP_MAX + 1];
            int tk = kind[j];
            memcpy(t, names[j], sizeof t); memcpy(names[j], names[j - 1], sizeof t); memcpy(names[j - 1], t, sizeof t);
            kind[j] = kind[j - 1]; kind[j - 1] = tk;
        }
    SendMessageW(g_lbl_combo, CB_RESETCONTENT, 0, 0);
    SendMessageW(g_lbl_combo, CB_ADDSTRING, 0, (LPARAM)L"All VMs");
    int sel = 0;
    for (int i = 0; i < n; i++) {
        wchar_t w[MGR_GROUP_MAX + 16], nw[MGR_GROUP_MAX + 1];
        u2w(names[i], nw, MGR_GROUP_MAX + 1);
        _snwprintf(w, MGR_GROUP_MAX + 16, L"%ls %ls", kind[i] == 1 ? L"Group:" : L"Tag:", nw);
        w[MGR_GROUP_MAX + 15] = 0;
        int at = (int)SendMessageW(g_lbl_combo, CB_ADDSTRING, 0, (LPARAM)w);
        if (g_lbl_fkind == kind[i] && mgr_label_eq(g_lbl_fval, names[i])) sel = at;
    }
    if (!sel) g_lbl_fkind = 0;
    SendMessageW(g_lbl_combo, CB_SETCURSEL, (WPARAM)sel, 0);
}
static void list_refresh(const wchar_t *keep);
/* the combo's choice: the filter, and the list again */
static void lbl_filter_pick(void)
{
    int at = (int)SendMessageW(g_lbl_combo, CB_GETCURSEL, 0, 0);
    wchar_t w[MGR_GROUP_MAX + 16];
    g_lbl_fkind = 0;
    g_lbl_fval[0] = 0;
    if (at > 0 && SendMessageW(g_lbl_combo, CB_GETLBTEXTLEN, (WPARAM)at, 0) < MGR_GROUP_MAX + 16 &&
        SendMessageW(g_lbl_combo, CB_GETLBTEXT, (WPARAM)at, (LPARAM)w) > 0) {
        int grp = !wcsncmp(w, L"Group: ", 7), tag = !wcsncmp(w, L"Tag: ", 5);
        if (grp || tag) {
            w2u(w + (grp ? 7 : 5), g_lbl_fval, sizeof g_lbl_fval);
            g_lbl_fkind = grp ? 1 : 2;
        }
    }
    list_refresh(NULL);
}
/* the filter as the status line says it ("" without one) */
static void lbl_filter_text(wchar_t *out, int n)
{
    wchar_t v[MGR_GROUP_MAX + 1];
    out[0] = 0;
    if (!g_lbl_fkind) return;
    u2w(g_lbl_fval, v, MGR_GROUP_MAX + 1);
    _snwprintf(out, (size_t)n, L"  -  shown: %ls %ls", g_lbl_fkind == 1 ? L"group" : L"tag", v);
    out[n - 1] = 0;
}

/* ------------------------------------------------------------ Settings */
/* General's Group and Tags; read-only labels are shown but cannot change */
static void lbl_settings_init(HWND d, const MgrVm *vm)
{
    HWND cb = GetDlgItem(d, IDC_GEN_GROUP);
    for (int i = 0; i < g_nvms; i++) {
        const char *g = g_vms[i].vm.lbl.group;
        wchar_t w[MGR_GROUP_MAX + 1];
        if (!g[0] || !u2w(g, w, MGR_GROUP_MAX + 1)) continue;
        if (SendMessageW(cb, CB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)w) == CB_ERR) SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)w);
    }
    SendMessageW(cb, CB_LIMITTEXT, MGR_GROUP_MAX, 0);
    set_text8(d, IDC_GEN_GROUP, vm->lbl.group);
    char t[MGR_TAGS * (MGR_TAG_MAX + 2) + 1];
    mgr_tags_text(&vm->lbl, t, sizeof t);
    set_text8(d, IDC_GEN_TAGS, t);
    SendDlgItemMessageW(d, IDC_GEN_TAGS, EM_LIMITTEXT, sizeof t - 1, 0);
    if (vm->lbl.ro) { EnableWindow(cb, FALSE); EnableWindow(GetDlgItem(d, IDC_GEN_TAGS), FALSE); }
}
/* OK: the fields into v->lbl. 1 = ok; 0 = said why, focus on the field */
static int lbl_settings_store(HWND d, MgrVm *v)
{
    if (v->lbl.ro) return 1;
    char g[4 * MGR_GROUP_MAX + 1], t[WPATH], why[160];
    MgrLabels lb = v->lbl;
    get_text8(d, IDC_GEN_GROUP, g, sizeof g);
    if (!mgr_labels_set_group(&lb, g, why, sizeof why)) {
        ask(d, MB_OK | MB_ICONWARNING, "Group: %s.", why);
        ui_set_page(d, PG_GENERAL); SetFocus(GetDlgItem(d, IDC_GEN_GROUP));
        return 0;
    }
    get_text8(d, IDC_GEN_TAGS, t, sizeof t);
    if (!mgr_tags_parse(t, &lb, why, sizeof why)) {
        ask(d, MB_OK | MB_ICONWARNING, "%s Separate tags with commas; at most %d, each up to %d bytes.", why, MGR_TAGS, MGR_TAG_MAX);
        ui_set_page(d, PG_GENERAL); SetFocus(GetDlgItem(d, IDC_GEN_TAGS));
        return 0;
    }
    v->lbl = lb;
    return 1;
}

#endif /* VSLOP_MANAGER_LABELS_WIN_H */
