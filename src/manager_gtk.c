/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_gtk.c - vslop-manager for Linux: the main window. The same look,
 * layout and wording as the Windows manager (src/manager_win.c), on the
 * same VM folders and vm.cfg; manager_gtk.h says how the files divide the
 * work and what rules they keep.
 *
 *   vslop-manager [--library DIR]
 *   vslop-manager --selftest DIR [--iso FILE]    see manager_gtk_test.c
 *
 * The window is a view of what the folders say: every two seconds (and
 * after each action) a worker thread reads the library again and the list
 * takes over what changed, so a VM started or stopped by `vslop start` in
 * a terminal, by a guest's own shutdown or by another manager shows too.
 */
#include "manager_gtk.h"
#include "version.h"
#include <locale.h>

GtkWidget *gm_main;
int gm_selftest;

static GmList g_l;                     /* the library as last read; replaced by scan_done() on the UI thread */
static GtkWidget *g_tree, *g_filter, *g_search, *g_details, *g_status, *g_info, *g_info_text;
static GtkListStore *g_store;
static GtkTreeViewColumn *g_col_group;
static int g_scanning, g_again, g_tick, g_filling;
static char g_want[MGR_PATH];          /* select this folder after the next read */
static char g_sel[MGR_PATH];           /* the selected VM's folder */
static int g_fkind;                    /* the filter: 0 all, 1 a group, 2 a tag */
static char g_fval[MGR_GROUP_MAX + 1];

/* What this manager is doing to a VM, beside what its folder says */
typedef struct { const char *busy; int recording; } VmUi;
static GHashTable *g_ui;               /* folder -> VmUi */
static VmUi *ui_of(const char *dir)
{
    VmUi *u = (VmUi *)g_hash_table_lookup(g_ui, dir);
    if (!u) { u = g_new0(VmUi, 1); g_hash_table_insert(g_ui, g_strdup(dir), u); }
    return u;
}

enum { TB_NEW, TB_IMPORT, TB_SETTINGS, TB_SNAPS, TB_START, TB_PAUSE, TB_SHUTDOWN, TB_STOP, TB_RESET, TB_SHOT, TB_REC, TB_CAPTS,
       TB_LOG, TB_FOLDER, TB_DELETE, TB_PREFS, TB_N };
static const struct { int id, icon; const char *text, *tip; } g_tb_def[] = {
    { TB_NEW, IC_NEW, "New", "Create a new VM" },
    { TB_IMPORT, IC_IMPORT, "Import", "Import an appliance (OVA, OVF) from VirtualBox or another program" },
    { -1, 0, NULL, NULL },
    { TB_SETTINGS, IC_SETTINGS, "Settings", "Change the selected VM's hardware and options" },
    { TB_SNAPS, IC_SNAP, "Snapshots", "Take, restore and delete snapshots of the VM's disks; while it runs, Take and Restore include its running state" },
    { -1, 0, NULL, NULL },
    { TB_START, IC_START, "Start", "Start the selected VM (Enter, double-click)" },
    { TB_PAUSE, IC_PAUSE, "Pause", "Pause the running VM (its CPUs stop, nothing is lost); again to resume" },
    { TB_SHUTDOWN, IC_SHUTDOWN, "Shut down", "Press the VM's power button: the guest shuts down" },
    { TB_STOP, IC_STOP, "Stop", "Turn the VM off at once (unsaved work in the guest is lost)" },
    { TB_RESET, IC_RESET, "Reset", "Reset the VM, like a PC's reset button" },
    { TB_SHOT, IC_SHOT, "Screenshot", "Save a picture of the running VM's screen (the VM's capture folder)" },
    { TB_REC, IC_REC, "Record", "Record the running VM's screen and sound into a video; again to stop" },
    { TB_CAPTS, IC_CAPTS, "Captures", "Open the folder of the VM's screenshots and recordings" },
    { -1, 0, NULL, NULL },
    { TB_LOG, IC_LOG, "Log", "vslop's messages for this VM" },
    { TB_FOLDER, IC_FOLDER, "Folder", "Open the VM's folder" },
    { TB_DELETE, IC_DELETE, "Delete", "Delete the VM (Del)" },
    { -1, 0, NULL, NULL },
    { TB_PREFS, IC_PREFS, "Preferences", "Where VMs are kept, the UEFI firmware" },
};
static GtkToolItem *g_tb[TB_N];

static void update_buttons(void);
static void details_update(void);

/* ------------------------------------------------------------ small widgets */
GtkWidget *gm_label(const char *text)
{
    GtkWidget *w = gtk_label_new(NULL);
    gtk_label_set_text(GTK_LABEL(w), text);
    gtk_label_set_xalign(GTK_LABEL(w), 0);
    return w;
}
GtkWidget *gm_note(const char *text)
{
    GtkWidget *w = gm_label(text);
    gtk_label_set_line_wrap(GTK_LABEL(w), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(w), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars(GTK_LABEL(w), 60);
    gtk_style_context_add_class(gtk_widget_get_style_context(w), "gm-note");
    return w;
}
GtkWidget *gm_entry(const char *text, int chars)
{
    GtkWidget *w = gtk_entry_new();
    char *t = gm_text(text, 1);
    gtk_entry_set_text(GTK_ENTRY(w), t);
    g_free(t);
    if (chars) gtk_entry_set_width_chars(GTK_ENTRY(w), chars);
    else gtk_widget_set_hexpand(w, TRUE);
    gtk_entry_set_activates_default(GTK_ENTRY(w), TRUE);
    return w;
}
GtkWidget *gm_check(const char *text, int on)
{
    GtkWidget *w = gtk_check_button_new_with_mnemonic(text), *l = gtk_bin_get_child(GTK_BIN(w));
    if (GTK_IS_LABEL(l) && strlen(text) > 40) { gtk_label_set_line_wrap(GTK_LABEL(l), TRUE); gtk_label_set_max_width_chars(GTK_LABEL(l), 64); gtk_label_set_xalign(GTK_LABEL(l), 0); }
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(w), on);
    return w;
}
GtkWidget *gm_combo(const char *const *items, int n, int sel)
{
    GtkWidget *w = gtk_combo_box_text_new();
    for (int i = 0; i < n; i++) gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(w), items[i]);
    gtk_combo_box_set_active(GTK_COMBO_BOX(w), sel);
    return w;
}
const char *gm_get(GtkWidget *e) { return gtk_entry_get_text(GTK_ENTRY(e)); }
int gm_on(GtkWidget *c) { return gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(c)); }
int gm_sel(GtkWidget *c) { return gtk_combo_box_get_active(GTK_COMBO_BOX(c)); }
void gm_grid(GtkWidget *grid, int row, const char *label, GtkWidget *w)
{
    if (label) {
        GtkWidget *l = gtk_label_new_with_mnemonic(label);
        gtk_label_set_xalign(GTK_LABEL(l), 0);
        gtk_label_set_mnemonic_widget(GTK_LABEL(l), GTK_IS_BOX(w) ? NULL : w);
        gtk_grid_attach(GTK_GRID(grid), l, 0, row, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), w, 1, row, 1, 1);
    } else gtk_grid_attach(GTK_GRID(grid), w, 0, row, 2, 1);
}
static void file_pick(GtkWidget *b, gpointer u)
{
    GtkWidget *entry = GTK_WIDGET(u), *top = gtk_widget_get_toplevel(b);
    int folder = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "folder"));
    const char *title = (const char *)g_object_get_data(G_OBJECT(b), "title"), *fn = (const char *)g_object_get_data(G_OBJECT(b), "filter"),
        *pat = (const char *)g_object_get_data(G_OBJECT(b), "patterns");
    GtkWidget *d = gtk_file_chooser_dialog_new(title, GTK_WINDOW(top), folder ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER : GTK_FILE_CHOOSER_ACTION_OPEN,
                                               "_Cancel", GTK_RESPONSE_CANCEL, "_Open", GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_ACCEPT);
    if (gm_get(entry)[0] == '/') gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(d), gm_get(entry));
    if (fn && !folder) {
        GtkFileFilter *f = gtk_file_filter_new(), *all = gtk_file_filter_new();
        char **p = g_strsplit(pat, ";", -1);
        gtk_file_filter_set_name(f, fn);
        for (int i = 0; p[i]; i++) gtk_file_filter_add_pattern(f, p[i]);
        g_strfreev(p);
        gtk_file_filter_set_name(all, "All files");
        gtk_file_filter_add_pattern(all, "*");
        gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(d), f);
        gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(d), all);
    }
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_ACCEPT) {
        char *f = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(d));
        if (f && g_utf8_validate(f, -1, NULL)) gtk_entry_set_text(GTK_ENTRY(entry), f);
        g_free(f);
    }
    gtk_widget_destroy(d);
}
/* entry with Browse...; patterns "*.iso;*.ISO" */
GtkWidget *gm_file_row(GtkWidget *entry, const char *title, const char *filter, const char *patterns, int folder)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6), *b = gtk_button_new_with_label("Browse...");
    gtk_widget_set_hexpand(entry, TRUE);
    gtk_box_pack_start(GTK_BOX(box), entry, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), b, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(b), "title", (gpointer)title);
    g_object_set_data(G_OBJECT(b), "filter", (gpointer)filter);
    g_object_set_data(G_OBJECT(b), "patterns", (gpointer)patterns);
    g_object_set_data(G_OBJECT(b), "folder", GINT_TO_POINTER(folder));
    g_signal_connect(b, "clicked", G_CALLBACK(file_pick), entry);
    return box;
}
GtkWidget *gm_text_view(GtkWidget **view, int mono)
{
    GtkWidget *s = gtk_scrolled_window_new(NULL, NULL), *v = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(v), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(v), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(v), mono);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(v), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(v), 8);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(v), 8);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(v), 6);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(s), GTK_SHADOW_IN);
    gtk_container_add(GTK_CONTAINER(s), v);
    gtk_widget_set_vexpand(s, TRUE);
    gtk_widget_set_hexpand(s, TRUE);
    *view = v;
    return s;
}
GtkWidget *gm_dialog(GtkWindow *parent, const char *title, const char *ok)
{
    GtkWidget *d = gtk_dialog_new();
    gtk_window_set_title(GTK_WINDOW(d), title);
    gtk_window_set_transient_for(GTK_WINDOW(d), parent);
    gtk_window_set_modal(GTK_WINDOW(d), TRUE);
    gtk_window_set_destroy_with_parent(GTK_WINDOW(d), TRUE);
    if (ok) {
        gtk_dialog_add_button(GTK_DIALOG(d), "Cancel", GTK_RESPONSE_CANCEL);
        gtk_dialog_add_button(GTK_DIALOG(d), ok, GTK_RESPONSE_OK);
        gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_OK);
    } else gtk_dialog_add_button(GTK_DIALOG(d), "Close", GTK_RESPONSE_CANCEL);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(d));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_set_spacing(GTK_BOX(box), 10);
    return d;
}
int gm_dlg_run(GtkWidget *d, const char *name)
{
    return gm_selftest ? gm_test_dialog(d, name) : gtk_dialog_run(GTK_DIALOG(d));
}
static int message(GtkWindow *parent, GtkMessageType t, const char *yes, char *text)
{
    char *c = gm_text(text, 0);
    int r;
    g_free(text);
    if (gm_selftest) { r = gm_test_ask(c); g_free(c); return r; }
    GtkWidget *d = gtk_message_dialog_new(parent, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, t, GTK_BUTTONS_NONE, "%s", c);
    g_free(c);
    gtk_window_set_title(GTK_WINDOW(d), "VirtualSlop VM Manager");
    if (yes) {
        gtk_dialog_add_button(GTK_DIALOG(d), "Cancel", GTK_RESPONSE_CANCEL);
        gtk_dialog_add_button(GTK_DIALOG(d), yes, GTK_RESPONSE_YES);
        gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_CANCEL);
    } else gtk_dialog_add_button(GTK_DIALOG(d), "OK", GTK_RESPONSE_YES);
    r = gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_YES;
    gtk_widget_destroy(d);
    return r;
}
int gm_say(GtkWindow *parent, GtkMessageType t, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *s = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    return message(parent, t, NULL, s);
}
int gm_ask(GtkWindow *parent, const char *yes, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *s = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    return message(parent, GTK_MESSAGE_WARNING, yes, s);
}
static GtkWindow *mainw(void) { return GTK_WINDOW(gm_main); }
void gm_libargs(const char **a, int *n) { a[(*n)++] = "--library"; a[(*n)++] = gm_env.library; }

