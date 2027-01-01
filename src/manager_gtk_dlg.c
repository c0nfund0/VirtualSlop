/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_gtk_dlg.c - the Linux manager's smaller windows (see
 * manager_gtk.h): New VM, Log, Preferences, Clone, Import and Export of an
 * appliance, Show command line. The wording is the Windows dialogs'
 * (src/manager.rc) where the two do the same thing.
 */
#define _GNU_SOURCE   /* pread, lstat */
#include "manager_gtk.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static GtkWindow *mainw(void) { return GTK_WINDOW(gm_main); }
static GtkWidget *content(GtkWidget *d) { return gtk_dialog_get_content_area(GTK_DIALOG(d)); }
static GtkWidget *grid_new(void)
{
    GtkWidget *g = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g), 8);
    gtk_grid_set_column_spacing(GTK_GRID(g), 10);
    return g;
}
static GtkWidget *frame_new(const char *title, GtkWidget *in)
{
    GtkWidget *f = gtk_frame_new(title);
    gtk_container_set_border_width(GTK_CONTAINER(in), 10);
    gtk_container_add(GTK_CONTAINER(f), in);
    return f;
}
static void put_text(GtkWidget *view, const char *t)
{
    char *c = gm_text(t, 0);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(view)), c, -1);
    g_free(c);
}

