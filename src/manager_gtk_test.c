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
    GdkPixbuf *b = gdk_pixbuf_get_from_window(g, 0, 0, gdk_window_get_width(g), gdk_window_get_height(g));
    snprintf(p, sizeof p, "%s/%02d-%s.png", g_dir, ++g_shots, name);
    ck(b && gdk_pixbuf_save(b, p, "png", NULL, NULL), "%s not written", p);
    if (b) g_object_unref(b);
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
    if (g_iso) set(d, "iso", g_iso);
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
static int fill_del_list(GtkWidget *d, const char *name) { (void)d; return strcmp(name, "delete") ? GTK_RESPONSE_CANCEL : GTK_RESPONSE_OK; }
static int fill_del_all(GtkWidget *d, const char *name) { tick(d, "all", 1); shot(d, "delete-files"); return fill_del_list(d, name); }
static void t_delete(void)
{
    FILE *f = fopen(libp("Test VM", "mine.txt"), "w");   /* the owner's own file stays */
    if (f) fclose(f);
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
    if (gm_env.vslop_ok) t_snap("Test VM", 1);
    t_run();
    t_delete();
    printf("%s: vslop-manager --selftest: %d checks, %d failed, %d pictures\n", g_fails ? "FAIL" : "PASS", g_checks, g_fails, g_shots);
    return g_fails ? 1 : 0;
}