/* ------------------------------------------------------------ the list */
enum { C_DIR, C_NAME, C_GROUP, C_TYPE, C_MEM, C_CPUS, C_STATE, C_ICON, C_DOT, C_RAMN, C_ORDER, C_NCOL };

static const GmVm *vm_of(const char *dir)
{
    for (int i = 0; i < g_l.n; i++) if (!strcmp(g_l.v[i].dir, dir)) return &g_l.v[i];
    return NULL;
}
const GmVm *gm_selected(void) { return g_sel[0] ? vm_of(g_sel) : NULL; }

static const char *state_of(const GmVm *v, int *dot)
{
    const VmUi *u = ui_of(v->dir);
    *dot = !v->ok && !v->running ? IC_DOT_ERR : u->busy || v->paused > 0 ? IC_DOT_BUSY : v->running ? IC_DOT_RUN : v->saved ? IC_DOT_BUSY : IC_DOT_STOP;
    if (u->busy) return u->busy;
    if (v->running && v->paused <= 0 && u->recording) return "running, recording";
    return gm_state_text(v);
}
static int shown(const GmVm *v)
{
    if (g_fkind == 1 && !mgr_label_eq(v->vm.lbl.group, g_fval)) return 0;
    if (g_fkind == 2 && !mgr_labels_has_tag(&v->vm.lbl, g_fval)) return 0;
    char *q = g_utf8_casefold(gm_get(g_search), -1), *n = gm_text(gm_vm_name(v), 1), *h = g_utf8_casefold(n, -1);
    char *dt = gm_text(v->vm.desc, 1), *dh = g_utf8_casefold(dt, -1);
    int r = !*q || strstr(h, q) || strstr(dh, q);
    g_free(q); g_free(n); g_free(h); g_free(dt); g_free(dh);
    return r;
}
static void row_set(GtkTreeIter *it, const GmVm *v, int order)
{
    char mem[40] = "", cpus[16] = "";
    int dot;
    const char *st = state_of(v, &dot);
    if (v->ok) {
        snprintf(mem, sizeof mem, "%u MB", v->vm.ram_mb ? v->vm.ram_mb : 512);
        snprintf(cpus, sizeof cpus, "%d", v->vm.cpus ? v->vm.cpus : 1);
    }
    char *name = gm_text(gm_vm_name(v), 1), *grp = gm_text(v->vm.lbl.group, 1);
    gtk_list_store_set(g_store, it, C_DIR, v->dir, C_NAME, name, C_GROUP, grp, C_TYPE, v->vm.os[0] ? mgr_os_names[mgr_os_index(v->vm.os)] : "",
                       C_MEM, mem, C_CPUS, cpus, C_STATE, st, C_ICON, gm_os_icon(v), C_DOT, dot, C_RAMN, (int)v->vm.ram_mb, C_ORDER, order, -1);
    g_free(name);
    g_free(grp);
}
/* the store's rows are the shown VMs, in the library's order; values are
 * changed in place while they are the same VMs, so the list does not jump */
