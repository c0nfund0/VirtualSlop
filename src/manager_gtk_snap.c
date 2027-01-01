/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_gtk_snap.c - the Linux manager's Snapshots window (see
 * manager_gtk.h): the Windows window's (src/manager_snap_win.h) tree, texts
 * and questions. It reads snapshots.cfg only to show it; every change is
 * `vslop snapshot DIR take|restore|delete|combine`, so one implementation
 * keeps the format and the crash-safe order. A running VM takes and
 * restores by itself, through its control socket; Delete and Combine wait
 * until it is powered off.
 */
#include "manager_gtk.h"

typedef struct {
    GmVm v;
    GmSnaps l;
    GtkWidget *d, *tree, *info, *reason, *bar, *take, *restore, *del, *combine;
    GtkTreeStore *store;
    int run, busy, closing;
    guint timer;
    char what[300], check[1400], check_new[1400], *last;
} Sn;

static int sn_sel(Sn *s)
{
    GtkTreeModel *m;
    GtkTreeIter it;
    int id = 0;
    if (gtk_tree_selection_get_selected(gtk_tree_view_get_selection(GTK_TREE_VIEW(s->tree)), &m, &it)) gtk_tree_model_get(m, &it, 0, &id, -1);
    return id;
}
static void sn_info(Sn *s)
{
    const GmSnap *x = gm_snap_find(&s->l, sn_sel(s)), *cur = gm_snap_find(&s->l, s->l.current);
    GString *t = g_string_new(NULL);
    if (!s->l.have && s->l.err[0]) g_string_append_printf(t, "snapshots.cfg cannot be read: %s\n", s->l.err);
    if (x) {
        g_string_append_printf(t, "%s\nTaken %s (#%d)%s\n%s\n", x->name, x->time[0] ? x->time : "(no time)", x->id,
                               x->id == s->l.current ? "; the current state builds on it" : "",
                               x->state ? "Taken while the VM ran: disks and running state" : "Taken powered off: disks only");
        if (x->note[0]) g_string_append_printf(t, "\n%s\n", x->note);
    } else {
        if (cur) g_string_append_printf(t, "Current state: the disks as they are now, built on \"%s\"\n", cur->name);
        else g_string_append(t, "Current state: no snapshots yet\n");
        g_string_append(t, "\nA snapshot holds the VM's disks (not CDs, not read-only disks) as they are when it is taken. Taken while the VM runs, it holds "
                           "the running machine too: restoring it goes back to that moment, running.\n");
    }
    if (s->check[0] && !s->busy) g_string_append_printf(t, "\nTake is off: %s.\n", s->check);
    if (s->l.pending) g_string_append(t, "\nAn operation was interrupted; the next action finishes it.\n");
    if (s->last && s->last[0]) g_string_append_printf(t, "\nLast action:\n%s", s->last);
    char *c = gm_text(t->str, 0);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(s->info)), c, -1);
    g_free(c);
    char why[400] = "";
    int run = s->run && !s->busy;
    if (s->busy) snprintf(why, sizeof why, "%s", s->what);
    else if (run && s->check[0]) snprintf(why, sizeof why, "Take is off: the running VM cannot be snapshotted now (why, and what to do: on the right).");
    else if (run && x && !x->state)
        snprintf(why, sizeof why, "The VM is running. \"%.100s\" was taken powered off (disks only): power the VM off to restore it. Delete and Combine need "
                 "the VM powered off.", x->name);
    else if (run) snprintf(why, sizeof why, "The VM is running: Take and Restore include its running state. Delete and Combine need the VM powered off.");
    c = gm_text(why, 1);
    gtk_label_set_text(GTK_LABEL(s->reason), c);
    g_free(c);
    g_string_free(t, TRUE);
    gtk_widget_set_sensitive(s->take, !s->busy && !(run && s->check[0]));
    gtk_widget_set_sensitive(s->restore, !s->busy && x && (!run || x->state));
    gtk_widget_set_sensitive(s->del, !s->busy && x && !run);
    gtk_widget_set_sensitive(s->combine, !s->busy && s->l.n > 0 && !run);
    gtk_widget_set_sensitive(s->tree, !s->busy);
    gtk_widget_set_opacity(s->bar, s->busy ? 1 : 0);
    gtk_dialog_set_response_sensitive(GTK_DIALOG(s->d), GTK_RESPONSE_CANCEL, !s->busy);
}
static void sn_fill(Sn *s)
{
    GtkTreeIter at[GM_SNAPS], it;
    int placed[GM_SNAPS] = { 0 }, left;
    gm_snaps_load(s->v.dir, &s->l);
    left = s->l.n;
    gtk_tree_store_clear(s->store);
    for (int pass = 0; pass < GM_SNAPS && left; pass++)   /* parents before children */
        for (int i = 0; i < s->l.n; i++) {
            int p = -1;
            if (placed[i]) continue;
            if (s->l.s[i].parent) {
                for (int k = 0; k < s->l.n && p < 0; k++) if (s->l.s[k].id == s->l.s[i].parent) p = k;
                if (p < 0 || !placed[p]) continue;
            }
            char *t = gm_text(s->l.s[i].name, 1);
            gtk_tree_store_insert_with_values(s->store, &at[i], p < 0 ? NULL : &at[p], -1, 0, s->l.s[i].id, 1, t, 2, PANGO_WEIGHT_NORMAL, -1);
            g_free(t);
            placed[i] = 1; left--;
        }
    int c = -1;
    for (int k = 0; k < s->l.n; k++) if (s->l.s[k].id == s->l.current && placed[k]) c = k;
    gtk_tree_store_insert_with_values(s->store, &it, c < 0 ? NULL : &at[c], -1, 0, 0, 1, "Current state", 2, PANGO_WEIGHT_BOLD, -1);
    gtk_tree_view_expand_all(GTK_TREE_VIEW(s->tree));
    gtk_tree_selection_select_iter(gtk_tree_view_get_selection(GTK_TREE_VIEW(s->tree)), &it);
    sn_info(s);
}