/* ------------------------------------------------------------ New VM */
#define W(n) GTK_WIDGET(g_object_get_data(d, n))
static void new_sensitive(GtkWidget *w, gpointer u)
{
    GObject *d = G_OBJECT(u);
    int os = gm_sel(W("os"));
    char t[MGR_PATH];
    int sb = os != MGR_OS_OTHER && gm_get(W("fw"))[0] == '/' && gm_fw_vars_for(gm_get(W("fw")), 1, t, sizeof t);
    (void)w;
    gtk_widget_set_sensitive(W("gb"), gm_on(W("dnew")));
    gtk_widget_set_sensitive(W("fmt"), gm_on(W("dnew")));
    gtk_widget_set_sensitive(W("fwrow"), os != MGR_OS_OTHER);
    gtk_widget_set_sensitive(W("sb"), sb);
    if (!sb) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(W("sb")), FALSE);
}
static void new_type(GtkWidget *c, gpointer u)
{
    GObject *d = G_OBJECT(u);
    int k = gm_sel(c);
    MgrVm *vm = g_new0(MgrVm, 1);
    char fw[MGR_PATH];
    gm_fw_default(fw, sizeof fw);
    mgr_preset(vm, k, fw);   /* the type's own memory and CPUs */
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(W("ram")), vm->ram_mb ? vm->ram_mb : 512);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(W("cpus")), vm->cpus ? vm->cpus : 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(W("gb")), k == MGR_OS_WIN11 ? 64 : k == MGR_OS_OTHER ? 2 : 32);
    g_free(vm);
    new_sensitive(c, u);
}
static void new_browsed(GtkWidget *w, gpointer u)   /* a disk was named: that is the choice */
{
    GObject *d = G_OBJECT(u);
    if (gm_get(w)[0]) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(W("dold")), TRUE);
}
static void new_read(GObject *d, GmNew *nv)
{
    memset(nv, 0, sizeof *nv);
    char *n = g_strstrip(g_strdup(gm_get(W("name"))));
    snprintf(nv->name, sizeof nv->name, "%s", n);
    g_free(n);
    nv->os = gm_sel(W("os"));
    nv->disk = gm_on(W("dnew")) ? 0 : gm_on(W("dold")) ? 1 : 2;
    nv->disk_gb = (unsigned)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(W("gb")));
    nv->ram_mb = (unsigned)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(W("ram")));
    nv->cpus = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(W("cpus")));
    nv->format = gm_sel(W("fmt"));
    snprintf(nv->disk_path, sizeof nv->disk_path, "%s", nv->disk == 1 ? gm_get(W("path")) : "");
    snprintf(nv->iso, sizeof nv->iso, "%s", gm_get(W("iso")));
    snprintf(nv->fw, sizeof nv->fw, "%s", nv->os == MGR_OS_OTHER ? "" : gm_get(W("fw")));
    nv->secure_boot = gm_on(W("sb"));
}
#undef W
static int new_make(GtkWindow *parent, const GmNew *nv, char *dir, size_t dirn)
{
    char diskp[MGR_PATH], err[1200], mb[32], what[120];
    if (nv->disk == 0 && !gm_env.vslop_ok) { gm_say(parent, GTK_MESSAGE_ERROR, "%s", gm_env.vslop_why[0] ? gm_env.vslop_why : "vslop was not found."); return 0; }
    if (!gm_new_begin(nv, dir, dirn, diskp, sizeof diskp, err, sizeof err)) { gm_say(parent, GTK_MESSAGE_WARNING, "%s", err); return 0; }
    if (diskp[0]) {
        snprintf(mb, sizeof mb, "%llu", nv->disk_gb * 1024ull);
        snprintf(what, sizeof what, "Creating the disk (%u GB)...", nv->disk_gb);
        const char *a[] = { "-create", diskp, mb, NULL };
        char *out = NULL;
        int code = gm_job_run_dialog(parent, "New VM", what, a, NULL, &out);
        if (code != 0) {
            gm_new_undo(dir, diskp);
            if (code != GM_JOB_CANCELLED) gm_say(parent, GTK_MESSAGE_ERROR, "Creating the disk failed:\n%s", out);
            g_free(out);
            return 0;
        }
        g_free(out);
    }
    if (!gm_new_finish(nv, dir, diskp[0] ? strrchr(diskp, '/') + 1 : "", err, sizeof err)) {
        gm_new_undo(dir, diskp);
        gm_say(parent, GTK_MESSAGE_ERROR, "%s", err);
        return 0;
    }
    return 1;
}
void gm_do_new(void)
{
    static const char *const fmts[] = { "Raw image (.img)", "VirtualBox (.vdi)", "Hyper-V (.vhdx)" };
    GtkWidget *d = gm_dialog(mainw(), "New VM", "Create"), *g = grid_new();
    char fw[MGR_PATH], dir[MGR_PATH];
    gm_fw_default(fw, sizeof fw);
#define KEEP(n, w) g_object_set_data(G_OBJECT(d), n, w)
    GtkWidget *name = gm_entry("", 0), *os = gm_combo(mgr_os_names, MGR_OS_N, 0);
    gtk_entry_set_max_length(GTK_ENTRY(name), MGR_NAME / 2);
    GtkWidget *ram = gtk_spin_button_new_with_range(MGR_RAM_MIN, MGR_RAM_MAX, 512), *cpus = gtk_spin_button_new_with_range(1, MGR_CPUS_MAX, 1);
    gtk_widget_set_halign(ram, GTK_ALIGN_START);
    gtk_widget_set_halign(cpus, GTK_ALIGN_START);
    gm_grid(g, 0, "_Name:", name);
    gm_grid(g, 1, "_Type:", os);
    gm_grid(g, 2, "_Memory (MB):", ram);
    gm_grid(g, 3, "C_PUs:", cpus);

    GtkWidget *dg = grid_new(), *dnew = gtk_radio_button_new_with_mnemonic(NULL, "C_reate a new disk of"),
        *dold = gtk_radio_button_new_with_mnemonic_from_widget(GTK_RADIO_BUTTON(dnew), "Use an _existing disk, where it is:"),
        *dnone = gtk_radio_button_new_with_mnemonic_from_widget(GTK_RADIO_BUTTON(dnew), "No dis_k"),
        *gb = gtk_spin_button_new_with_range(1, 65536, 1), *fmt = gm_combo(fmts, 3, 0), *path = gm_entry("", 0);
    GtkWidget *nr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(nr), dnew, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(nr), gb, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(nr), gm_label("GB, as"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(nr), fmt, FALSE, FALSE, 0);
    GtkWidget *grows = gm_note("It takes little space at first and grows as the guest writes.");
    GtkWidget *pr = gm_file_row(path, "Disk image", "Disk images", "*.img;*.vdi;*.vhd;*.vhdx;*.raw;*.vbox", 0);
    gtk_widget_set_margin_start(grows, 26);
    gtk_widget_set_margin_start(pr, 26);
    gtk_grid_attach(GTK_GRID(dg), nr, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(dg), grows, 0, 1, 1, 1);
    gtk_grid_attach(GTK_GRID(dg), dold, 0, 2, 1, 1);
    gtk_grid_attach(GTK_GRID(dg), pr, 0, 3, 1, 1);
    gtk_grid_attach(GTK_GRID(dg), dnone, 0, 4, 1, 1);
    gm_grid(g, 4, NULL, frame_new("Disk", dg));

    GtkWidget *iso = gm_entry("", 0), *fwe = gm_entry(fw, 0), *sb = gm_check("Secure _Boot (needs the firmware that comes with vslop)", 0);
    GtkWidget *fwrow = gm_file_row(fwe, "UEFI firmware", "Firmware", "*.fd;*.bin", 0);
    gm_grid(g, 5, "Install _ISO (optional):", gm_file_row(iso, "Install ISO", "CD/DVD images", "*.iso;*.ISO", 0));
    gm_grid(g, 6, "_UEFI firmware:", fwrow);
    gtk_grid_attach(GTK_GRID(g), sb, 1, 7, 1, 1);
    gm_grid(g, 8, NULL, gm_note(GM_FW_HELP));
    KEEP("name", name); KEEP("os", os); KEEP("ram", ram); KEEP("cpus", cpus); KEEP("gb", gb); KEEP("fmt", fmt); KEEP("path", path);
    KEEP("dnew", dnew); KEEP("dold", dold); KEEP("dnone", dnone); KEEP("iso", iso); KEEP("fw", fwe); KEEP("fwrow", fwrow); KEEP("sb", sb);
    g_signal_connect(os, "changed", G_CALLBACK(new_type), d);
    g_signal_connect(dnew, "toggled", G_CALLBACK(new_sensitive), d);
    g_signal_connect(dold, "toggled", G_CALLBACK(new_sensitive), d);
    g_signal_connect(path, "changed", G_CALLBACK(new_browsed), d);
    g_signal_connect(fwe, "changed", G_CALLBACK(new_sensitive), d);
    gtk_container_add(GTK_CONTAINER(content(d)), g);
    new_type(os, d);
    gtk_window_set_default_size(GTK_WINDOW(d), 600, -1);
    gtk_widget_show_all(d);
    while (gm_dlg_run(d, "new") == GTK_RESPONSE_OK) {
        GmNew nv;
        char err[600];
        new_read(G_OBJECT(d), &nv);
        if (!gm_new_check(&nv, err, sizeof err)) { gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "%s", err); continue; }
        if (nv.os != MGR_OS_OTHER && !nv.fw[0] &&
            !gm_ask(GTK_WINDOW(d), "Create anyway", "%s needs UEFI firmware, which was not found.\n\n%s\n\nCreate the VM anyway (choose the firmware later in "
                    "Settings)?", mgr_os_names[nv.os], GM_FW_HELP)) continue;
        if (!new_make(GTK_WINDOW(d), &nv, dir, sizeof dir)) continue;
        gm_refresh(dir);
        gm_status("Created \"%s\"", nv.name);
        break;
    }
    gtk_widget_destroy(d);
}