static void list_fill(void)
{
    GtkTreeIter it;
    int same = 1, any = 0, k = 0;
    gboolean ok = gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_store), &it);
    int *show = g_new0(int, (gsize)g_l.n + 1);
    for (int i = 0; i < g_l.n; i++) { show[i] = shown(&g_l.v[i]); any |= g_l.v[i].vm.lbl.group[0] != 0; }
    for (int i = 0; i < g_l.n && same; i++) {
        char *d = NULL;
        if (!show[i]) continue;
        if (!ok) { same = 0; break; }
        gtk_tree_model_get(GTK_TREE_MODEL(g_store), &it, C_DIR, &d, -1);
        same = d && !strcmp(d, g_l.v[i].dir);
        g_free(d);
        ok = gtk_tree_model_iter_next(GTK_TREE_MODEL(g_store), &it);
    }
    if (ok) same = 0;
    g_filling = 1;
    if (!same) gtk_list_store_clear(g_store);
    ok = same && gtk_tree_model_get_iter_first(GTK_TREE_MODEL(g_store), &it);
    for (int i = 0; i < g_l.n; i++) {
        if (!show[i]) continue;
        if (!same) gtk_list_store_append(g_store, &it);
        else if (!ok) break;
        row_set(&it, &g_l.v[i], k++);
        if (same) ok = gtk_tree_model_iter_next(GTK_TREE_MODEL(g_store), &it);
    }
    g_free(show);
    gtk_tree_view_column_set_visible(g_col_group, any);
    /* the selection: kept, else the first row */
    GtkTreeModel *m = gtk_tree_view_get_model(GTK_TREE_VIEW(g_tree));
    GtkTreeSelection *s = gtk_tree_view_get_selection(GTK_TREE_VIEW(g_tree));
    int found = 0;
    for (ok = gtk_tree_model_get_iter_first(m, &it); ok && !found; ) {
        char *d = NULL;
        gtk_tree_model_get(m, &it, C_DIR, &d, -1);
        found = d && !strcmp(d, g_sel);
        g_free(d);
        if (!found) ok = gtk_tree_model_iter_next(m, &it);
    }
    if (!found) ok = gtk_tree_model_get_iter_first(m, &it);
    if (ok) {
        if (!gtk_tree_selection_iter_is_selected(s, &it)) {
            GtkTreePath *p = gtk_tree_model_get_path(m, &it);
            gtk_tree_view_set_cursor(GTK_TREE_VIEW(g_tree), p, NULL, FALSE);
            gtk_tree_path_free(p);
        }
        char *d = NULL;
        gtk_tree_model_get(m, &it, C_DIR, &d, -1);
        snprintf(g_sel, sizeof g_sel, "%s", d ? d : "");
        g_free(d);
    } else g_sel[0] = 0;
    g_filling = 0;
}
static int name_cmp(const void *a, const void *b) { return g_ascii_strcasecmp(*(char *const *)a, *(char *const *)b); }
/* "Show:": All VMs, each group, each tag of the library; the choice stays */
static void filter_fill(void)
{
    static char *last;
    GPtrArray *grp = g_ptr_array_new_with_free_func(g_free), *tag = g_ptr_array_new_with_free_func(g_free);
    for (int i = 0; i < g_l.n; i++) {
        const MgrLabels *lb = &g_l.v[i].vm.lbl;
        for (int t = -1; t < lb->ntag; t++) {
            const char *s = t < 0 ? lb->group : lb->tag[t];
            GPtrArray *a = t < 0 ? grp : tag;
            int dup = !s[0];
            for (guint k = 0; k < a->len && !dup; k++) dup = mgr_label_eq((const char *)a->pdata[k], s);
            if (!dup) g_ptr_array_add(a, g_strdup(s));
        }
    }
    if (grp->len) qsort(grp->pdata, grp->len, sizeof grp->pdata[0], name_cmp);
    if (tag->len) qsort(tag->pdata, tag->len, sizeof tag->pdata[0], name_cmp);
    GString *all = g_string_new(NULL);
    for (guint i = 0; i < grp->len + tag->len; i++) g_string_append_printf(all, "%c%s\n", i < grp->len ? 'g' : 't', (char *)(i < grp->len ? grp->pdata[i] : tag->pdata[i - grp->len]));
    if (!last || strcmp(last, all->str)) {
        int sel = 0;
        g_filling = 1;
        gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(g_filter));
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(g_filter), "a", "All VMs");
        for (guint i = 0; i < grp->len + tag->len; i++) {
            int g = i < grp->len;
            const char *n = (const char *)(g ? grp->pdata[i] : tag->pdata[i - grp->len]);
            char *t = g_strdup_printf("%s %s", g ? "Group:" : "Tag:", n), *id = g_strdup_printf("%c%s", g ? 'g' : 't', n);
            gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(g_filter), id, t);
            if (g_fkind == (g ? 1 : 2) && mgr_label_eq(g_fval, n)) sel = (int)i + 1;
            g_free(t); g_free(id);
        }
        if (!sel) g_fkind = 0;
        gtk_combo_box_set_active(GTK_COMBO_BOX(g_filter), sel);
        g_filling = 0;
        g_free(last);
        last = g_strdup(all->str);
    }
    g_string_free(all, TRUE);
    g_ptr_array_free(grp, TRUE);
    g_ptr_array_free(tag, TRUE);
}
static void status_default(void)
{
    const GmVm *v = gm_selected();
    char *t;
    if (v) t = g_strdup(v->dir);
    else if (g_fkind) t = g_strdup_printf("Library: %s  (%d VM%s)  -  shown: %s %s", gm_env.library, g_l.n, g_l.n == 1 ? "" : "s", g_fkind == 1 ? "group" : "tag", g_fval);
    else t = g_strdup_printf("Library: %s  (%d VM%s)", gm_env.library, g_l.n, g_l.n == 1 ? "" : "s");
    gm_status("%s", t);
    g_free(t);
}
void gm_status(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *s = g_strdup_vprintf(fmt, ap), *t = gm_text(s, 1);
    va_end(ap);
    gtk_label_set_text(GTK_LABEL(g_status), t);
    g_free(s);
    g_free(t);
}

/* ------------------------------------------------------------ reading the library */
typedef struct { GmList l; char lib[MGR_PATH], sel[MGR_PATH]; int poll; } Scan;
static void scan_work(gpointer u) { Scan *s = (Scan *)u; gm_list_scan(&s->l, s->lib, s->sel, s->poll); }
static void refresh_view(void)
{
    char before[MGR_PATH];
    snprintf(before, sizeof before, "%s", g_sel);
    filter_fill();
    list_fill();
    if (strcmp(before, g_sel)) status_default();
    update_buttons();
    details_update();
}
static void scan_done(gpointer u)
{
    Scan *s = (Scan *)u;
    g_scanning = 0;
    if (strcmp(s->lib, gm_env.library)) { gm_list_free(&s->l); g_free(s); gm_refresh(NULL); return; }
    int first = !g_l.lib[0], n = g_l.n;
    for (int i = 0; i < s->l.n; i++) {   /* what the VM was not asked this time stays as known */
        GmVm *v = &s->l.v[i];
        const GmVm *o = vm_of(v->dir);
        VmUi *ui = ui_of(v->dir);
        if (!v->running) ui->recording = 0;
        if (!o || !o->running || !v->running || o->pid != v->pid) { if (v->paused < 0) v->paused = 0; continue; }
        if (v->paused < 0) v->paused = o->paused;
        if (!v->polled || strcmp(v->dir, s->sel)) {
            memcpy(v->ip, o->ip, sizeof v->ip); memcpy(v->clock, o->clock, sizeof v->clock); memcpy(v->agent, o->agent, sizeof v->agent);
        }
    }
    gm_list_free(&g_l);
    g_l = s->l;
    g_free(s);
    int moved = g_want[0] && strcmp(g_sel, g_want);
    if (g_want[0]) { snprintf(g_sel, sizeof g_sel, "%s", g_want); g_want[0] = 0; }
    refresh_view();
    if (first || moved || n != g_l.n) status_default();
    if (g_again) { g_again = 0; gm_refresh(NULL); }
}
static void scan_start(int poll)
{
    if (g_scanning) { g_again |= poll; return; }
    Scan *s = g_new0(Scan, 1);
    snprintf(s->lib, sizeof s->lib, "%s", gm_env.library);
    snprintf(s->sel, sizeof s->sel, "%s", g_want[0] ? g_want : g_sel);
    s->poll = poll;
    g_scanning = 1;
    gm_task(scan_work, scan_done, s);
}
void gm_refresh(const char *select)
{
    if (select) snprintf(g_want, sizeof g_want, "%s", select);
    scan_start(1);
}
static gboolean on_tick(gpointer u)
{
    (void)u;
    scan_start(++g_tick % 4 == 0);   /* the folders every 2 s; the running VMs are asked every 8 */
    return TRUE;
}