/* What stands in the way of a live snapshot, from the running VM itself
 * ("snapshot check"): asked when the window opens, every few seconds and
 * after each action, so Take says why before it is clicked */
typedef struct { Sn *s; int run; char check[1400]; GmVm v; } Chk;
static int g_checking;
static void chk_work(gpointer u)
{
    static const char pre[] = "snapshot not possible now: ";
    Chk *c = (Chk *)u;
    char err[1400] = "", r[300];
    c->run = gm_vm_running(c->v.dir);
    if (!c->run) return;
    int k = gm_ctl(&c->v, "snapshot check", 2, r, sizeof r, err, sizeof err);
    if (k == 0 && !strncmp(err, pre, sizeof pre - 1)) snprintf(c->check, sizeof c->check, "%s", err + sizeof pre - 1);
    else if (k < 0) snprintf(c->check, sizeof c->check, "%s", err);
}
static Sn *g_open;   /* the window that is open: a check that comes back later is dropped */
static void chk_done(gpointer u)
{
    Chk *c = (Chk *)u;
    g_checking = 0;
    if (g_open && g_open == c->s && !g_open->busy && (g_open->run != c->run || strcmp(g_open->check, c->check))) {
        int was = g_open->run;
        g_open->run = c->run;
        snprintf(g_open->check, sizeof g_open->check, "%s", c->check);
        if (was != c->run) sn_fill(g_open);   /* a saved state is used up at the start */
        else sn_info(g_open);
    }
    g_free(c);
}
static gboolean sn_check(gpointer u)
{
    Sn *s = (Sn *)u;
    if (g_checking || s->busy) return TRUE;
    Chk *c = g_new0(Chk, 1);
    c->s = s;
    c->v = s->v;
    g_checking = 1;
    gm_task(chk_work, chk_done, c);
    return TRUE;
}