/* ------------------------------------------------------------ Log */
#define LOG_TAIL (512 * 1024)
/* want: the file asked for (UI thread); the rest is the worker's while busy */
typedef struct { char dir[MGR_PATH]; GtkWidget *view; guint timer; int want, file, busy, gone, changed; long long size, mt; char *text; } Log;
static void log_free(Log *l) { g_free(l->text); g_free(l); }
/* in a thread: the end of console.log, when it changed */
static void log_work(gpointer u)
{
    Log *l = (Log *)u;
    char p[MGR_PATH];
    struct stat st;
    l->changed = 0;
    int f = mgr_join(l->dir, l->file ? "console.old.log" : "console.log", p, sizeof p) ? open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK) : -1;
    if (f < 0 || fstat(f, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (f >= 0) close(f);
        if (l->size != -1) { l->size = -1; l->changed = 1; l->text = g_strdup(l->file ? "No log of the start before." : "No log yet: vslop writes it when the VM starts."); }
        return;
    }
    if (st.st_size != l->size || st.st_mtime != l->mt) {
        off_t at = st.st_size > LOG_TAIL ? st.st_size - LOG_TAIL : 0;
        char *b = (char *)g_malloc(LOG_TAIL + 1);
        ssize_t n = pread(f, b, LOG_TAIL, at);
        if (n < 0) n = 0;
        for (ssize_t i = 0; i < n; i++) if (!b[i]) b[i] = ' ';
        b[n] = 0;
        l->text = gm_text(b, 0);
        g_free(b);
        l->size = st.st_size; l->mt = st.st_mtime; l->changed = 1;
    }
    close(f);
}
static void log_show(gpointer u)
{
    Log *l = (Log *)u;
    l->busy = 0;
    if (l->gone) { log_free(l); return; }
    if (!l->changed) return;
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(l->view));
    GtkTextIter e;
    gtk_text_buffer_set_text(b, l->text, -1);
    g_free(l->text);
    l->text = NULL;
    gtk_text_buffer_get_end_iter(b, &e);
    gtk_text_buffer_place_cursor(b, &e);
    gtk_text_view_scroll_to_mark(GTK_TEXT_VIEW(l->view), gtk_text_buffer_get_insert(b), 0, FALSE, 0, 0);
}
static gboolean log_tick(gpointer u)
{
    Log *l = (Log *)u;
    if (l->busy) return TRUE;
    if (l->want != l->file) { l->file = l->want; l->size = -2; }
    l->busy = 1;
    gm_task(log_work, log_show, l);
    return TRUE;
}
static void log_which(GtkWidget *w, gpointer u) { ((Log *)u)->want = gm_sel(w); log_tick(u); }
void gm_do_log(const GmVm *v)
{
    static const char *const files[] = { "This start (console.log)", "The start before (console.old.log)" };
    Log *l = g_new0(Log, 1);
    char *t = g_strdup_printf("Log - %s", gm_vm_name(v)), *title = gm_text(t, 1);
    GtkWidget *d = gm_dialog(mainw(), title, NULL), *which = gm_combo(files, 2, 0);
    g_free(t); g_free(title);
    snprintf(l->dir, sizeof l->dir, "%s", v->dir);
    l->size = -2;
    gtk_widget_set_halign(which, GTK_ALIGN_START);
    g_signal_connect(which, "changed", G_CALLBACK(log_which), l);
    gtk_container_add(GTK_CONTAINER(content(d)), which);
    gtk_container_add(GTK_CONTAINER(content(d)), gm_text_view(&l->view, 1));
    gtk_window_set_default_size(GTK_WINDOW(d), 820, 520);
    gtk_widget_show_all(d);
    log_tick(l);
    l->timer = g_timeout_add(1000, log_tick, l);
    gm_dlg_run(d, "log");
    g_source_remove(l->timer);
    gtk_widget_destroy(d);
    if (l->busy) l->gone = 1;   /* log_show() frees it */
    else log_free(l);
}