/* ------------------------------------------------------------ details */
typedef struct { GtkWidget *box, *grid; int row; } Det;
static GtkWidget *cls(GtkWidget *w, const char *c) { gtk_style_context_add_class(gtk_widget_get_style_context(w), c); return w; }
static void det_head(Det *d, const char *t)
{
    GtkWidget *l = cls(gm_label(t), "gm-head");
    gtk_widget_set_margin_top(l, 10);
    gtk_box_pack_start(GTK_BOX(d->box), l, FALSE, FALSE, 0);
    d->grid = NULL;
}
static GtkWidget *wrap_label(const char *t)
{
    char *c = gm_text(t, 1);
    GtkWidget *l = gm_label(c);
    g_free(c);
    gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
    gtk_label_set_line_wrap_mode(GTK_LABEL(l), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars(GTK_LABEL(l), 34);
    gtk_label_set_width_chars(GTK_LABEL(l), 10);
    gtk_widget_set_hexpand(l, TRUE);
    gtk_widget_set_valign(l, GTK_ALIGN_START);
    return l;
}
static void det_row(Det *d, const char *k, const char *val)
{
    if (!d->grid) {
        d->grid = gtk_grid_new();
        gtk_grid_set_column_spacing(GTK_GRID(d->grid), 8);
        gtk_grid_set_row_spacing(GTK_GRID(d->grid), 2);
        gtk_box_pack_start(GTK_BOX(d->box), d->grid, FALSE, FALSE, 2);
        d->row = 0;
    }
    if (k[0]) {
        char *c = gm_text(k, 1);
        GtkWidget *l = cls(gm_label(c), "gm-dim");
        g_free(c);
        gtk_widget_set_valign(l, GTK_ALIGN_START);
        gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
        gtk_widget_set_size_request(l, 104, -1);
        gtk_grid_attach(GTK_GRID(d->grid), l, 0, d->row, 1, 1);
        gtk_grid_attach(GTK_GRID(d->grid), wrap_label(val), 1, d->row, 1, 1);
    } else gtk_grid_attach(GTK_GRID(d->grid), wrap_label(val), 0, d->row, 2, 1);
    d->row++;
}
static const char *base_of(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }
static void net_text(const char *n, char *out, size_t outn)
{
    char iname[64];
    const char *model = strstr(n, "model=e1000e") ? "Intel e1000e" : "virtio-net", *cap = mgr_net_has_prefix(n, "capture=") ? ", captured" : "";
    int md = mgr_net_mode(n);
    if (mgr_net_internal(n, iname, sizeof iname)) snprintf(out, outn, "%s, internal network %s%s", model, iname, cap);
    else if (mgr_net_bridge(n, iname, sizeof iname)) snprintf(out, outn, "%s, bridged to %s%s%s", model, iname, mgr_net_has_prefix(n, "rate") ? ", speed limit" : "", cap);
    else snprintf(out, outn, "%s, NAT%s%s%s%s", model, md == 3 ? ", isolated" : md == 2 ? ", this PC only" : mgr_net_has(n, "host") ? ", reaches this PC" : "",
                  md == 1 ? ", internet only" : "", cap,
                  mgr_net_has_prefix(n, "dns-hosts=") || mgr_net_has_prefix(n, "dns=") ? ", DNS rules" : mgr_net_has_prefix(n, "dns-log") ? ", DNS logged" : "");
}
static gboolean cmd_link(GtkWidget *w, gpointer u)
{
    (void)w; (void)u;
    const GmVm *v = gm_selected();
    if (v) gm_do_cmdline(v);
    return TRUE;
}
static void details_build(GtkWidget *box, const GmVm *v)
{
    Det d = { box, NULL, 0 };
    if (!v) {
        GtkWidget *l = cls(wrap_label(g_l.n ? (gtk_tree_model_iter_n_children(GTK_TREE_MODEL(g_store), NULL) ? "Select a VM to see its settings." : "No VM matches the filter.") :
                                      "No VMs yet: New creates one, Import brings one over from VirtualBox or another program."), "gm-dim");
        gtk_box_pack_start(GTK_BOX(box), l, FALSE, FALSE, 0);
        return;
    }
    const MgrVm *vm = &v->vm;
    char line[MGR_PATH + 200];
    int dot;
    const char *st = state_of(v, &dot);
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12), *tv = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *t = cls(wrap_label(gm_vm_name(v)), "gm-title");
    snprintf(line, sizeof line, "%s%s%s", vm->os[0] ? mgr_os_names[mgr_os_index(vm->os)] : "", vm->os[0] ? "  \xE2\x80\xA2  " : "", st);
    GtkWidget *sub = cls(gm_label(line), dot == IC_DOT_RUN ? "gm-run" : dot == IC_DOT_ERR ? "gm-err" : "gm-dim");
    gtk_label_set_ellipsize(GTK_LABEL(sub), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(tv), t, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(tv), sub, FALSE, FALSE, 0);
    GtkWidget *ic = gm_icon_new(gm_os_icon(v), 48);
    gtk_widget_set_valign(ic, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(top), ic, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(top), tv, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), top, FALSE, FALSE, 0);
    if (!v->ok) { gtk_box_pack_start(GTK_BOX(box), cls(wrap_label(v->err), "gm-err"), FALSE, FALSE, 8); return; }
    if (vm->desc[0]) gtk_box_pack_start(GTK_BOX(box), cls(wrap_label(vm->desc), "gm-desc"), FALSE, FALSE, 6);
    if (vm->lbl.group[0]) det_row(&d, "Group", vm->lbl.group);
    if (vm->lbl.ntag) { char tg[MGR_TAGS * (MGR_TAG_MAX + 2) + 1]; mgr_tags_text(&vm->lbl, tg, sizeof tg); det_row(&d, "Tags", tg); }
    if (vm->lbl.ro && vm->lbl.why[0]) det_row(&d, MGR_LABELS_FILE, vm->lbl.why);

    det_head(&d, "Command line");
    static char cl[8192];
    char err[300];
    unsigned fl;
    if (!gm_cmdline(v, cl, sizeof cl, &fl, err, sizeof err)) snprintf(cl, sizeof cl, "%s", err);
    GtkWidget *c = cls(wrap_label(cl), "gm-small");
    gtk_label_set_lines(GTK_LABEL(c), 3);
    gtk_label_set_ellipsize(GTK_LABEL(c), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(box), c, FALSE, FALSE, 0);
    GtkWidget *lk = gtk_link_button_new_with_label("", "Show and copy...");
    gtk_widget_set_has_tooltip(lk, FALSE);
    gtk_widget_set_halign(lk, GTK_ALIGN_START);
    cls(lk, "gm-link");
    g_signal_connect(lk, "activate-link", G_CALLBACK(cmd_link), NULL);
    gtk_box_pack_start(GTK_BOX(box), lk, FALSE, FALSE, 0);

    det_head(&d, "System");
    snprintf(line, sizeof line, "%u MB", vm->ram_mb ? vm->ram_mb : 512);
    det_row(&d, "Memory", line);
    snprintf(line, sizeof line, "%d", vm->cpus ? vm->cpus : 1);
    det_row(&d, "CPUs", line);
    det_row(&d, "Firmware", vm->bios[0] ? "UEFI" : "Built-in BIOS");
    if (vm->bios[0]) { const char *bv = mgr_other_get(vm, "bios-vars"); det_row(&d, "UEFI variables", bv && *bv ? base_of(bv) : MGR_VARS_OFF_NOTE); }
    { char tb[MGR_PATH]; const char *tf = mgr_tpm_file(vm, tb, sizeof tb); det_row(&d, "TPM 2.0", tf ? base_of(tf) : "none"); }
    if (v->running && v->clock[0]) det_row(&d, "Guest clock", v->clock);
    if (v->running && v->agent[0]) det_row(&d, "Guest tools", v->agent);

    det_head(&d, "Storage");
    const char *hb = mgr_other_get(vm, "hd-bus");
    if (vm->hda[0]) { snprintf(line, sizeof line, "%s%s%s%s", base_of(vm->hda), hb ? "  (" : "", hb ? hb : "", hb ? ")" : ""); det_row(&d, "Boot disk", line); }
    if (vm->cdrom[0]) det_row(&d, "CD/DVD", base_of(vm->cdrom));
    for (int k = 0; k < vm->ndisk; k++) {
        const MgrDisk *x = &vm->disk[k];
        snprintf(line, sizeof line, "%s  (%s%s)", base_of(x->file), x->bus[0] ? x->bus : "default", x->ro ? ", read-only" : "");
        det_row(&d, x->cdrom ? "CD/DVD" : "Disk", line);
    }
    if (!vm->hda[0] && !vm->cdrom[0] && !vm->ndisk) det_row(&d, "", "no disks");

    det_head(&d, "Network");
    if (!vm->net[0]) det_row(&d, "", "no network card");
    for (int k = 0; k <= vm->nnic && vm->net[0]; k++) {
        char lab[32];
        snprintf(lab, sizeof lab, "Card %d", k + 1);
        net_text(k ? vm->nic[k - 1] : vm->net, line, sizeof line);
        det_row(&d, lab, line);
    }
    if (v->running && vm->net[0]) det_row(&d, "Guest IP", v->ip[0] ? v->ip : "unknown (needs the guest agent)");
    if (vm->nshare) {
        det_head(&d, "Shared folders");
        for (int k = 0; k < vm->nshare; k++) {
            MgrShare sh;
            if (!mgr_share_parse(vm->share[k], &sh)) continue;
            snprintf(line, sizeof line, "%s%s", sh.dir, sh.ro ? "  (read-only)" : "");
            det_row(&d, sh.tag, line);
        }
    }
    det_head(&d, "Display and remote access");
    const char *vga = mgr_other_get(vm, "vga"), *disp = mgr_other_get(vm, "display");
    snprintf(line, sizeof line, "%s%s", vga && !strcmp(vga, "std") ? "Standard VGA" : "virtio-gpu", disp && !strcmp(disp, "none") ? ", no window" : "");
    det_row(&d, "Display", line);
    MgrVnc x;
    if (vm->vnc[0] && mgr_vnc_parse(vm->vnc, &x)) {
        snprintf(line, sizeof line, "%s:%d%s", x.addr[0] ? x.addr : "127.0.0.1", x.port, x.password[0] ? ", password" : "");
        det_row(&d, "VNC", line);
    } else det_row(&d, "VNC", "off");
    if (vm->control_port) { snprintf(line, sizeof line, "127.0.0.1:%d", vm->control_port); det_row(&d, "Control port", line); }
    det_head(&d, "Folder");
    det_row(&d, "", v->dir);
}
/* the text of every label under w: what the pane shows */
static void text_of(GtkWidget *w, gpointer u)
{
    if (GTK_IS_LABEL(w)) { g_string_append((GString *)u, gtk_label_get_text(GTK_LABEL(w))); g_string_append_c((GString *)u, '\n'); }
    else if (GTK_IS_CONTAINER(w)) gtk_container_forall(GTK_CONTAINER(w), text_of, u);
}
static void details_update(void)
{
    static char *last;
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    details_build(box, gm_selected());
    GString *s = g_string_new(NULL);
    text_of(box, s);
    if (last && !strcmp(last, s->str)) {   /* as shown: the scroll position stays */
        g_object_ref_sink(box);
        gtk_widget_destroy(box);
        g_object_unref(box);
        g_string_free(s, TRUE);
        return;
    }
    g_free(last);
    last = g_string_free(s, FALSE);
    GList *c = gtk_container_get_children(GTK_CONTAINER(g_details));
    for (GList *i = c; i; i = i->next) gtk_widget_destroy(GTK_WIDGET(i->data));
    g_list_free(c);
    gtk_widget_show_all(box);
    gtk_container_add(GTK_CONTAINER(g_details), box);
}