static void sn_line(const char *line, int pct, gpointer u)
{
    Sn *s = (Sn *)u;
    if (pct < 0) { gtk_progress_bar_pulse(GTK_PROGRESS_BAR(s->bar)); return; }
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(s->bar), pct / 100.0);
    snprintf(s->what, sizeof s->what, "%s", line);
    gtk_label_set_text(GTK_LABEL(s->reason), line);
}
static void sn_done(int code, const char *out, gpointer u)
{
    Sn *s = (Sn *)u;
    s->busy = 0;
    g_free(s->last);
    s->last = gm_tidy(out);
    s->run = gm_vm_running(s->v.dir);
    sn_fill(s);
    sn_check(s);
    if (code != 0) gm_say(GTK_WINDOW(s->d), GTK_MESSAGE_WARNING, "%s", s->last[0] ? s->last : "vslop snapshot failed.");
}
static gboolean sn_pulse(gpointer u)
{
    Sn *s = (Sn *)u;
    if (s->busy && gtk_progress_bar_get_fraction(GTK_PROGRESS_BAR(s->bar)) <= 0) gtk_progress_bar_pulse(GTK_PROGRESS_BAR(s->bar));
    return TRUE;
}
static void sn_run(Sn *s, const char *const *args, int n)
{
    const char *a[14];
    int k = 0;
    if (!gm_env.vslop_ok) { gm_say(GTK_WINDOW(s->d), GTK_MESSAGE_ERROR, "%s", gm_env.vslop_why); return; }
    a[k++] = "snapshot"; a[k++] = "--library"; a[k++] = gm_env.library; a[k++] = s->v.dir;
    for (int i = 0; i < n; i++) a[k++] = args[i];
    a[k] = NULL;
    int run = gm_vm_running(s->v.dir), take = !strcmp(args[0], "take"), del = !strcmp(args[0], "delete"), comb = !strcmp(args[0], "combine");
    snprintf(s->what, sizeof s->what, "%s%s", take ? "Taking the snapshot..." : del ? "Deleting the snapshot (its disks are merged)..." :
             comb ? "Combining the disks (every snapshot is deleted)..." : "Restoring the snapshot...",
             run && !del && !comb ? " The running VM writes or reads all its memory: this can take a minute." : "");
    s->busy = 1;
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(s->bar), 0);
    sn_info(s);
    gm_job_start(a, sn_line, sn_done, s);
}
static void sn_default_name(char *out, size_t n)
{
    GDateTime *t = g_date_time_new_now_local();
    char *s = g_date_time_format(t, "Snapshot %Y-%m-%d %H.%M");
    snprintf(out, n, "%s", s);
    g_free(s);
    g_date_time_unref(t);
}
static void on_take(GtkWidget *w, gpointer u)
{
    Sn *s = (Sn *)u;
    char def[104], name[104], note[2004];
    GtkWidget *d = gm_dialog(GTK_WINDOW(s->d), "Take a snapshot", "Take"), *g = gtk_grid_new(), *view, *box = gtk_dialog_get_content_area(GTK_DIALOG(d));
    (void)w;
    sn_default_name(def, sizeof def);
    GtkWidget *e = gm_entry(def, 0), *sc = gm_text_view(&view, 0);
    gtk_entry_set_max_length(GTK_ENTRY(e), 100);
    gtk_text_view_set_editable(GTK_TEXT_VIEW(view), TRUE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(view), TRUE);
    gtk_text_view_set_accepts_tab(GTK_TEXT_VIEW(view), FALSE);
    gtk_grid_set_column_spacing(GTK_GRID(g), 10);
    gm_grid(g, 0, "_Name:", e);
    gtk_container_add(GTK_CONTAINER(box), g);
    gtk_container_add(GTK_CONTAINER(box), gm_label("Description:"));
    gtk_container_add(GTK_CONTAINER(box), sc);
    gtk_container_add(GTK_CONTAINER(box), gm_note("The snapshot holds the VM's disks as they are now and, while the VM runs, its running state too."));
    g_object_set_data(G_OBJECT(d), "name", e);
    gtk_window_set_default_size(GTK_WINDOW(d), 480, 300);
    gtk_widget_show_all(d);
    int go = 0;
    while (!go && gm_dlg_run(d, "take") == GTK_RESPONSE_OK) {
        GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
        GtkTextIter i0, i1;
        size_t k = 0;
        gtk_text_buffer_get_bounds(b, &i0, &i1);
        char *t = gtk_text_buffer_get_text(b, &i0, &i1, FALSE);
        for (const char *p = t; *p && k + 7 < sizeof note; ) {   /* line breaks as "\n" for -note; whole characters */
            const char *q = g_utf8_next_char(p);
            if (*p == '\n') { note[k++] = '\\'; note[k++] = 'n'; }
            else if ((unsigned char)*p >= 0x20 || *p == '\t') { memcpy(note + k, p, (size_t)(q - p)); k += (size_t)(q - p); }
            p = q;
        }
        note[k] = 0;
        g_free(t);
        if (!gm_get(e)[0] || strlen(gm_get(e)) >= sizeof name) { gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "Give the snapshot a name (at most 100 bytes)."); continue; }
        snprintf(name, sizeof name, "%s", gm_get(e));
        go = 1;
    }
    gtk_widget_destroy(d);
    if (!go) return;
    const char *a[] = { "take", name, "-note", note };
    sn_run(s, a, note[0] ? 4 : 2);
}
static void on_restore(GtkWidget *w, gpointer u)
{
    Sn *s = (Sn *)u;
    const GmSnap *x = gm_snap_find(&s->l, sn_sel(s)), *cur = gm_snap_find(&s->l, s->l.current);
    (void)w;
    if (!x) return;
    char *q = g_strdup_printf("The VM's disks go back to how they were when \"%s\" was taken%s. The changes made to them since \"%s\" (the current state) are "
                              "lost, unless you keep them.", x->name,
                              s->run ? ", and the running VM to that moment (what it does now is lost too, unless kept)" : "", cur ? cur->name : "?"), *t = gm_text(q, 1);
    GtkWidget *d = gm_dialog(GTK_WINDOW(s->d), "Restore", "Restore"), *box = gtk_dialog_get_content_area(GTK_DIALOG(d)), *n = gm_label(t);
    gtk_label_set_line_wrap(GTK_LABEL(n), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(n), 60);
    GtkWidget *keep = gtk_radio_button_new_with_label(NULL, "Keep the current state as a snapshot first, then restore");
    GtkWidget *drop = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(keep), "Discard the current state");
    gtk_container_add(GTK_CONTAINER(box), n);
    gtk_container_add(GTK_CONTAINER(box), keep);
    gtk_container_add(GTK_CONTAINER(box), drop);
    g_object_set_data(G_OBJECT(d), "drop", drop);
    gtk_widget_show_all(d);
    int r = gm_dlg_run(d, "restore"), k = gm_on(keep);
    gtk_widget_destroy(d);
    g_free(q); g_free(t);
    if (r != GTK_RESPONSE_OK) return;
    char def[104], nm[104], *kn;
    sn_default_name(def, sizeof def);
    snprintf(nm, sizeof nm, "%s", x->name);
    char *sh = g_utf8_make_valid(nm, -1), *cut = g_utf8_substring(sh, 0, MIN(g_utf8_strlen(sh, -1), 20));   /* 104 bytes with the rest around it */
    kn = g_strdup_printf("Before restoring %s (%s)", cut, def + 9);
    const char *a[] = { "restore", nm, "-keep", kn };
    sn_run(s, a, k ? 4 : 2);
    g_free(sh); g_free(cut); g_free(kn);
}
static void on_delete(GtkWidget *w, gpointer u)
{
    Sn *s = (Sn *)u;
    const GmSnap *x = gm_snap_find(&s->l, sn_sel(s));
    char nm[104];
    (void)w;
    if (!x) return;
    snprintf(nm, sizeof nm, "%s", x->name);
    if (!gm_ask(GTK_WINDOW(s->d), "Delete", "Delete the snapshot \"%s\"?\n\nThe disks of the current state and of the other snapshots do not change: what only this "
                "snapshot held is merged into the state that follows it. That copies data and can take a while for a large disk; it needs free space on the "
                "drive (vslop checks first, and keeps 2 GB free).", nm)) return;
    const char *a[] = { "delete", nm };
    sn_run(s, a, 2);
}
static void on_combine(GtkWidget *w, gpointer u)
{
    Sn *s = (Sn *)u;
    GString *l = g_string_new(NULL);
    (void)w;
    for (int i = 0; i < s->l.n && i <= 12; i++) {
        if (i == 12) g_string_append_printf(l, "  ... and %d more\n", s->l.n - i);
        else g_string_append_printf(l, "  - %s%s\n", s->l.s[i].name, s->l.s[i].state ? " (and its saved running state)" : "");
    }
    int n = s->l.n, yes = gm_ask(GTK_WINDOW(s->d), "Combine", "Combine the disks into one image each?\n\nEvery disk keeps its current state, and every snapshot is "
                "deleted - this cannot be undone. %s %d snapshot%s go%s:\n\n%s\nvslop writes a new copy of each disk next to it first and removes the old files only "
                "after switching over, so it needs free space for the disk's data (it checks first) and can take a while.",
                n == 1 ? "This" : "These", n, n == 1 ? "" : "s", n == 1 ? "es" : "", l->str);
    g_string_free(l, TRUE);
    const char *a[] = { "combine", "-yes" };
    if (yes) sn_run(s, a, 2);
}
static void on_sel(GtkTreeSelection *t, gpointer u) { (void)t; if (!((Sn *)u)->closing) sn_info((Sn *)u); }
static GtkWidget *button(GtkWidget *box, const char *t, GCallback f, gpointer u)
{
    GtkWidget *b = gtk_button_new_with_mnemonic(t);
    g_signal_connect(b, "clicked", f, u);
    gtk_box_pack_start(GTK_BOX(box), b, FALSE, FALSE, 0);
    return b;
}
static gboolean on_close(GtkWidget *w, GdkEvent *e, gpointer u) { (void)w; (void)e; return ((Sn *)u)->busy; }
static void on_response(GtkDialog *d, int r, gpointer u)   /* Esc while vslop works: the window stays */
{
    (void)r;
    if (((Sn *)u)->busy) g_signal_stop_emission_by_name(d, "response");
}
void gm_do_snapshots(const GmVm *v)
{
    Sn *s = g_new0(Sn, 1);
    s->v = *v;
    s->run = v->running;
    char *t = g_strdup_printf("Snapshots of %s", gm_vm_name(v)), *title = gm_text(t, 1);
    s->d = gm_dialog(GTK_WINDOW(gm_main), title, NULL);
    g_free(t); g_free(title);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(s->d)), *p = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL), *ts = gtk_scrolled_window_new(NULL, NULL);
    s->store = gtk_tree_store_new(3, G_TYPE_INT, G_TYPE_STRING, G_TYPE_INT);
    s->tree = gtk_tree_view_new_with_model(GTK_TREE_MODEL(s->store));
    g_object_unref(s->store);
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(s->tree), FALSE);
    gtk_tree_view_set_enable_tree_lines(GTK_TREE_VIEW(s->tree), TRUE);
    gtk_tree_view_append_column(GTK_TREE_VIEW(s->tree), gtk_tree_view_column_new_with_attributes("", gtk_cell_renderer_text_new(), "text", 1, "weight", 2, NULL));
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(ts), GTK_SHADOW_IN);
    gtk_container_add(GTK_CONTAINER(ts), s->tree);
    gtk_paned_pack1(GTK_PANED(p), ts, FALSE, FALSE);
    gtk_paned_pack2(GTK_PANED(p), gm_text_view(&s->info, 0), TRUE, FALSE);
    gtk_paned_set_position(GTK_PANED(p), 320);
    gtk_box_pack_start(GTK_BOX(box), p, TRUE, TRUE, 0);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    s->reason = gm_note("");
    gtk_label_set_max_width_chars(GTK_LABEL(s->reason), 80);
    gtk_widget_set_hexpand(s->reason, TRUE);
    s->bar = gtk_progress_bar_new();
    gtk_widget_set_valign(s->bar, GTK_ALIGN_CENTER);
    gtk_widget_set_size_request(s->bar, 200, -1);
    gtk_box_pack_start(GTK_BOX(row), s->reason, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(row), s->bar, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    GtkWidget *bs = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    s->take = button(bs, "_Take...", G_CALLBACK(on_take), s);
    s->restore = button(bs, "_Restore...", G_CALLBACK(on_restore), s);
    s->del = button(bs, "_Delete...", G_CALLBACK(on_delete), s);
    s->combine = button(bs, "C_ombine...", G_CALLBACK(on_combine), s);
    gtk_box_pack_start(GTK_BOX(box), bs, FALSE, FALSE, 0);
    g_signal_connect(gtk_tree_view_get_selection(GTK_TREE_VIEW(s->tree)), "changed", G_CALLBACK(on_sel), s);
    g_signal_connect(s->d, "delete-event", G_CALLBACK(on_close), s);
    g_signal_connect(s->d, "response", G_CALLBACK(on_response), s);
    g_object_set_data(G_OBJECT(s->d), "take", s->take);
    g_object_set_data(G_OBJECT(s->d), "restore", s->restore);
    g_object_set_data(G_OBJECT(s->d), "delete", s->del);
    g_object_set_data(G_OBJECT(s->d), "tree", s->tree);
    g_object_set_data(G_OBJECT(s->d), "busy", &s->busy);
    gtk_window_set_default_size(GTK_WINDOW(s->d), 860, 480);
    gtk_widget_show_all(s->d);
    g_open = s;
    sn_fill(s);
    sn_check(s);
    guint pt = g_timeout_add(120, sn_pulse, s);
    s->timer = g_timeout_add(3000, sn_check, s);
    gm_dlg_run(s->d, "snapshots");
    while (s->busy) gtk_main_iteration();
    s->closing = 1;
    g_open = NULL;
    g_source_remove(s->timer);
    g_source_remove(pt);
    gtk_widget_destroy(s->d);
    g_free(s->last);
    g_free(s);
    gm_refresh(NULL);
}