/* ------------------------------------------------------------ Preferences */
void gm_do_prefs(void)
{
    GtkWidget *d = gm_dialog(mainw(), "Preferences", "OK"), *b = content(d);
    GtkWidget *lib = gm_entry(gm_env.library, 0), *lr = gm_file_row(lib, "VM library", NULL, NULL, 1);
    char fw[MGR_PATH], t[600];
    gm_fw_default(fw, sizeof fw);
    GtkWidget *fwe = gm_entry(gm_env.set.ovmf, 0);
    gtk_entry_set_placeholder_text(GTK_ENTRY(fwe), fw[0] ? fw : "not found: install the package \"ovmf\"");
    gtk_container_add(GTK_CONTAINER(b), gm_label("VM library: the folder that holds one folder per VM:"));
    gtk_container_add(GTK_CONTAINER(b), lr);
    if (gm_env.library_why) {
        gtk_widget_set_sensitive(lr, FALSE);
        snprintf(t, sizeof t, "Given by %s this time; the library in the settings is not used.", gm_env.library_why);
        gtk_container_add(GTK_CONTAINER(b), gm_note(t));
    }
    gtk_container_add(GTK_CONTAINER(b), gm_label("UEFI firmware, used for new Windows 11 and Linux VMs (empty: found by itself):"));
    gtk_container_add(GTK_CONTAINER(b), gm_file_row(fwe, "UEFI firmware", "Firmware", "*.fd;*.bin", 0));
    gtk_container_add(GTK_CONTAINER(b), gm_note(GM_FW_HELP));
    snprintf(t, sizeof t, "vslop: %.400s%s%s", gm_env.vslop[0] ? gm_env.vslop : "not found", gm_env.vslop_ver[0] ? ", version " : "", gm_env.vslop_ver);
    gtk_container_add(GTK_CONTAINER(b), gm_note(t));
    g_object_set_data(G_OBJECT(d), "lib", lib);
    g_object_set_data(G_OBJECT(d), "fw", fwe);
    gtk_window_set_default_size(GTK_WINDOW(d), 560, -1);
    gtk_widget_show_all(d);
    while (gm_dlg_run(d, "prefs") == GTK_RESPONSE_OK) {
        char err[700];
        const char *l = gm_get(lib), *f = gm_get(fwe);
        if (l[0] != '/' || !mgr_value_ok(l) || strlen(l) >= MGR_PATH) { gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "Give the library folder's full path."); continue; }
        if (f[0] && (f[0] != '/' || !mgr_value_ok(f) || strlen(f) >= MGR_PATH || !g_file_test(f, G_FILE_TEST_IS_REGULAR))) {
            gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "The firmware file %s does not exist (give its full path, or leave it empty).", f);
            continue;
        }
        MgrSettings old = gm_env.set;
        if (!gm_env.library_why && strcmp(l, gm_env.library)) snprintf(gm_env.set.library, sizeof gm_env.set.library, "%s", l);
        snprintf(gm_env.set.ovmf, sizeof gm_env.set.ovmf, "%s", f);
        if (!gm_settings_save(err, sizeof err)) { gm_env.set = old; gm_say(GTK_WINDOW(d), GTK_MESSAGE_ERROR, "The settings were not saved: %s", err); continue; }
        if (!gm_env.library_why && gm_env.set.library[0]) snprintf(gm_env.library, sizeof gm_env.library, "%s", gm_env.set.library);
        gm_refresh(NULL);
        break;
    }
    gtk_widget_destroy(d);
}