/* ------------------------------------------------------------ actions */
typedef struct { GmVm v; char cmd[200]; int wait, k; char reply[1400], err[1400]; void (*end)(void *); int on; } Ctl;
static void ctl_work(gpointer u) { Ctl *c = (Ctl *)u; c->k = gm_ctl(&c->v, c->cmd, c->wait, c->reply, sizeof c->reply, c->err, sizeof c->err); }
/* cmd to v's control socket in a thread, then end(Ctl *), which frees it */
static void ctl_send(const GmVm *v, const char *cmd, int wait, int on, void (*end)(void *))
{
    Ctl *c = g_new0(Ctl, 1);
    c->v = *v;
    snprintf(c->cmd, sizeof c->cmd, "%s", cmd);
    c->wait = wait; c->on = on; c->end = end;
    gm_task(ctl_work, end, c);
}

typedef struct { char dir[MGR_PATH], name[MGR_NAME * 3]; int kind; } Act;
enum { ACT_START, ACT_HEADLESS, ACT_SHUTDOWN, ACT_FORCE, ACT_SAVE };
static void act_done(int code, const char *out, gpointer u)
{
    Act *a = (Act *)u;
    char *t = gm_tidy(out);
    ui_of(a->dir)->busy = NULL;
    /* vslop can end before its answer to "savestate" arrives: what the folder holds decides */
    if (a->kind == ACT_SAVE && code > 0 && !gm_vm_running(a->dir) && gm_vm_saved(a->dir)) code = 0;
    if (code == 0) {
        if (a->kind == ACT_HEADLESS) gm_status("\"%s\" runs without a window: VNC (Settings > Remote display) shows its screen, Log its messages", a->name);
        else if (a->kind == ACT_START) gm_status("Started \"%s\"", a->name);
        else if (a->kind == ACT_SAVE) gm_status("The state of \"%s\" is saved: Start resumes it", a->name);
        else gm_status("\"%s\" is stopped", a->name);
        if ((a->kind == ACT_START || a->kind == ACT_HEADLESS) && strstr(t, "note: "))   /* a USB device that was not found */
            gm_say(mainw(), GTK_MESSAGE_WARNING, "The VM started, but:\n\n%s", t);
    } else if (a->kind == ACT_SAVE) gm_say(mainw(), GTK_MESSAGE_WARNING, "The state was not saved; the VM runs on.\n\n%s", t[0] ? t : "vslop stop --save failed.");
    else if (a->kind == ACT_START || a->kind == ACT_HEADLESS) gm_say(mainw(), GTK_MESSAGE_ERROR, "Cannot start \"%s\":\n\n%s", a->name, t[0] ? t : "vslop start failed.");
    else if (gm_vm_running(a->dir)) gm_say(mainw(), GTK_MESSAGE_WARNING, "%s", t[0] ? t : "vslop stop failed.");
    g_free(t);
    g_free(a);
    refresh_view();
    gm_refresh(NULL);
}
static void act(const GmVm *v, int kind)
{
    const char *a[10];
    int n = 0;
    Act *x = g_new0(Act, 1);
    snprintf(x->dir, sizeof x->dir, "%s", v->dir);
    snprintf(x->name, sizeof x->name, "%s", gm_vm_name(v));
    x->kind = kind;
    a[n++] = kind == ACT_START || kind == ACT_HEADLESS ? "start" : "stop";
    a[n++] = x->dir;
    if (kind == ACT_HEADLESS) a[n++] = "--headless";
    if (kind == ACT_FORCE) a[n++] = "--force";
    if (kind == ACT_SAVE) a[n++] = "--save";
    gm_libargs(a, &n);
    a[n] = NULL;
    ui_of(v->dir)->busy = kind == ACT_START || kind == ACT_HEADLESS ? "starting" : kind == ACT_SAVE ? "saving the state" : "stopping";
    refresh_view();
    gm_job_start(a, NULL, act_done, x);
}
static void do_start(int headless)
{
    const GmVm *v = gm_selected();
    char why[600];
    if (!v || !v->ok || v->running || ui_of(v->dir)->busy) return;
    if (!gm_env.vslop_ok) { gm_say(mainw(), GTK_MESSAGE_ERROR, "%s", gm_env.vslop_why); return; }
    if (!gm_kvm_check(why, sizeof why)) { gm_say(mainw(), GTK_MESSAGE_ERROR, "%s", why); return; }
    const char *disp = mgr_other_get(&v->vm, "display");
    if (!headless && !gm_env.has_sdl && !(disp && !strcmp(disp, "none")) &&
        !gm_ask(mainw(), "Start", "This vslop was built without SDL2, so a VM has no window. Start \"%s\" without one?\n\nVNC (Settings > Remote display) shows "
                "its screen.", gm_vm_name(v))) return;
    act(v, headless || !gm_env.has_sdl ? ACT_HEADLESS : ACT_START);
}
static void pause_end(void *u)
{
    Ctl *c = (Ctl *)u;
    if (c->k <= 0 && strstr(c->err, "still pausing")) c->k = 1;
    if (c->k <= 0) gm_say(mainw(), GTK_MESSAGE_ERROR, "%s failed: %s", c->on ? "Pause" : "Resume", c->err);
    else gm_status(c->on ? "Paused: the VM's CPUs are stopped until Resume" : "Resumed");
    g_free(c);
    gm_refresh(NULL);
}
static void reset_end(void *u)
{
    Ctl *c = (Ctl *)u;
    if (c->k <= 0) gm_say(mainw(), GTK_MESSAGE_ERROR, "Reset failed: %s", c->err);
    else gm_status("Reset \"%s\"", gm_vm_name(&c->v));
    g_free(c);
}
static void media_end(void *u)
{
    Ctl *c = (Ctl *)u;
    VmUi *ui = ui_of(c->v.dir);
    if (c->on) {
        if (c->k > 0) ui->recording = !ui->recording;
        else if (strstr(c->err, "already recording")) ui->recording = 1;
        else if (strstr(c->err, "not recording")) ui->recording = 0;
    }
    if (c->k <= 0) gm_say(mainw(), GTK_MESSAGE_ERROR, "%s", c->err);
    else gm_status("%s", c->reply);
    g_free(c);
    refresh_view();
}
static void open_uri(const char *path)
{
    if (gm_selftest) { gm_test_open(path); return; }   /* a test never starts the desktop's file manager */
    GError *e = NULL;
    char *uri = g_filename_to_uri(path, NULL, &e);
    if ((!uri || !gtk_show_uri_on_window(mainw(), uri, GDK_CURRENT_TIME, &e)))
        gm_say(mainw(), GTK_MESSAGE_INFO, "The folder is %s\n\n(it could not be opened: %s)", path, e ? e->message : "no program for folders");
    g_clear_error(&e);
    g_free(uri);
}
void gm_do_captures(const GmVm *v)
{
    char p[MGR_PATH];
    if (!mgr_join(v->dir, "screenshots", p, sizeof p)) return;
    if (!g_file_test(p, G_FILE_TEST_IS_DIR)) { gm_say(mainw(), GTK_MESSAGE_INFO, "\"%s\" has no screenshots or recordings yet.", gm_vm_name(v)); return; }
    open_uri(p);
}
typedef struct { GmVm v; int disks, ok; char msg[4000]; } Del;   /* in a thread: a large image takes a while to go */
static void del_work(gpointer u) { Del *x = (Del *)u; x->ok = gm_vm_delete(&x->v, x->disks, x->msg, sizeof x->msg); }
static void del_done(gpointer u)
{
    Del *x = (Del *)u;
    ui_of(x->v.dir)->busy = NULL;
    refresh_view();
    if (!x->ok) gm_say(mainw(), GTK_MESSAGE_ERROR, "%s", x->msg);
    else if (x->msg[0]) gm_say(mainw(), GTK_MESSAGE_INFO, "%s", x->msg);
    else gm_status("Deleted \"%s\"", gm_vm_name(&x->v));
    g_free(x);
    gm_refresh(NULL);
}
void gm_do_delete(const GmVm *sel)
{
    GmVm *v = (GmVm *)g_memdup2(sel, sizeof *sel);
    char list[3000];
    int files = v->ok ? gm_vm_delete_list(v, list, sizeof list) : 0;
    char *names = files ? gm_text(list, 0) : NULL, *nm = gm_text(gm_vm_name(v), 1), *dir = gm_text(v->dir, 1);
    GtkWidget *d = gm_dialog(mainw(), "Delete", "Delete"), *box = gtk_dialog_get_content_area(GTK_DIALOG(d));
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_CANCEL);
    char *q = g_strdup_printf("Delete the VM \"%s\"?", nm);
    GtkWidget *head = cls(gm_label(q), "gm-strong");
    gtk_label_set_line_wrap(GTK_LABEL(head), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(head), 60);
    gtk_container_add(GTK_CONTAINER(box), head);
    GtkWidget *keep = gtk_radio_button_new_with_label(NULL, "Remove it from the list only: its settings are deleted, its disks are kept");
    GtkWidget *all = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(keep), "Delete it with its files. These are gone for good:");
    gtk_container_add(GTK_CONTAINER(box), keep);
    gtk_container_add(GTK_CONTAINER(box), all);
    GtkWidget *fl = gm_note(names ? names : "(no disk or TPM file in the VM's folder)");
    gtk_widget_set_margin_start(fl, 28);
    gtk_container_add(GTK_CONTAINER(box), fl);
    char *w = g_strdup_printf("In %s. Files outside this folder, ISO files and files the manager did not make are not deleted.", dir);
    gtk_container_add(GTK_CONTAINER(box), gm_note(w));
    gtk_widget_set_sensitive(all, files > 0);
    g_object_set_data(G_OBJECT(d), "all", all);
    gtk_widget_show_all(d);
    int r = gm_dlg_run(d, "delete"), disks = gm_on(all);
    gtk_widget_destroy(d);
    if (r == GTK_RESPONSE_OK) {
        Del *x = g_new0(Del, 1);
        x->v = *v;
        x->disks = disks;
        ui_of(v->dir)->busy = "deleting";
        refresh_view();
        gm_task(del_work, del_done, x);
    }
    g_free(q); g_free(w); g_free(names); g_free(nm); g_free(dir); g_free(v);
}
static void do_tool(int id)
{
    const GmVm *v = gm_selected();
    if (id == TB_NEW) { gm_do_new(); return; }
    if (id == TB_IMPORT) { gm_do_import(); return; }
    if (id == TB_PREFS) { gm_do_prefs(); return; }
    if (!v) return;
    int run = v->running;
    switch (id) {
    case TB_SETTINGS: if (v->ok) gm_do_settings(v); break;
    case TB_SNAPS: if (v->ok) gm_do_snapshots(v); break;
    case TB_START: do_start(0); break;
    case TB_PAUSE: if (run) { int on = v->paused <= 0; ctl_send(v, on ? "pause" : "resume", 35, on, pause_end); } break;
    case TB_SHUTDOWN: if (run) act(v, ACT_SHUTDOWN); break;
    case TB_STOP: {
        if (!run) break;
        char dir[MGR_PATH];
        snprintf(dir, sizeof dir, "%s", v->dir);
        if (!gm_ask(mainw(), "Turn off", "Turn \"%s\" off now?\n\nThis is pulling the plug: the guest is not asked to shut down, and anything it has not saved is "
                    "lost. Use Shut down to let it close itself.", gm_vm_name(v))) break;
        v = vm_of(dir);   /* the library may have been read again while the question stood */
        if (v && v->running) act(v, ACT_FORCE);
        break; }
    case TB_RESET: {
        if (!run) break;
        char dir[MGR_PATH];
        snprintf(dir, sizeof dir, "%s", v->dir);
        if (!gm_ask(mainw(), "Reset", "Reset the VM? Like pressing a PC's reset button.")) break;
        v = vm_of(dir);
        if (v && v->running) ctl_send(v, "reset", 5, 0, reset_end);
        break; }
    case TB_SHOT: if (run) ctl_send(v, "screenshot", 35, 0, media_end); break;
    case TB_REC: if (run) ctl_send(v, ui_of(v->dir)->recording ? "record stop" : "record start", 35, 1, media_end); break;
    case TB_CAPTS: gm_do_captures(v); break;
    case TB_LOG: gm_do_log(v); break;
    case TB_FOLDER: open_uri(v->dir); break;
    case TB_DELETE: if (!run) gm_do_delete(v); break;
    }
}
void gm_act(const char *what)
{
    for (size_t i = 0; i < G_N_ELEMENTS(g_tb_def); i++) if (g_tb_def[i].text && !strcmp(g_tb_def[i].text, what)) { do_tool(g_tb_def[i].id); return; }
    if (!strcmp(what, "Start headless")) do_start(1);
    if (!strcmp(what, "Save state") && gm_selected() && gm_selected()->running) act(gm_selected(), ACT_SAVE);
}
static void update_buttons(void)
{
    const GmVm *v = gm_selected();
    const VmUi *u = v ? ui_of(v->dir) : NULL;
    int run = v && v->running, busy = u && u->busy != NULL, ok = v && v->ok;
    const int on[TB_N] = {
        [TB_NEW] = 1, [TB_IMPORT] = 1, [TB_PREFS] = 1, [TB_SETTINGS] = ok, [TB_SNAPS] = ok && !busy, [TB_START] = ok && !run && !busy,
        [TB_PAUSE] = run && !busy, [TB_SHUTDOWN] = run && !busy, [TB_STOP] = run, [TB_RESET] = run && !busy, [TB_SHOT] = run && !busy,
        [TB_REC] = run && !busy, [TB_CAPTS] = v != NULL, [TB_LOG] = v != NULL, [TB_FOLDER] = v != NULL, [TB_DELETE] = v && !run && !busy };
    for (int i = 0; i < TB_N; i++) gtk_widget_set_sensitive(GTK_WIDGET(g_tb[i]), on[i]);
    int pz = run && v->paused > 0, rec = run && u->recording;
    gtk_tool_button_set_label(GTK_TOOL_BUTTON(g_tb[TB_PAUSE]), pz ? "Resume" : "Pause");
    gm_icon_set(gtk_tool_button_get_icon_widget(GTK_TOOL_BUTTON(g_tb[TB_PAUSE])), pz ? IC_START : IC_PAUSE);
    gtk_tool_button_set_label(GTK_TOOL_BUTTON(g_tb[TB_REC]), rec ? "Stop recording" : "Record");
    gm_icon_set(gtk_tool_button_get_icon_widget(GTK_TOOL_BUTTON(g_tb[TB_REC])), rec ? IC_RECSTOP : IC_REC);
}

