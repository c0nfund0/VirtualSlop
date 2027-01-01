/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_gtk_test.c - vslop-manager --library LIB --selftest DIR
 * (tests/test_manager_gtk.sh): opens the real windows, fills them in,
 * answers their questions and checks the files; a picture of each window
 * goes to DIR as PNG. It uses the library it is given (an empty one, in the
 * test's folder) and starts nothing on the desktop.
 * A VM folder "Boot Demo" in the library is started on KVM as well.
 */
#include "manager_gtk.h"
#include <sys/stat.h>
#include <unistd.h>

static const char *g_dir, *g_iso;
static int g_fails, g_checks;
static int (*g_fill)(GtkWidget *d, const char *name);    /* the step's hand on a window: its answer */
static const char *g_want_ask;                            /* text the next message must have */
static int g_ask_yes, g_shots;
static char g_file[2][MGR_PATH], g_opened[MGR_PATH];

static void ck(int ok, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void ck(int ok, const char *fmt, ...)
{
    va_list ap;
    g_checks++;
    if (ok) return;
    g_fails++;
    va_start(ap, fmt);
    printf("FAIL: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    fflush(stdout);
}
static gboolean wake(gpointer u) { *(int *)u = 1; return FALSE; }
static void pump(int ms)
{
    int t = 0;
    g_timeout_add((guint)ms, wake, &t);
    while (!t) gtk_main_iteration();
}
/* what the X server shows of the window (nothing else is on this display) */
static void shot(GtkWidget *w, const char *name)
{
    char p[MGR_PATH];
    GdkWindow *g = gtk_widget_get_window(w);
    if (!g || gtk_widget_get_allocated_width(w) < 2) return;
    gdk_window_raise(g);
    pump(120);
    /* not gdk_pixbuf_get_from_window(): it marks the window's surface dirty
     * without a flush, and cairo aborts when GDK has a change-notify mark on
     * it (any icon drawn since the last flush leaves one) */
    int sc = gdk_window_get_scale_factor(g);
    cairo_surface_t *b = cairo_image_surface_create(CAIRO_FORMAT_RGB24, gdk_window_get_width(g) * sc, gdk_window_get_height(g) * sc);
    cairo_surface_set_device_scale(b, sc, sc);
    cairo_t *cr = cairo_create(b);
    gdk_cairo_set_source_window(cr, g, 0, 0);
    cairo_paint(cr);
    cairo_destroy(cr);
    snprintf(p, sizeof p, "%s/%02d-%s.png", g_dir, ++g_shots, name);
    ck(cairo_surface_write_to_png(b, p) == CAIRO_STATUS_SUCCESS, "%s not written", p);
    cairo_surface_destroy(b);
}
int gm_test_dialog(GtkWidget *d, const char *name)
{
    gtk_widget_show(d);
    pump(250);
    shot(d, name);
    int r = g_fill ? g_fill(d, name) : GTK_RESPONSE_CANCEL;
    pump(50);
    return r;
}
int gm_test_ask(const char *text)
{
    if (g_want_ask) { ck(strstr(text, g_want_ask) != NULL, "a message says \"%s\", not \"%s\"", text, g_want_ask); g_want_ask = NULL; return g_ask_yes; }
    ck(0, "unexpected message: %s", text);
    return 0;
}
const char *gm_test_file(const char *what) { const char *f = g_file[!strcmp(what, "export")]; return f[0] ? f : NULL; }
void gm_test_open(const char *path) { snprintf(g_opened, sizeof g_opened, "%s", path); }
static void expect(const char *t, int yes) { g_want_ask = t; g_ask_yes = yes; }
static void asked(const char *what) { ck(!g_want_ask, "%s: no message \"%s\"", what, g_want_ask ? g_want_ask : ""); g_want_ask = NULL; }

#define D(d, n) GTK_WIDGET(g_object_get_data(G_OBJECT(d), n))
static void set(GtkWidget *d, const char *n, const char *t) { gtk_entry_set_text(GTK_ENTRY(D(d, n)), t); }
static void tick(GtkWidget *d, const char *n, int on) { gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(D(d, n)), on); }
static void spin(GtkWidget *d, const char *n, double v) { gtk_spin_button_set_value(GTK_SPIN_BUTTON(D(d, n)), v); }
static void pick(GtkWidget *d, const char *n, int i) { gtk_combo_box_set_active(GTK_COMBO_BOX(D(d, n)), i); }

static char *libp(const char *a, const char *b)
{
    static char p[4][MGR_PATH];
    static int k;
    k = (k + 1) % 4;
    if (snprintf(p[k], sizeof p[k], "%s/%s%s%s", gm_env.library, a, b ? "/" : "", b ? b : "") >= (int)sizeof p[k]) p[k][0] = 0;
    return p[k];
}
static int there(const char *p) { return access(p, F_OK) == 0; }
/* the library read again until the wanted VM is selected and in that state (-1: any) */
static const GmVm *sel(const char *name, int running, int secs)
{
    for (int i = 0; i < secs * 5; i++) {
        gm_refresh(libp(name, NULL));
        pump(200);
        const GmVm *v = gm_selected();
        if (v && !strcmp(v->folder, name) && (running < 0 || v->running == running)) return v;
    }
    ck(0, "%s: not in the list%s", name, running < 0 ? "" : running ? " as running" : " as stopped");
    return NULL;
}
static void idle_jobs(int secs) { for (int i = 0; i < secs * 10 && gm_jobs_running(); i++) pump(100); }

/* ------------------------------------------------------------ steps */
static int g_try;
static int fill_new(GtkWidget *d, const char *name)
{
    if (strcmp(name, "new")) return GTK_RESPONSE_CANCEL;
    switch (g_try++) {
    case 0: set(d, "name", "a/b"); expect("A name cannot contain", 0); return GTK_RESPONSE_OK;   /* refused */
    case 1:
        asked("New VM, a bad name");
        set(d, "name", "Test VM");
        pick(d, "os", MGR_OS_OTHER);
        spin(d, "ram", 256); spin(d, "cpus", 2); spin(d, "gb", 1);
        tick(d, "dnew", 1);
        pick(d, "fmt", 1);
        return GTK_RESPONSE_OK;
    }
    return GTK_RESPONSE_CANCEL;
}
static int fill_new_linux(GtkWidget *d, const char *name)
{
    if (strcmp(name, "new") || g_try++) return GTK_RESPONSE_CANCEL;
    set(d, "name", "\xC3\x84lpine &amp; co");
    pick(d, "os", MGR_OS_LINUX);
    shot(d, "new-linux");
    tick(d, "dnone", 1);
    if (g_iso) { set(d, "iso", g_iso); spin(d, "ram", 512); spin(d, "cpus", 1); }
    return GTK_RESPONSE_OK;
}
static void t_new(void)
{
    g_try = 0; g_fill = fill_new;
    gm_act("New");
    ck(g_try == 2, "New VM: the window came %d times", g_try);
    ck(there(libp("Test VM", "vm.cfg")) && there(libp("Test VM", "disk.vdi")), "New VM: no vm.cfg or disk.vdi");
    const GmVm *v = sel("Test VM", 0, 5);
    if (v) ck(v->ok && v->vm.ram_mb == 256 && v->vm.cpus == 2 && !strcmp(v->vm.hda, "disk.vdi") && !strcmp(v->vm.name, "Test VM"), "New VM: vm.cfg differs (%s)", v->err);
    char fw[MGR_PATH];
    gm_fw_default(fw, sizeof fw);
    g_try = 0; g_fill = fill_new_linux;
    if (!fw[0]) expect("needs UEFI firmware", 1);
    gm_act("New");
    asked("New VM without firmware");
    v = sel("\xC3\x84lpine &amp; co", 0, 5);
    if (v) ck(v->ok && !!v->vm.bios[0] == !!fw[0] && !v->vm.hda[0], "New Linux VM: vm.cfg differs");
}
static int fill_open(GtkWidget *d, const char *name) { (void)d; (void)name; pump(1200); shot(d, name); g_try++; return GTK_RESPONSE_CANCEL; }
static void t_views(void)
{
    sel("Test VM", 0, 5);
    shot(gm_main, "main");
    g_opened[0] = 0;
    gm_act("Folder");
    ck(!strcmp(g_opened, libp("Test VM", NULL)), "Folder opens \"%s\"", g_opened);
    g_fill = fill_open;
    g_try = 0;
    gm_act("Log"); gm_act("Preferences");
    gm_do_cmdline(gm_selected());
    ck(g_try == 3, "Log, Preferences, Command line: %d windows", g_try);
}
/* Settings: every page, a disk made, a card and a folder added, wrong values refused */
static void click(GtkWidget *d, const char *n) { gtk_button_clicked(GTK_BUTTON(D(d, n))); pump(100); }
static void set_pg(GtkWidget *d, int i)
{
    GtkListBox *l = GTK_LIST_BOX(D(d, "list"));
    gtk_list_box_select_row(l, gtk_list_box_get_row_at_index(l, i));
    pump(100);
}
static int fill_set(GtkWidget *d, const char *name)
{
    char t[40];
    if (!strcmp(name, "set-disk")) { spin(d, "gb", 1); return GTK_RESPONSE_OK; }
    if (!strcmp(name, "set-nic")) {
        if (g_try == 0) { g_try++; pick(d, "mode", 1); set(d, "sink", "nonsense"); expect("sinkhole address", 0); return GTK_RESPONSE_OK; }
        asked("Settings, a bad sinkhole");
        set(d, "sink", "192.0.2.1");
        pick(d, "model", 1);
        return GTK_RESPONSE_OK;
    }
    if (!strcmp(name, "set-share")) { set(d, "dir", gm_env.library); return GTK_RESPONSE_OK; }
    if (!strcmp(name, "disk-size")) { spin(d, "gb", 3); return GTK_RESPONSE_OK; }
    if (strcmp(name, "settings")) return GTK_RESPONSE_CANCEL;
    if (g_try == 0) {
        for (int i = 0; i < 9; i++) {
            set_pg(d, i);
            snprintf(t, sizeof t, "settings-%d", i);
            shot(d, t);
        }
        click(d, "dnew");
        click(d, "nadd");
        click(d, "sadd");
        set_pg(d, 3);
        shot(d, "settings-storage-new");
        expect("disk", 1);   /* what vslop -resize says */
        GtkTreePath *p = gtk_tree_path_new_from_string("1");
        gtk_tree_view_set_cursor(GTK_TREE_VIEW(D(d, "disks")), p, NULL, FALSE);
        gtk_tree_path_free(p);
        click(d, "dsize");
        asked("Settings, Size");
        g_try = 10;
        set(d, "boot", "xyz");
        expect("Boot order", 0);
        return GTK_RESPONSE_OK;
    }
    if (g_try == 10) {
        asked("Settings, a bad boot order");
        g_try++;
        set(d, "boot", "c"); set(d, "limit", "101");
        expect("CPU limit", 0);
        return GTK_RESPONSE_OK;
    }
    if (g_try == 11) {
        asked("Settings, a bad CPU limit");
        g_try++;
        set(d, "limit", "050"); tick(d, "vnc", 1); tick(d, "vncall", 1);
        expect("only with a password", 0);
        return GTK_RESPONSE_OK;
    }
    if (g_try == 12) {
        asked("Settings, VNC for all without a password");
        g_try++;
        tick(d, "vncall", 0); tick(d, "ctl", 1); tick(d, "audio", 1);
        set(d, "note", "a <i>note</i> & more"); set(d, "group", "Lab"); set(d, "tags", "old, test");
        spin(d, "ram", 384); set(d, "memmax", "1024");
        return GTK_RESPONSE_OK;
    }
    ck(0, "Settings: the window came again");
    return GTK_RESPONSE_CANCEL;
}
static int fill_ok(GtkWidget *d, const char *name) { (void)d; (void)name; return GTK_RESPONSE_OK; }
static void t_settings(void)
{
    const char *o;
    sel("Test VM", 0, 5);
    g_fill = fill_set; g_try = 0;
    gm_act("Settings");
    const GmVm *v = sel("Test VM", 0, 5);
    if (!v) return;
    const MgrVm *m = &v->vm;
    ck(v->ok && m->ram_mb == 384 && !strcmp(m->boot, "c") && !strcmp(m->desc, "a <i>note</i> & more") && !strcmp(m->lbl.group, "Lab") && m->lbl.ntag == 2,
       "Settings: General and System not saved (%s)", v->err);
    ck((o = mgr_other_get(m, "cpu-limit")) && !strcmp(o, "50") && (o = mgr_other_get(m, "mem-max")) && !strcmp(o, "1024"), "Settings: CPU limit or memory maximum not saved");
    ck(m->ndisk == 1 && !strcmp(m->disk[0].file, "disk2.img") && there(libp("Test VM", "disk2.img")), "Settings: the new disk is missing");
    struct stat st;
    ck(stat(libp("Test VM", "disk2.img"), &st) == 0 && st.st_size == 3ll << 30, "Settings: Size... did not make disk2.img 3 GB");
    ck(strstr(m->net, "model=e1000e") && strstr(m->net, "restrict=internet") && strstr(m->net, "dns=sinkhole:192.0.2.1"), "Settings: the card is \"%s\"", m->net);
    ck(m->nshare == 1 && !strncmp(m->share[0], "lib", 3), "Settings: the shared folder is \"%s\"", m->nshare ? m->share[0] : "");
    ck(m->control_port == 5555 && strlen(m->control_token) == 32 && m->vnc[0], "Settings: Remote display not saved");
    if (sel("Boot Demo", 0, 5)) {   /* OK without a change loses no line */
        char *b = NULL;
        g_fill = fill_ok;
        gm_act("Settings");
        g_file_get_contents(libp("Boot Demo", "vm.cfg"), &b, NULL, NULL);
        ck(b && strstr(b, "rtc = local") && strstr(b, "fda = bootdemo.img") && strstr(b, "hda = disk.img") && strstr(b, "boot = a"), "Settings: OK lost a line:\n%s", b ? b : "");
        g_free(b);
    }
    shot(gm_main, "main-groups");
}
static int fill_live(GtkWidget *d, const char *name)
{
    pump(1500);
    if (strcmp(name, "live-cpus")) { shot(d, "live-memory-read"); return GTK_RESPONSE_CANCEL; }
    gtk_range_set_value(GTK_RANGE(D(d, "scale1")), 39);
    pump(200);
    shot(d, "live-cpus-new");
    ck(gtk_widget_get_sensitive(D(d, "apply")), "CPUs: Apply is off");
    gtk_button_clicked(GTK_BUTTON(D(d, "apply")));
    pump(2500);
    const char *st = gtk_label_get_text(GTK_LABEL(D(d, "status")));
    ck(!strcmp(st, "Done."), "CPUs: the status is \"%s\"", st);
    shot(d, "live-cpus-done");
    return GTK_RESPONSE_CANCEL;
}
static int fill_del_list(GtkWidget *d, const char *name);
static int fill_del_all(GtkWidget *d, const char *name);
static void ctl_step(const char *what, const char *name, int running, int secs);
/* Clone (whole and linked), Export, Import of what was exported */
static int fill_copy(GtkWidget *d, const char *name)
{
    if (!strcmp(name, "clone")) {
        if (g_try++ > 1) return GTK_RESPONSE_CANCEL;
        set(d, "name", g_try == 1 ? "Whole copy" : "Linked copy");
        tick(d, "linked", g_try == 2);
        return GTK_RESPONSE_OK;
    }
    if (!strcmp(name, "import")) set(d, "name", "Imported VM");
    return GTK_RESPONSE_OK;
}
static void t_copy(void)
{
    static char uuid[2][64];
    const char *o;
    g_fill = fill_copy; g_try = 0;
    for (int i = 0; i < 2; i++) {
        if (!sel("Test VM", 0, 5)) return;
        gm_do_clone(gm_selected());
        const char *n = i ? "Linked copy" : "Whole copy";
        const GmVm *v = sel(n, 0, 5);
        if (v) { o = mgr_other_get(&v->vm, "uuid"); snprintf(uuid[i], sizeof uuid[i], "%s", o ? o : ""); }
        ck(v && v->ok && v->vm.ram_mb == 384 && there(libp(n, "vm.cfg")), "Clone: %s is not as Test VM", n);
    }
    ck(strcmp(uuid[0], uuid[1]) || !uuid[0][0], "Clone: two copies have the UUID %s", uuid[0]);
    sel("Test VM", 0, 5);
    g_fill = fill_del_list;
    expect("linked clone", 0);
    gm_act("Delete");
    pump(500);
    asked("Delete of a VM with a linked clone");
    ck(there(libp("Test VM", "vm.cfg")), "Delete: a VM with a linked clone is gone");
    if (!sel("Whole copy", 0, 5)) return;
    snprintf(g_file[1], MGR_PATH, "%s/out.ova", g_dir);
    snprintf(g_file[0], MGR_PATH, "%s", g_file[1]);
    g_fill = fill_copy;
    if (there(g_file[1])) expect("exists already", 1);
    gm_do_export(gm_selected());
    g_want_ask = NULL;
    ck(there(g_file[1]), "Export: no out.ova");
    gm_act("Import");
    const GmVm *v = sel("Imported VM", 0, 5);
    ck(v && v->ok && v->vm.ram_mb == 384 && v->vm.hda[0], "Import: the VM differs");
    g_fill = fill_del_all;
    expect("outside the VM's folder", 1);   /* the disks it builds on stay, and are named */
    if (sel("Linked copy", 0, 5)) { gm_act("Delete"); pump(600); }
    asked("Delete of a linked clone");
    ck(!there(libp("Linked copy", NULL)), "Delete: the linked clone is still there");
}
/* --iso FILE (by hand): a Linux live CD starts, is seen, and shuts down on the power button */
static void t_iso(void)
{
    const char *n = "\xC3\x84lpine &amp; co";
    if (!g_iso || !sel(n, 0, 5)) return;
    ctl_step("Start", n, 1, 30);
    pump(75000);
    gm_act("Screenshot"); pump(3000);
    if (sel(n, 1, 5)) shot(gm_main, "main-linux");
    ctl_step("Shut down", n, 0, 90);
}
static int fill_del_list(GtkWidget *d, const char *name) { (void)d; return strcmp(name, "delete") ? GTK_RESPONSE_CANCEL : GTK_RESPONSE_OK; }
static int fill_del_all(GtkWidget *d, const char *name) { tick(d, "all", 1); shot(d, "delete-files"); return fill_del_list(d, name); }
static void t_delete(void)
{
    g_file_set_contents_full(libp("Test VM", "mine.txt"), "", 0, G_FILE_SET_CONTENTS_NONE, 0600, NULL);   /* the owner's own file stays */
    sel("Test VM", 0, 5);
    g_fill = fill_del_all;
    expect("not made by the manager", 1);
    gm_act("Delete");
    pump(600);
    asked("Delete, a folder that stays");
    ck(!there(libp("Test VM", "disk.vdi")) && !there(libp("Test VM", "vm.cfg")), "Delete with its files: files are left");
    ck(there(libp("Test VM", "mine.txt")), "Delete: a file the manager did not make is gone");
}
static void ctl_step(const char *what, const char *name, int running, int secs)
{
    gm_act(what);
    pump(300);
    idle_jobs(secs);
    sel(name, running, secs);
}
static int fill_snap(GtkWidget *d, const char *name)
{
    if (!strcmp(name, "take")) { set(d, "name", g_try++ ? "Second" : "First"); return GTK_RESPONSE_OK; }
    if (!strcmp(name, "restore")) { tick(d, "drop", 1); return GTK_RESPONSE_OK; }
    int *busy = (int *)g_object_get_data(G_OBJECT(d), "busy");
#define WAIT() do { pump(200); for (int i = 0; i < 600 && *busy; i++) pump(100); pump(200); } while (0)
    GtkTreeView *t = GTK_TREE_VIEW(D(d, "tree"));
    GtkTreePath *p = gtk_tree_path_new_first();
    for (int i = 0; i < 2; i++) { gtk_button_clicked(GTK_BUTTON(D(d, "take"))); WAIT(); }
    gtk_tree_view_set_cursor(t, p, NULL, FALSE);
    pump(200);
    shot(d, "snapshots-tree");
    ck(gtk_widget_get_sensitive(D(d, "restore")), "Snapshots: Restore is off");
    gtk_button_clicked(GTK_BUTTON(D(d, "restore")));
    WAIT();
    if (gtk_widget_get_sensitive(D(d, "delete")) || !gm_selected()->running) {
        GtkTreePath *q = gtk_tree_path_new_from_string("0:0");
        gtk_tree_view_set_cursor(t, q, NULL, FALSE);
        gtk_tree_path_free(q);
        pump(100);
        expect("Delete the snapshot \"Second\"", 1);
        gtk_button_clicked(GTK_BUTTON(D(d, "delete")));
        asked("Snapshots, Delete");
        WAIT();
    }
    gtk_tree_path_free(p);
    shot(d, "snapshots-after");
    return GTK_RESPONSE_CANCEL;
}
static void t_snap(const char *name, int want)
{
    GmSnaps *l = g_new0(GmSnaps, 1);
    sel(name, -1, 5);
    g_fill = fill_snap; g_try = 0;
    gm_act("Snapshots");
    gm_snaps_load(libp(name, NULL), l);
    ck(l->n == want && !strcmp(l->s[0].name, "First") && l->current == l->s[0].id, "%s: %d snapshots after take, take, restore, delete", name, l->n);
    g_free(l);
}
static void t_run(void)
{
    const char *n = "Boot Demo";
    char why[600];
    if (!there(libp(n, "vm.cfg"))) return;
    if (!gm_kvm_check(why, sizeof why)) { printf("note: no VM started: %s\n", why); return; }
    sel(n, 0, 5);
    ctl_step("Start headless", n, 1, 20);
    pump(1500);
    sel(n, 1, 5);
    shot(gm_main, "main-running");
    gm_act("Pause"); pump(1000);
    const GmVm *v = sel(n, 1, 5);
    ck(v && v->paused == 1, "Pause: not shown as paused");
    gm_act("Pause"); pump(1000);
    v = sel(n, 1, 5);
    ck(v && v->paused == 0, "Resume: still paused");
    expect("reset button", 1);
    gm_act("Reset"); asked("Reset"); pump(1000);
    gm_act("Screenshot"); pump(2000);
    g_opened[0] = 0;
    gm_act("Captures");
    ck(!strcmp(g_opened, libp(n, "screenshots")), "Captures opens \"%s\"", g_opened);
    g_fill = fill_open;
    gm_act("Log");
    g_fill = fill_live;
    if (sel(n, 1, 5)) gm_do_live(gm_selected(), 0);
    if (sel(n, 1, 5)) gm_do_live(gm_selected(), 1);
    v = sel(n, 1, 5);
    const char *o = v ? mgr_other_get(&v->vm, "cpu-limit") : NULL;
    ck(o && !strcmp(o, "40"), "CPUs: cpu-limit in vm.cfg is %s", o ? o : "missing");
    t_snap(n, 2);
    sel(n, 1, 5);
    ctl_step("Save state", n, 0, 40);
    v = gm_selected();
    ck(v && v->saved, "Save state: no saved state shown");
    ctl_step("Start", n, 1, 20);   /* with its window, which resumes the saved state */
    pump(1500);
    ck(gm_vm_running(libp(n, NULL)), "Start: the VM with a window ended");
    expect("pulling the plug", 1);
    ctl_step("Stop", n, 0, 20);
    asked("Stop");
}
int gm_test_main(const char *dir, const char *iso)
{
    g_dir = dir; g_iso = iso;
    g_object_set(gtk_settings_get_default(), "gtk-enable-animations", FALSE, NULL);
    gm_env_probe();
    ck(gm_env.vslop_ok, "vslop: %s", gm_env.vslop_why);
    gm_refresh(NULL);
    pump(600);
    shot(gm_main, "main-first");
    t_new();
    t_views();
    t_settings();
    if (gm_env.vslop_ok) t_snap("Test VM", 1);
    t_copy();
    t_run();
    t_iso();
    t_delete();
    printf("%s: vslop-manager --selftest: %d checks, %d failed, %d pictures\n", g_fails ? "FAIL" : "PASS", g_checks, g_fails, g_shots);
    return g_fails ? 1 : 0;
}