/* ------------------------------------------------------------ Show command line */
static void copy_text(GtkWidget *w, gpointer u)
{
    GtkTextBuffer *b = gtk_text_view_get_buffer(GTK_TEXT_VIEW(u));
    GtkTextIter s, e;
    (void)w;
    gtk_text_buffer_get_bounds(b, &s, &e);
    char *t = gtk_text_buffer_get_text(b, &s, &e, FALSE);
    gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), t, -1);
    g_free(t);
}
void gm_do_cmdline(const GmVm *v)
{
    static char line[40000];
    char err[600] = "";
    unsigned fl = 0;
    GtkWidget *d = gm_dialog(mainw(), "Command line", NULL), *b = content(d), *view, *c = gtk_button_new_with_mnemonic("_Copy");
    int ok = gm_cmdline(v, line, sizeof line, &fl, err, sizeof err);
    char *q = g_shell_quote(gm_env.vslop[0] ? gm_env.vslop : "vslop"), *qd = g_shell_quote(v->dir), *t = g_strdup_printf("%s start %s", q, qd);
    gtk_container_add(GTK_CONTAINER(b), gm_label("What Start runs, in a terminal (it also finds the USB devices and keeps the log):"));
    GtkWidget *e = gm_entry(t, 0);
    gtk_editable_set_editable(GTK_EDITABLE(e), FALSE);
    gtk_container_add(GTK_CONTAINER(b), e);
    gtk_container_add(GTK_CONTAINER(b), gm_label("The command that itself starts, quoted for the shell:"));
    gtk_container_add(GTK_CONTAINER(b), gm_text_view(&view, 1));
    put_text(view, ok ? line : err);
    if (fl & GM_CL_HIDDEN) gtk_container_add(GTK_CONTAINER(b), gm_note("A token or password is shown as <hidden>: put in the value from vm.cfg or manager.cfg."));
    if (fl & GM_CL_USB) gtk_container_add(GTK_CONTAINER(b), gm_note("USB devices (Settings > USB devices) are looked up at each start and added as -usbdev BUSID."));
    gtk_widget_set_halign(c, GTK_ALIGN_START);
    gtk_widget_set_sensitive(c, ok);
    g_signal_connect(c, "clicked", G_CALLBACK(copy_text), view);
    gtk_container_add(GTK_CONTAINER(b), c);
    gtk_window_set_default_size(GTK_WINDOW(d), 680, 320);
    gtk_widget_show_all(d);
    gm_dlg_run(d, "cmdline");
    gtk_widget_destroy(d);
    g_free(q); g_free(qd); g_free(t);
}