/* ------------------------------------------------------------ context menu */
enum { MN_START = 100, MN_HEADLESS, MN_SAVE, MN_CPUS, MN_MEM, MN_CLONE, MN_EXPORT, MN_CMD };
static void menu_pick(GtkWidget *w, gpointer u)
{
    int id = GPOINTER_TO_INT(u);
    const GmVm *v = gm_selected();
    (void)w;
    if (id < TB_N) { do_tool(id); return; }
    if (!v) return;
    switch (id) {
    case MN_START: do_start(0); break;
    case MN_HEADLESS: do_start(1); break;
    case MN_SAVE: if (v->running) act(v, ACT_SAVE); break;
    case MN_CPUS: if (v->running) gm_do_live(v, 0); break;
    case MN_MEM: if (v->running) gm_do_live(v, 1); break;
    case MN_CLONE: gm_do_clone(v); break;
    case MN_EXPORT: gm_do_export(v); break;
    case MN_CMD: gm_do_cmdline(v); break;
    }
}
static void menu_add(GtkWidget *m, const char *text, int id, int on)
{
    GtkWidget *i = text ? gtk_menu_item_new_with_label(text) : gtk_separator_menu_item_new();
    if (text) { gtk_widget_set_sensitive(i, on); g_signal_connect(i, "activate", G_CALLBACK(menu_pick), GINT_TO_POINTER(id)); }
    gtk_menu_shell_append(GTK_MENU_SHELL(m), i);
}
static void vm_menu(const GdkEvent *ev)
{
    const GmVm *v = gm_selected();
    static GtkWidget *m;
    if (!v) return;
    int run = v->running, busy = ui_of(v->dir)->busy != NULL, ok = v->ok, idle = ok && !run && !busy;
    if (m) gtk_widget_destroy(m);
    m = gtk_menu_new();
    gtk_menu_attach_to_widget(GTK_MENU(m), g_tree, NULL);
    menu_add(m, v->saved ? "Start (resume the saved state)" : "Start", MN_START, idle);
    menu_add(m, "Start without a window", MN_HEADLESS, idle);
    menu_add(m, "Settings...", TB_SETTINGS, ok);
    menu_add(m, "Snapshots...", TB_SNAPS, ok && !busy);
    menu_add(m, "CPUs...", MN_CPUS, run && !busy);
    menu_add(m, "Memory...", MN_MEM, run && !busy);
    menu_add(m, NULL, 0, 0);
    menu_add(m, run && v->paused > 0 ? "Resume" : "Pause", TB_PAUSE, run && !busy);
    menu_add(m, "Shut down", TB_SHUTDOWN, run && !busy);
    menu_add(m, "Save state and power off", MN_SAVE, run && !busy);
    menu_add(m, "Stop...", TB_STOP, run);
    menu_add(m, "Reset...", TB_RESET, run && !busy);
    menu_add(m, NULL, 0, 0);
    menu_add(m, "Clone...", MN_CLONE, idle);
    menu_add(m, "Export as appliance (OVA)...", MN_EXPORT, idle);
    menu_add(m, "Show command line...", MN_CMD, ok);
    menu_add(m, "Log...", TB_LOG, 1);
    menu_add(m, "Open the folder", TB_FOLDER, 1);
    menu_add(m, NULL, 0, 0);
    menu_add(m, "Delete...", TB_DELETE, !run && !busy);
    gtk_widget_show_all(m);
    if (ev) gtk_menu_popup_at_pointer(GTK_MENU(m), ev);
    else gtk_menu_popup_at_widget(GTK_MENU(m), g_tree, GDK_GRAVITY_CENTER, GDK_GRAVITY_NORTH_WEST, NULL);
}
static gboolean on_button(GtkWidget *w, GdkEventButton *e, gpointer u)
{
    (void)u;
    if (e->type != GDK_BUTTON_PRESS || e->button != 3 || e->window != gtk_tree_view_get_bin_window(GTK_TREE_VIEW(w))) return FALSE;
    GtkTreePath *p = NULL;
    if (!gtk_tree_view_get_path_at_pos(GTK_TREE_VIEW(w), (int)e->x, (int)e->y, &p, NULL, NULL, NULL)) return FALSE;
    gtk_tree_view_set_cursor(GTK_TREE_VIEW(w), p, NULL, FALSE);
    gtk_tree_path_free(p);
    vm_menu((const GdkEvent *)e);
    return TRUE;
}
static gboolean on_popup_key(GtkWidget *w, gpointer u) { (void)w; (void)u; vm_menu(NULL); return TRUE; }
static gboolean on_tree_key(GtkWidget *w, GdkEventKey *e, gpointer u)
{
    (void)w; (void)u;
    const GmVm *v = gm_selected();
    if (e->keyval != GDK_KEY_Delete || !v || v->running || ui_of(v->dir)->busy) return FALSE;
    gm_do_delete(v);
    return TRUE;
}
static void on_activate(GtkTreeView *t, GtkTreePath *p, GtkTreeViewColumn *c, gpointer u) { (void)t; (void)p; (void)c; (void)u; do_start(0); }
static void on_select(GtkTreeSelection *s, gpointer u)
{
    GtkTreeModel *m;
    GtkTreeIter it;
    char *d = NULL;
    (void)u;
    if (g_filling || !gtk_tree_selection_get_selected(s, &m, &it)) return;
    gtk_tree_model_get(m, &it, C_DIR, &d, -1);
    if (d && strcmp(d, g_sel)) {
        snprintf(g_sel, sizeof g_sel, "%s", d);
        update_buttons();
        details_update();
        status_default();
        const GmVm *v = gm_selected();
        if (v && v->running) scan_start(1);   /* its address and guest tools */
    }
    g_free(d);
}
static void on_filter(GtkComboBox *c, gpointer u)
{
    (void)u;
    const char *id = gtk_combo_box_get_active_id(c);
    if (g_filling || !id) return;
    g_fkind = id[0] == 'g' ? 1 : id[0] == 't' ? 2 : 0;
    snprintf(g_fval, sizeof g_fval, "%s", id + 1);
    refresh_view();
    status_default();
}
static void on_search(GtkSearchEntry *e, gpointer u) { (void)e; (void)u; refresh_view(); }

/* ------------------------------------------------------------ the window */
static void cell_icon(GtkTreeViewColumn *c, GtkCellRenderer *r, GtkTreeModel *m, GtkTreeIter *it, gpointer u)
{
    int col = GPOINTER_TO_INT(u), ic = 0, px = col == C_ICON ? 28 : 16;
    static cairo_surface_t *cache[IC_N][2];
    static int cscale;
    int scale = gtk_widget_get_scale_factor(g_tree), dark = gm_dark();
    (void)c;
    gtk_tree_model_get(m, it, col, &ic, -1);
    if (ic < 0 || ic >= IC_N) return;
    if (scale != cscale) {   /* moved to a monitor of another scale */
        for (int i = 0; i < IC_N; i++) for (int k = 0; k < 2; k++) if (cache[i][k]) { cairo_surface_destroy(cache[i][k]); cache[i][k] = NULL; }
        cscale = scale;
    }
    if (!cache[ic][dark]) cache[ic][dark] = gm_icon_surface(ic, px, scale, dark);
    g_object_set(r, "surface", cache[ic][dark], NULL);
}
/* by group, VMs without one first, the library's order inside one */
static int sort_group(GtkTreeModel *m, GtkTreeIter *a, GtkTreeIter *b, gpointer u)
{
    char *x, *y;
    int i, j;
    (void)u;
    gtk_tree_model_get(m, a, C_GROUP, &x, C_ORDER, &i, -1);
    gtk_tree_model_get(m, b, C_GROUP, &y, C_ORDER, &j, -1);
    int r = !!x[0] - !!y[0];
    if (!r) r = g_ascii_strcasecmp(x, y);
    g_free(x); g_free(y);
    return r ? r : i - j;
}
static int sort_text(GtkTreeModel *m, GtkTreeIter *a, GtkTreeIter *b, gpointer u)
{
    char *x, *y;
    gtk_tree_model_get(m, a, GPOINTER_TO_INT(u), &x, -1);
    gtk_tree_model_get(m, b, GPOINTER_TO_INT(u), &y, -1);
    int r = GPOINTER_TO_INT(u) == C_CPUS ? atoi(x) - atoi(y) : g_utf8_collate(x, y);
    g_free(x); g_free(y);
    return r;
}
static GtkTreeViewColumn *column(const char *title, int col, int sort, int icon, int width)
{
    GtkTreeViewColumn *c = gtk_tree_view_column_new();
    GtkCellRenderer *t = gtk_cell_renderer_text_new();
    gtk_tree_view_column_set_title(c, title);
    if (icon >= 0) {
        GtkCellRenderer *p = gtk_cell_renderer_pixbuf_new();
        gtk_tree_view_column_pack_start(c, p, FALSE);
        gtk_tree_view_column_set_cell_data_func(c, p, cell_icon, GINT_TO_POINTER(icon), NULL);
        gtk_tree_view_column_set_spacing(c, 6);
    }
    g_object_set(t, "ellipsize", PANGO_ELLIPSIZE_END, "ypad", 6, NULL);
    gtk_tree_view_column_pack_start(c, t, TRUE);
    gtk_tree_view_column_add_attribute(c, t, "text", col);
    gtk_tree_view_column_set_sort_column_id(c, sort);
    gtk_tree_view_column_set_resizable(c, TRUE);
    gtk_tree_view_column_set_sizing(c, GTK_TREE_VIEW_COLUMN_FIXED);
    gtk_tree_view_column_set_fixed_width(c, width);
    gtk_tree_view_append_column(GTK_TREE_VIEW(g_tree), c);
    return c;
}
static void on_tool(GtkToolButton *b, gpointer u) { (void)b; do_tool(GPOINTER_TO_INT(u)); }
static void css_load(void)
{
    static GtkCssProvider *p;
    static int was = -1;
    int dark = gm_dark();
    if (dark == was) return;
    was = dark;
    if (!p) {
        p = gtk_css_provider_new();
        gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(p), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }
    char *s = g_strdup_printf(
        ".gm-head { color: %s; font-weight: bold; }\n.gm-title { font-size: 140%%; font-weight: bold; }\n.gm-strong { font-weight: bold; }\n"
        ".gm-dim, .gm-note { color: %s; }\n.gm-note { font-size: 92%%; }\n.gm-small { font-size: 90%%; }\n.gm-desc { color: %s; font-style: italic; }\n"
        ".gm-run { color: %s; }\n.gm-err { color: %s; }\n.gm-link { padding: 0; border: none; background: none; box-shadow: none; min-height: 0; }\n"
        ".gm-tools { padding: 2px; }\n.gm-tools button { padding: 3px 5px; font-size: 92%%; }\n"
        ".gm-details, .gm-details viewport { background-color: @theme_base_color; }\n",
        dark ? "#82b1ff" : "#2f6fde", dark ? "#a9b2bd" : "#5f6b7a", dark ? "#a9b2bd" : "#5f6b7a", dark ? "#5fd38d" : "#1b8549", dark ? "#ff8a80" : "#c8372e");
    gtk_css_provider_load_from_data(p, s, -1, NULL);
    g_free(s);
}
static void on_style(GtkWidget *w, gpointer u) { (void)u; css_load(); gtk_widget_queue_draw(w); }
static gboolean on_close(GtkWidget *w, GdkEvent *e, gpointer u)
{
    int n = 0;
    (void)w; (void)e; (void)u;
    for (int i = 0; i < g_l.n; i++) n += g_l.v[i].running;
    if (n && !gm_ask(mainw(), "Close", "%d VM%s still running. %s on; the manager finds %s again when it starts.", n, n > 1 ? "s are" : " is",
                     n > 1 ? "They keep running" : "It keeps running", n > 1 ? "them" : "it")) return TRUE;
    gtk_main_quit();
    return TRUE;
}
static void main_create(void)
{
    gm_main = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(gm_main), "VirtualSlop VM Manager " VSLOP_VERSION);
    gtk_window_set_default_size(GTK_WINDOW(gm_main), 1290, 700);
    g_signal_connect(gm_main, "delete-event", G_CALLBACK(on_close), NULL);
    GtkWidget *v = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(gm_main), v);

    GtkWidget *tb = gtk_toolbar_new();
    cls(tb, "gm-tools");
    gtk_toolbar_set_style(GTK_TOOLBAR(tb), GTK_TOOLBAR_BOTH);
    gtk_toolbar_set_show_arrow(GTK_TOOLBAR(tb), TRUE);   /* a narrow window: the rest behind an arrow */
    for (size_t i = 0; i < G_N_ELEMENTS(g_tb_def); i++) {
        GtkToolItem *t;
        if (g_tb_def[i].id < 0) t = gtk_separator_tool_item_new();
        else {
            t = gtk_tool_button_new(gm_icon_new(g_tb_def[i].icon, 24), g_tb_def[i].text);
            gtk_tool_item_set_homogeneous(t, FALSE);   /* the whole toolbar fits the window's first width */
            gtk_tool_item_set_tooltip_text(t, g_tb_def[i].tip);
            g_signal_connect(t, "clicked", G_CALLBACK(on_tool), GINT_TO_POINTER(g_tb_def[i].id));
            g_tb[g_tb_def[i].id] = t;
        }
        gtk_toolbar_insert(GTK_TOOLBAR(tb), t, -1);
    }
    gtk_box_pack_start(GTK_BOX(v), tb, FALSE, FALSE, 0);

    g_info = gtk_info_bar_new();
    gtk_info_bar_set_message_type(GTK_INFO_BAR(g_info), GTK_MESSAGE_WARNING);
    g_info_text = gm_label("");
    gtk_label_set_line_wrap(GTK_LABEL(g_info_text), TRUE);
    gtk_container_add(GTK_CONTAINER(gtk_info_bar_get_content_area(GTK_INFO_BAR(g_info))), g_info_text);
    gtk_widget_set_no_show_all(g_info, TRUE);
    gtk_box_pack_start(GTK_BOX(v), g_info, FALSE, FALSE, 0);

    GtkWidget *f = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(f), 6);
    gtk_box_pack_start(GTK_BOX(f), gm_label("Show:"), FALSE, FALSE, 0);
    g_filter = gtk_combo_box_text_new();
    gtk_widget_set_size_request(g_filter, 240, -1);
    g_signal_connect(g_filter, "changed", G_CALLBACK(on_filter), NULL);
    gtk_box_pack_start(GTK_BOX(f), g_filter, FALSE, FALSE, 0);
    g_search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(g_search), "Search");
    gtk_entry_set_width_chars(GTK_ENTRY(g_search), 24);
    g_signal_connect(g_search, "search-changed", G_CALLBACK(on_search), NULL);
    gtk_box_pack_start(GTK_BOX(f), g_search, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(v), f, FALSE, FALSE, 0);

    g_store = gtk_list_store_new(C_NCOL, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                                 G_TYPE_INT, G_TYPE_INT, G_TYPE_INT, G_TYPE_INT);
    g_tree = gtk_tree_view_new_with_model(GTK_TREE_MODEL(g_store));
    gtk_tree_view_set_enable_search(GTK_TREE_VIEW(g_tree), FALSE);
    column("Name", C_NAME, C_NAME, C_ICON, 230);
    g_col_group = column("Group", C_GROUP, C_GROUP, -1, 100);
    column("Type", C_TYPE, C_TYPE, -1, 130);
    column("Memory", C_MEM, C_RAMN, -1, 80);
    column("CPUs", C_CPUS, C_CPUS, -1, 60);
    gtk_tree_view_column_set_expand(column("State", C_STATE, C_STATE, C_DOT, 140), TRUE);
    GtkTreeSortable *so = GTK_TREE_SORTABLE(g_store);
    gtk_tree_sortable_set_sort_func(so, C_GROUP, sort_group, NULL, NULL);
    const int tx[] = { C_NAME, C_TYPE, C_CPUS, C_STATE };
    for (size_t i = 0; i < G_N_ELEMENTS(tx); i++) gtk_tree_sortable_set_sort_func(so, tx[i], sort_text, GINT_TO_POINTER(tx[i]), NULL);
    gtk_tree_sortable_set_sort_column_id(so, C_GROUP, GTK_SORT_ASCENDING);
    g_signal_connect(g_tree, "row-activated", G_CALLBACK(on_activate), NULL);
    g_signal_connect(g_tree, "button-press-event", G_CALLBACK(on_button), NULL);
    g_signal_connect(g_tree, "popup-menu", G_CALLBACK(on_popup_key), NULL);
    g_signal_connect(g_tree, "key-press-event", G_CALLBACK(on_tree_key), NULL);
    g_signal_connect(gtk_tree_view_get_selection(GTK_TREE_VIEW(g_tree)), "changed", G_CALLBACK(on_select), NULL);

    GtkWidget *pane = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL), *ls = gtk_scrolled_window_new(NULL, NULL), *ds = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(ls), g_tree);
    g_details = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_set_border_width(GTK_CONTAINER(g_details), 14);
    gtk_container_add(GTK_CONTAINER(ds), g_details);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(ds), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    cls(ds, "gm-details");
    gtk_paned_pack1(GTK_PANED(pane), ls, TRUE, FALSE);
    gtk_paned_pack2(GTK_PANED(pane), ds, FALSE, FALSE);
    gtk_paned_set_position(GTK_PANED(pane), 850);
    gtk_box_pack_start(GTK_BOX(v), pane, TRUE, TRUE, 0);

    g_status = gm_label("");
    gtk_label_set_ellipsize(GTK_LABEL(g_status), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_set_margin_start(g_status, 8);
    gtk_widget_set_margin_end(g_status, 8);
    gtk_widget_set_margin_top(g_status, 4);
    gtk_widget_set_margin_bottom(g_status, 4);
    gtk_box_pack_start(GTK_BOX(v), g_status, FALSE, FALSE, 0);

    css_load();
    g_signal_connect(gm_main, "style-updated", G_CALLBACK(on_style), NULL);
    gtk_widget_show_all(gm_main);
    gtk_widget_grab_focus(g_tree);
    update_buttons();
}