/* ------------------------------------------------------------ Clone */
static void clone_linked(GtkWidget *w, gpointer u) { gtk_widget_set_sensitive(GTK_WIDGET(u), gm_on(w)); }
void gm_do_clone(const GmVm *sel)
{
    GmVm *v = (GmVm *)g_memdup2(sel, sizeof *sel);
    GmSnaps *sn = g_new0(GmSnaps, 1);
    char nm[MGR_NAME + 16], why[600];
    GtkWidget *d = gm_dialog(mainw(), "Clone a VM", "Clone"), *g = grid_new(), *snap = gtk_combo_box_text_new();
    snprintf(nm, sizeof nm, "%.*s copy", MGR_NAME - 8, gm_vm_name(v));
    GtkWidget *name = gm_entry(nm, 0), *linked = gm_check("_Linked clone, on the snapshot:", 0);
    gtk_entry_set_max_length(GTK_ENTRY(name), MGR_NAME - 1);
    gm_snaps_load(v->dir, sn);
    int cur = 0, n = 0;
    for (int i = 0; sn->have && !sn->pending && i < sn->n; i++) {
        if (!sn->s[i].name[0] || !strcmp(sn->s[i].name, MGR_SAVED_NAME)) continue;
        char *t = gm_text(sn->s[i].name, 1), id[16];
        snprintf(id, sizeof id, "%d", i);
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(snap), id, t);
        g_free(t);
        if (sn->s[i].id == sn->current) cur = n;
        n++;
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(snap), n ? cur : -1);
    gtk_widget_set_sensitive(linked, n > 0);
    gtk_widget_set_sensitive(snap, FALSE);
    g_signal_connect(linked, "toggled", G_CALLBACK(clone_linked), snap);
    gm_grid(g, 0, "_Name of the copy:", name);
    gm_grid(g, 1, NULL, gm_note("The copy gets the VM's disks as they are now (its current state, no snapshots), its settings, a new SMBIOS UUID, new MAC "
                                "addresses and an empty TPM. The VM must be powered off."));
    gtk_grid_attach(GTK_GRID(g), linked, 0, 2, 1, 1);
    gtk_grid_attach(GTK_GRID(g), snap, 1, 2, 1, 1);
    gm_grid(g, 3, NULL, gm_note("A linked clone copies no disks: they build on that snapshot, which this VM then keeps while the clone exists."));
    gtk_container_add(GTK_CONTAINER(content(d)), g);
    g_object_set_data(G_OBJECT(d), "name", name);
    g_object_set_data(G_OBJECT(d), "linked", linked);
    gtk_widget_show_all(d);
    while (gm_dlg_run(d, "clone") == GTK_RESPONSE_OK) {
        char new[MGR_NAME], dst[MGR_PATH], tmp[MGR_PATH], tn[MGR_NAME + 16];
        const char *a[12];
        int k = 0;
        snprintf(new, sizeof new, "%.99s", gm_get(name));
        if (!mgr_name_ok(new, why, sizeof why)) { gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "\"%s\": %s", new, why); continue; }
        snprintf(tn, sizeof tn, ".%s.clone", new);
        if (!mgr_join(gm_env.library, new, dst, sizeof dst) || !mgr_join(gm_env.library, tn, tmp, sizeof tmp)) { gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "The path is too long."); continue; }
        int had = g_file_test(tmp, G_FILE_TEST_EXISTS);   /* not this run's: left alone */
        a[k++] = "clone"; a[k++] = v->dir; a[k++] = new;
        const char *id = gm_on(linked) ? gtk_combo_box_get_active_id(GTK_COMBO_BOX(snap)) : NULL;
        if (id) { a[k++] = "--linked"; a[k++] = sn->s[atoi(id)].name; }
        gm_libargs(a, &k);
        a[k] = NULL;
        char *out = NULL;
        int code = gm_job_run_dialog(GTK_WINDOW(d), "Clone a VM", "Checking the disks and the free space...", a, "Stop the copy? What was copied so far is deleted.", &out);
        if (code == GM_JOB_CANCELLED && !had) gm_rm_plain(tmp, 1);
        if (code == 0) {
            gm_refresh(dst);
            gm_status("Cloned.");
            char *tp = strstr(out, "the TPM's state is not copied");
            if (tp) gm_say(GTK_WINDOW(d), GTK_MESSAGE_INFO, "Cloned. Note: %s", tp);
        } else if (code != GM_JOB_CANCELLED) gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "The VM was not cloned.\n\n%s", out && out[0] ? out : "vslop clone failed.");
        g_free(out);
        if (code == 0) break;
    }
    gtk_widget_destroy(d);
    g_free(sn);
    g_free(v);
}

/* ------------------------------------------------------------ Import, Export */
static const char *pick_file(const char *title, int save, const char *name, const char *fname, const char *p1, const char *p2)
{
    static char path[MGR_PATH];
    if (gm_selftest) return gm_test_file(save ? "export" : "import");
    GtkWidget *d = gtk_file_chooser_dialog_new(title, mainw(), save ? GTK_FILE_CHOOSER_ACTION_SAVE : GTK_FILE_CHOOSER_ACTION_OPEN, "_Cancel",
                                               GTK_RESPONSE_CANCEL, save ? "_Save" : "_Open", GTK_RESPONSE_ACCEPT, NULL);
    GtkFileFilter *f = gtk_file_filter_new();
    const char *r = NULL;
    gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_ACCEPT);
    gtk_file_filter_set_name(f, fname);
    gtk_file_filter_add_pattern(f, p1);
    if (p2) gtk_file_filter_add_pattern(f, p2);
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(d), f);
    if (save) gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(d), name);
    if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_ACCEPT) {
        char *s = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(d));
        if (s && strlen(s) < sizeof path && g_utf8_validate(s, -1, NULL)) { snprintf(path, sizeof path, "%s", s); r = path; }
        g_free(s);
    }
    gtk_widget_destroy(d);
    return r;
}
/* import FILE's arguments: the firmware the manager would choose, as
 * --library keeps vslop from reading the manager's settings */