/* what keeps VMs from starting, above the list: vslop, then KVM, then SDL2 */
static void probe_work(gpointer u) { (void)u; gm_env_probe(); }
static void probe_done(gpointer u)
{
    char why[600];
    (void)u;
    if (!gm_env.vslop_ok) gtk_label_set_text(GTK_LABEL(g_info_text), gm_env.vslop_why);
    else if (!gm_kvm_check(why, sizeof why)) gtk_label_set_text(GTK_LABEL(g_info_text), why);
    else if (!gm_env.has_sdl) gtk_label_set_text(GTK_LABEL(g_info_text), "This vslop was built without SDL2: VMs have no window. Turn on VNC (Settings > Remote display) to see a VM's screen.");
    else return;
    gtk_widget_show(g_info_text);
    gtk_widget_set_no_show_all(g_info, FALSE);
    gtk_widget_show_all(g_info);
}

int main(int argc, char **argv)
{
    const char *lib = NULL, *test = NULL, *iso = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--library") && i + 1 < argc) lib = argv[++i];
        else if (!strcmp(argv[i], "--selftest") && i + 1 < argc) test = argv[++i];
        else if (!strcmp(argv[i], "--iso") && i + 1 < argc) iso = argv[++i];
        else if (!strcmp(argv[i], "-version") || !strcmp(argv[i], "--version")) { printf("vslop-manager %s (Linux/GTK)\n", VSLOP_VERSION); return 0; }
        else {
            printf("vslop-manager %s: the window for VirtualSlop's VMs\n\n  vslop-manager [--library DIR]\n  vslop-manager -version\n", VSLOP_VERSION);
            return strcmp(argv[i], "--help") && strcmp(argv[i], "-h");
        }
    }
    g_set_prgname("vslop-manager");
    if (!gtk_init_check(&argc, &argv)) { fprintf(stderr, "vslop-manager: no display (run it in a desktop session; \"vslop list\" and \"vslop start\" work without one)\n"); return 1; }
    setlocale(LC_NUMERIC, "C");   /* gtk_init() took the locale; numbers in vm.cfg have none */
    g_ui = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    gm_env_init(lib);
    gm_app_icon();
    main_create();
    if (test) { gm_selftest = 1; return gm_test_main(test, iso); }
    gm_task(probe_work, probe_done, NULL);
    gm_refresh(NULL);
    g_timeout_add(2000, on_tick, NULL);
    gtk_main();
    return 0;
}