static void import_args(const char **a, const char *file, const char *name, int dry, int no_sb, char *fw, char *tpl)
{
    int k = 0;
    a[k++] = "import"; a[k++] = file;
    if (name) { a[k++] = "--name"; a[k++] = name; }
    if (dry) a[k++] = "--dry-run";
    if (no_sb) a[k++] = "--no-secure-boot";
    gm_fw_default(fw, MGR_PATH);
    if (fw[0] && !gm_fw_vars_for(fw, 1, tpl, MGR_PATH)) {   /* vslop's own pair: it finds that itself */
        a[k++] = "--firmware"; a[k++] = fw;
        if (gm_fw_vars_for(fw, 0, tpl, MGR_PATH)) { a[k++] = "--vars-template"; a[k++] = tpl; }
    }
    gm_libargs(a, &k);
    a[k] = NULL;
}
void gm_do_import(void)
{
    char file[MGR_PATH], fw[MGR_PATH], tpl[MGR_PATH], name[MGR_NAME] = "", why[300];
    const char *a[20], *p;
    char *out = NULL;
    int no_sb = 0;
    if (!gm_env.vslop_ok) { gm_say(mainw(), GTK_MESSAGE_ERROR, "%s", gm_env.vslop_why); return; }
    p = pick_file("Import an appliance (VirtualBox, VMware...)", 0, NULL, "Appliances (*.ova, *.ovf)", "*.ova", "*.ovf");
    if (!p) return;
    snprintf(file, sizeof file, "%s", p);
    for (;;) {
        import_args(a, file, NULL, 1, no_sb, fw, tpl);
        int code = gm_job_run_dialog(mainw(), "Import an appliance", "Reading the appliance...", a, NULL, &out);
        if (code == GM_JOB_CANCELLED) { g_free(out); return; }
        if (code == 0) break;
        if (!no_sb && out && strstr(out, "--no-secure-boot")) {
            int yes = gm_ask(mainw(), "Import", "%s\n\nImport it without Secure Boot?", out);
            g_free(out);
            out = NULL;
            if (!yes) return;
            no_sb = 1;
            continue;
        }
        gm_say(mainw(), GTK_MESSAGE_WARNING, "The appliance cannot be imported.\n\n%s", out && out[0] ? out : "vslop import failed.");
        g_free(out);
        return;
    }
    /* Would import "NAME" into DIR: */
    const char *q = strstr(out, "Would import \""), *e = q ? strstr(q + 14, "\" into ") : NULL;
    if (e && (size_t)(e - q - 14) < sizeof name) snprintf(name, sizeof name, "%.*s", (int)(e - q - 14), q + 14);
    GtkWidget *d = gm_dialog(mainw(), "Import an appliance", "Import"), *view, *g = grid_new(), *ne = gm_entry(name, 0);
    gtk_container_add(GTK_CONTAINER(content(d)), gm_note("What the appliance holds, and the VM it becomes (the disks are converted into VDI files in the VM's folder):"));
    gtk_container_add(GTK_CONTAINER(content(d)), gm_text_view(&view, 1));
    put_text(view, out);
    g_free(out);
    gm_grid(g, 0, "_Name of the new VM:", ne);
    gtk_container_add(GTK_CONTAINER(content(d)), g);
    gtk_window_set_default_size(GTK_WINDOW(d), 720, 440);
    g_object_set_data(G_OBJECT(d), "name", ne);
    gtk_widget_show_all(d);
    while (gm_dlg_run(d, "import") == GTK_RESPONSE_OK) {
        char dst[MGR_PATH], tmp[MGR_PATH], tn[MGR_NAME + 16];
        snprintf(name, sizeof name, "%.99s", gm_get(ne));
        if (!mgr_name_ok(name, why, sizeof why)) { gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "\"%s\": %s", name, why); continue; }
        snprintf(tn, sizeof tn, ".%s.import", name);
        if (!mgr_join(gm_env.library, name, dst, sizeof dst) || !mgr_join(gm_env.library, tn, tmp, sizeof tmp)) { gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "The path is too long."); continue; }
        int had = g_file_test(tmp, G_FILE_TEST_EXISTS);
        import_args(a, file, name, 0, no_sb, fw, tpl);
        out = NULL;
        int code = gm_job_run_dialog(GTK_WINDOW(d), "Import an appliance", "Importing...", a, "Stop the import? What was made so far is deleted.", &out);
        if (code == GM_JOB_CANCELLED && !had) gm_rm_plain(tmp, 1);
        if (code == 0) { gm_refresh(dst); gm_status("Imported."); }
        else if (code != GM_JOB_CANCELLED) gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "The appliance was not imported.\n\n%s", out && out[0] ? out : "vslop import failed.");
        g_free(out);
        if (code == 0) break;
    }
    gtk_widget_destroy(d);
}
void gm_do_export(const GmVm *v)
{
    char dir[MGR_PATH], file[MGR_PATH], part[MGR_PATH], nm[MGR_NAME * 3];
    const char *p;
    char *out = NULL;
    if (!gm_env.vslop_ok) { gm_say(mainw(), GTK_MESSAGE_ERROR, "%s", gm_env.vslop_why); return; }
    snprintf(dir, sizeof dir, "%s", v->dir);
    snprintf(nm, sizeof nm, "%.250s.ova", v->folder);
    p = pick_file("Export as an appliance", 1, nm, "Appliances (*.ova)", "*.ova", NULL);
    if (!p) return;
    size_t l = strlen(p);
    if (snprintf(file, sizeof file, "%s%s", p, l > 4 && !g_ascii_strcasecmp(p + l - 4, ".ova") ? "" : ".ova") >= (int)sizeof file) return;
    const char *dry[] = { "export", dir, file, "--dry-run", "--library", gm_env.library, NULL };
    int code = gm_job_run_dialog(mainw(), "Export as an appliance", "Reading the VM...", dry, NULL, &out);
    if (code != 0) {
        if (code != GM_JOB_CANCELLED) gm_say(mainw(), GTK_MESSAGE_WARNING, "The VM cannot be exported.\n\n%s", out && out[0] ? out : "vslop export failed.");
        g_free(out);
        return;
    }
    GtkWidget *d = gm_dialog(mainw(), "Export as an appliance", "Export"), *view;
    gtk_container_add(GTK_CONTAINER(content(d)), gm_note("What the appliance (OVA: OVF 1.0, streamOptimized VMDK disks) will hold, what does not travel, and the "
                                                         "commands that convert the VM's own disks by hand:"));
    gtk_container_add(GTK_CONTAINER(content(d)), gm_text_view(&view, 1));
    put_text(view, out);
    g_free(out);
    gtk_window_set_default_size(GTK_WINDOW(d), 760, 460);
    gtk_widget_show_all(d);
    if (gm_dlg_run(d, "export") == GTK_RESPONSE_OK) {
        /* asked here, on the name with its .ova: the file window did not ask */
        int there = g_file_test(file, G_FILE_TEST_EXISTS);
        if (!there || gm_ask(GTK_WINDOW(d), "Replace", "%s exists already. Replace it?", file)) {
            const char *run[] = { "export", dir, file, "--library", gm_env.library, there ? "--force" : NULL, NULL };
            out = NULL;
            code = gm_job_run_dialog(GTK_WINDOW(d), "Export as an appliance", "Exporting...", run, "Stop the export? The appliance is not written.", &out);
            if (code == GM_JOB_CANCELLED) {   /* ".NAME.ova.part" beside the appliance (disk/ova_export.c) */
                struct stat st;
                const char *b = strrchr(file, '/') + 1;
                if (snprintf(part, sizeof part, "%.*s.%s.part", (int)(b - file), file, b) < (int)sizeof part && lstat(part, &st) == 0 && S_ISREG(st.st_mode)) unlink(part);
            } else if (code == 0) gm_status("Exported to %s", file);
            else gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "The VM was not exported.\n\n%s", out && out[0] ? out : "vslop export failed.");
            g_free(out);
        }
    }
    gtk_widget_destroy(d);
}
