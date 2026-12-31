/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_gtk_set.c - the Linux manager's Settings (see manager_gtk.h): the
 * Windows dialog's pages (src/manager.rc, manager_win.c settings_proc())
 * for what vslop does on Linux, with the same checks (manager_core.h).
 *
 * Every line of vm.cfg this window has no control for stays as it is: the
 * VM's MgrVm is read, changed and written whole. A choice this manager does
 * not know (a newer vslop's, or a Windows-only one) is shown as it is and
 * kept until another is picked.
 */
#define _GNU_SOURCE   /* getrandom */
#include "manager_gtk.h"
#include "manager_cpu.h"
#include "manager_mem.h"
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "ui_vmwin.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#include <ctype.h>
#include <glib/gstdio.h>
#include <sys/random.h>
#include <sys/stat.h>

#define SNAP_DISKS 9   /* disk/disk_snap.h DSNAP_MAX_DISKS */

enum { PG_GENERAL, PG_SYSTEM, PG_DISPLAY, PG_STORAGE, PG_NETWORK, PG_SHARE, PG_SOUND, PG_SECURITY, PG_REMOTE, PG_N };
static const struct { const char *name; int icon; } pages[PG_N] = {
    { "General", IC_CAT_GENERAL }, { "System", IC_CAT_SYSTEM }, { "Display", IC_CAT_DISPLAY }, { "Storage", IC_CAT_STORAGE },
    { "Network", IC_CAT_NETWORK }, { "Shared folders", IC_CAT_SHARE }, { "Sound", IC_CAT_SOUND }, { "Security", IC_CAT_SECURITY },
    { "Remote display", IC_CAT_REMOTE } };

/* choices: the first is vslop's default, which writes no line */
static const char *const close_val[] = { "ask", "shutdown", "poweroff" };
static const char *const close_lab[] = { "Ask (default)", "Shut down the guest (power button)", "Turn the VM off at once" };
static const char *const crash_val[] = { "", "stop", "exit" };
static const char *const crash_lab[] = { "Default", "Stop: keep it for inspection", "Exit vslop" };
#define HDBUS_N 5
static const char *const hdbus_val[HDBUS_N] = { "", "ide", "ahci", "virtio", "nvme" };
static const char *const hdbus_lab[HDBUS_N] = { "Default (SATA with UEFI, else IDE)", "IDE", "SATA (AHCI)", "virtio-blk (fastest; Windows: viostor first)",
                                                "NVMe (Windows 10/11 and Linux have the driver)" };
static const char *const dbg_names[] = { "stat", "net", "keys", "intr", "ahci", "xhci", "exits", "vpcount", "gpuflush", "boot" };
#define DBG_N ((int)G_N_ELEMENTS(dbg_names))

enum { DR_HDA, DR_CD, DR_EXTRA };
typedef struct { int role; MgrDisk d; } Drive;
typedef struct {
    GmVm *it;                     /* the VM as this window read it */
    GtkWidget *d, *list, *stack;
    /* General */
    GtkWidget *os, *note, *group, *tags, *close, *crash, *headless, *hostkey, *dbg[DBG_N], *extra;
    /* System */
    GtkWidget *ram, *memmax, *cpus, *cpumax, *fw, *ovmf, *ovmfrow, *boot, *kbd, *uuid, *nested, *pages, *rtc, *hyperv, *x2apic, *limit;
    /* Display */
    GtkWidget *vga, *usb, *vinput, *gpu3d, *mon;
    /* Storage */
    GtkWidget *disks, *dadd, *dnew, *cadd, *dedit, *dsize, *ddel, *hdbus, *tools, *toolsfile, *toolsrow;
    Drive drv[2 + MGR_DISKS];
    int ndrv;
    /* Network, Shared folders */
    GtkWidget *nics, *nadd, *nedit, *ndel, *shares, *sadd, *sedit, *sdel, *afiles, *adir, *adirrow;
    char nic[MGR_NICS + 1][MGR_NET];
    int nnic;
    MgrShare shr[MGR_SHARES];
    int nshr;
    /* Sound, Security, Remote display */
    GtkWidget *audio, *mic, *tpm, *tpmfile, *tpmuser, *keepvars, *vars, *varsrow, *vnc, *vncport, *vncall, *vncpw, *vncpwrow, *ctl, *ctlport, *ctltok, *ctlnew;
} Set;

static GtkWindow *win(Set *s) { return GTK_WINDOW(s->d); }
static GtkWidget *content(GtkWidget *d) { return gtk_dialog_get_content_area(GTK_DIALOG(d)); }
static const char *base_of(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }
static void set_page(Set *s, int pg) { gtk_list_box_select_row(GTK_LIST_BOX(s->list), gtk_list_box_get_row_at_index(GTK_LIST_BOX(s->list), pg)); }
/* a value that cannot be saved: said, its page and field shown. 0 */
static int bad(Set *s, int pg, GtkWidget *w, const char *fmt, ...) G_GNUC_PRINTF(4, 5);
static int bad(Set *s, int pg, GtkWidget *w, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *t = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    set_page(s, pg);
    gm_say(win(s), GTK_MESSAGE_WARNING, "%s", t);
    g_free(t);
    if (w) gtk_widget_grab_focus(w);
    return 0;
}

/* ------------------------------------------------------------ widgets */
static GtkWidget *grid(void)
{
    GtkWidget *g = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(g), 8);
    gtk_grid_set_column_spacing(GTK_GRID(g), 10);
    return g;
}
static void wide(GtkWidget *g, int row, GtkWidget *w) { gtk_grid_attach(GTK_GRID(g), w, 0, row, 2, 1); }
static void right(GtkWidget *g, int row, GtkWidget *w) { gtk_grid_attach(GTK_GRID(g), w, 1, row, 1, 1); }
static GtkWidget *row_of(GtkWidget *a, GtkWidget *b, GtkWidget *c, GtkWidget *d)
{
    GtkWidget *r = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8), *w[] = { a, b, c, d };
    for (int i = 0; i < 4; i++) if (w[i]) gtk_box_pack_start(GTK_BOX(r), w[i], FALSE, FALSE, 0);
    return r;
}
static GtkWidget *frame(const char *title, GtkWidget *in)
{
    GtkWidget *f = gtk_frame_new(title);
    gtk_container_set_border_width(GTK_CONTAINER(in), 10);
    gtk_container_add(GTK_CONTAINER(f), in);
    return f;
}
static GtkWidget *spin(double lo, double hi, double step, double v)
{
    GtkWidget *w = gtk_spin_button_new_with_range(lo, hi, step);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(w), v);
    gtk_widget_set_halign(w, GTK_ALIGN_START);
    return w;
}
static int spun(GtkWidget *w)   /* also what was typed and not yet taken over */
{
    gtk_spin_button_update(GTK_SPIN_BUTTON(w));
    return gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(w));
}
static GtkWidget *button(GtkWidget *box, const char *t, GCallback f, gpointer u)
{
    GtkWidget *b = gtk_button_new_with_mnemonic(t);
    g_signal_connect(b, "clicked", f, u);
    if (box) gtk_box_pack_start(GTK_BOX(box), b, FALSE, FALSE, 0);
    return b;
}
/* labels for values; a current value that is none of them is added as it is */
static GtkWidget *choice(const char *const *lab, const char *const *val, int n, const char *cur)
{
    int k = 0;
    if (cur && *cur) { k = -1; for (int i = 0; i < n; i++) if (!g_ascii_strcasecmp(cur, val[i])) k = i; }
    GtkWidget *w = gm_combo(lab, n, k);
    if (k < 0) {
        char *t = gm_text(cur, 1), *l = !strcmp(cur, "background") ? g_strdup("Keep the VM running in the background (Windows only)") : g_strdup(t);
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(w), l);
        gtk_combo_box_set_active(GTK_COMBO_BOX(w), n);
        g_free(t); g_free(l);
    }
    return w;
}
/* the value for vm.cfg: NULL = no line (the default) */
static const char *chosen(GtkWidget *w, const char *const *val, int n, const char *cur)
{
    int k = gm_sel(w);
    return k <= 0 ? NULL : k < n ? val[k] : cur;
}
/* a table of text columns, one row chosen */
static GtkWidget *table(const char *const *cols, const int *widths, int n, GtkWidget **view)
{
    GType t[8];
    for (int i = 0; i < n; i++) t[i] = G_TYPE_STRING;
    GtkListStore *st = gtk_list_store_newv(n, t);
    GtkWidget *v = gtk_tree_view_new_with_model(GTK_TREE_MODEL(st)), *s = gtk_scrolled_window_new(NULL, NULL);
    g_object_unref(st);
    for (int i = 0; i < n; i++) {
        GtkCellRenderer *r = gtk_cell_renderer_text_new();
        g_object_set(r, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, NULL);
        GtkTreeViewColumn *c = gtk_tree_view_column_new_with_attributes(cols[i], r, "text", i, NULL);
        gtk_tree_view_column_set_resizable(c, TRUE);
        gtk_tree_view_column_set_sizing(c, GTK_TREE_VIEW_COLUMN_FIXED);
        gtk_tree_view_column_set_fixed_width(c, widths[i]);
        gtk_tree_view_append_column(GTK_TREE_VIEW(v), c);
    }
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(s), GTK_SHADOW_IN);
    gtk_widget_set_size_request(s, -1, 170);
    gtk_widget_set_hexpand(s, TRUE);
    gtk_container_add(GTK_CONTAINER(s), v);
    *view = v;
    return s;
}
static int row_sel(GtkWidget *view)
{
    GtkTreePath *p = NULL;
    gtk_tree_view_get_cursor(GTK_TREE_VIEW(view), &p, NULL);
    int r = p ? gtk_tree_path_get_indices(p)[0] : -1;
    if (p) gtk_tree_path_free(p);
    return r < gtk_tree_model_iter_n_children(gtk_tree_view_get_model(GTK_TREE_VIEW(view)), NULL) ? r : -1;
}
static void row_add(GtkWidget *view, const char *const *cells, int n)
{
    GtkListStore *st = GTK_LIST_STORE(gtk_tree_view_get_model(GTK_TREE_VIEW(view)));
    GtkTreeIter it;
    gtk_list_store_append(st, &it);
    for (int i = 0; i < n; i++) { char *t = gm_text(cells[i], 1); gtk_list_store_set(st, &it, i, t, -1); g_free(t); }
}
static int rows_begin(GtkWidget *view)
{
    int keep = row_sel(view);
    gtk_list_store_clear(GTK_LIST_STORE(gtk_tree_view_get_model(GTK_TREE_VIEW(view))));
    return keep;
}
static void rows_end(GtkWidget *view, int keep, int n)
{
    if (keep >= n) keep = n - 1;
    if (keep < 0) return;
    GtkTreePath *p = gtk_tree_path_new_from_indices(keep, -1);
    gtk_tree_view_set_cursor(GTK_TREE_VIEW(view), p, NULL, FALSE);
    gtk_tree_path_free(p);
}

static int random_bytes(unsigned char *r, size_t n) { return getrandom(r, n, 0) == (ssize_t)n; }
static void new_token(GtkWidget *b, gpointer u)
{
    unsigned char r[16];
    char t[40];
    (void)b;
    if (!random_bytes(r, sizeof r)) return;   /* no token rather than one that can be guessed */
    for (int i = 0; i < 16; i++) snprintf(t + 2 * i, 3, "%02x", r[i]);
    gtk_entry_set_text(GTK_ENTRY(u), t);
}
static void new_uuid(GtkWidget *b, gpointer u)
{
    unsigned char r[16];
    char t[40];
    (void)b;
    if (!random_bytes(r, sizeof r)) return;
    mgr_uuid_from(r, t, sizeof t);
    gtk_entry_set_text(GTK_ENTRY(u), t);
}

/* ------------------------------------------------------------ Storage */
static void drives_state(Set *s)
{
    int k = row_sel(s->disks), extra = 0;
    for (int i = 0; i < s->ndrv; i++) extra += s->drv[i].role == DR_EXTRA;
    gtk_widget_set_sensitive(s->dedit, k >= 0);
    gtk_widget_set_sensitive(s->ddel, k >= 0);
    gtk_widget_set_sensitive(s->dsize, k >= 0 && !s->drv[k].d.cdrom);
    gtk_widget_set_sensitive(s->dadd, extra < MGR_DISKS);
    gtk_widget_set_sensitive(s->dnew, extra < MGR_DISKS);
    gtk_widget_set_sensitive(s->cadd, extra < MGR_DISKS);
}
static void drives_show(Set *s)
{
    static const char *const bus[HDBUS_N] = { "default", "IDE", "SATA (AHCI)", "virtio-blk", "NVMe" };
    int keep = rows_begin(s->disks), nd = 0, hb = gm_sel(s->hdbus);
    for (int i = 0; i < s->ndrv; i++) {
        const Drive *x = &s->drv[i];
        char what[32];
        if (x->role == DR_HDA) snprintf(what, sizeof what, "Boot disk");
        else if (x->role == DR_CD) snprintf(what, sizeof what, "CD/DVD");
        else snprintf(what, sizeof what, x->d.cdrom ? "CD/DVD %d" : "Disk %d", ++nd + 1);
        const char *b = x->role == DR_HDA ? bus[hb > 0 && hb < HDBUS_N ? hb : 0] : x->role == DR_CD ? "default" : !strcmp(x->d.bus, "ide") ? "IDE" :
                        !strcmp(x->d.bus, "ahci") ? "SATA (AHCI)" : !strcmp(x->d.bus, "virtio") ? "virtio-blk" : "as the boot disk";
        const char *c[] = { what, x->d.file, b, x->d.ro || x->d.cdrom ? "read-only" : "read-write" };
        row_add(s->disks, c, 4);
    }
    rows_end(s->disks, keep, s->ndrv);
    drives_state(s);
}
/* the disk dialog: mode 0 a disk file, 1 a CD image, 2 create a new disk */
typedef struct { int mode, role, hdbus; MgrDisk d; unsigned gb; } DiskEdit;
static int disk_dialog(Set *s, DiskEdit *e)
{
    static const char *const vals[4] = { "", "ide", "ahci", "virtio" };
    static const char *const labs[4] = { "Default (as the boot disk)", "IDE", "SATA (AHCI)", "virtio-blk (fastest; Windows: viostor first)" };
    GtkWidget *d = gm_dialog(win(s), e->mode == 2 ? "Create a disk" : e->mode == 1 ? "CD/DVD image" : "Disk", "OK"), *g = grid(), *file = gm_entry(e->d.file, 0);
    int r = 0, cd = e->mode == 1, sel = 0;
    gm_grid(g, 0, "_File:", e->mode == 2 ? file : gm_file_row(file, cd ? "CD/DVD image" : "Disk image", cd ? "CD/DVD images" : "Disk images",
                                                             cd ? "*.iso;*.ISO" : "*.img;*.vdi;*.vhd;*.vhdx;*.raw", 0));
    GtkWidget *gb = spin(1, 65536, 1, e->gb ? e->gb : 32), *bus, *ro = gm_check("_Read-only (the guest cannot change it)", e->d.ro || cd);
    if (e->mode == 2) gm_grid(g, 1, "_Size (GB):", gb);
    else g_object_ref_sink(gb);
    if (e->role == DR_HDA) bus = gm_combo(hdbus_lab, HDBUS_N, e->hdbus);
    else {
        for (int i = 1; i < 4; i++) if (!strcmp(e->d.bus, vals[i])) sel = cd ? i - 1 : i;
        bus = cd ? gm_combo(labs + 1, 2, sel) : gm_combo(labs, 4, sel);   /* a CD: IDE or SATA */
    }
    gtk_widget_set_sensitive(bus, e->role != DR_CD);
    gm_grid(g, 2, "_Controller:", bus);
    gtk_widget_set_sensitive(ro, e->role == DR_EXTRA && e->mode == 0);
    right(g, 3, ro);
    const char *help = e->mode == 2 ? "Made in the VM's folder: .img is a raw image that grows as the guest writes, .vdi and .vhdx are VirtualBox's and Hyper-V's formats." :
                       e->role == DR_HDA ? "The boot disk's controller is the Storage page's \"Boot disk controller\"." :
                       e->role == DR_CD ? "The VM's first CD drive; the boot order decides whether it starts from it." : "";
    if (*help) wide(g, 4, gm_note(help));
    gtk_container_add(GTK_CONTAINER(content(d)), g);
    g_object_set_data(G_OBJECT(d), "file", file);
    g_object_set_data(G_OBJECT(d), "gb", gb);
    gtk_window_set_default_size(GTK_WINDOW(d), 540, -1);
    gtk_widget_show_all(d);
    while (!r && gm_dlg_run(d, "set-disk") == GTK_RESPONSE_OK) {
        MgrDisk n = e->d, probe;
        char line[MGR_DISK_LINE];
        const char *f = gm_get(file), *dot = strrchr(f, '.');
        if (!f[0] || strlen(f) >= sizeof n.file || !mgr_value_ok(f)) { gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "Choose the file."); continue; }
        if (e->mode == 2 && (strchr(f, '/') || !dot || (strcmp(dot, ".img") && strcmp(dot, ".vdi") && strcmp(dot, ".vhdx")))) {
            gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "A file name in the VM's folder that ends in .img, .vdi or .vhdx.");
            continue;
        }
        snprintf(n.file, sizeof n.file, "%s", f);
        probe = n;
        probe.bus[0] = 0;
        if (!mgr_disk_format(&probe, line, sizeof line)) {
            gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "This file name ends like a disk option (,ro ,bus= ,media=): rename the file.");
            continue;
        }
        sel = gm_sel(bus);
        if (e->role == DR_HDA) e->hdbus = sel;
        else snprintf(n.bus, sizeof n.bus, "%s", cd ? (sel == 0 ? "ide" : "ahci") : sel > 0 && sel < 4 ? vals[sel] : "");
        n.ro = e->role == DR_EXTRA && (cd || gm_on(ro));
        e->gb = e->mode == 2 ? (unsigned)spun(gb) : 0;
        e->d = n;
        r = 1;
    }
    if (e->mode != 2) g_object_unref(gb);
    gtk_widget_destroy(d);
    return r;
}
static void drive_add(Set *s, int mode)
{
    DiskEdit e;
    int hda = 0, cd = 0;
    memset(&e, 0, sizeof e);
    for (int i = 0; i < s->ndrv; i++) { hda |= s->drv[i].role == DR_HDA; cd |= s->drv[i].role == DR_CD; }
    e.mode = mode;
    e.role = mode == 1 ? (cd ? DR_EXTRA : DR_CD) : hda ? DR_EXTRA : DR_HDA;
    e.hdbus = gm_sel(s->hdbus) < HDBUS_N ? gm_sel(s->hdbus) : 0;
    e.gb = 32;
    e.d.cdrom = mode == 1;
    if (mode == 1) snprintf(e.d.bus, sizeof e.d.bus, "%s", gm_sel(s->fw) == 1 ? "ahci" : "ide");
    char full[MGR_PATH];
    if (mode == 2)   /* disk.img, disk2.img...: the first name that is free */
        for (int k = hda ? 2 : 1; k < 100; k++) {
            char n[32];
            if (k == 1) snprintf(n, sizeof n, "disk.img"); else snprintf(n, sizeof n, "disk%d.img", k);
            int used = !mgr_join(s->it->dir, n, full, sizeof full) || g_file_test(full, G_FILE_TEST_EXISTS);
            for (int i = 0; i < s->ndrv; i++) used |= !strcmp(s->drv[i].d.file, n);
            if (!used) { snprintf(e.d.file, sizeof e.d.file, "%s", n); break; }
        }
    if (!disk_dialog(s, &e)) return;
    if (mode == 2) {
        char mb[32], what[80], *out = NULL;
        if (!mgr_join(s->it->dir, e.d.file, full, sizeof full)) { gm_say(win(s), GTK_MESSAGE_ERROR, "The path is too long."); return; }
        if (g_file_test(full, G_FILE_TEST_EXISTS)) { gm_say(win(s), GTK_MESSAGE_ERROR, "%s exists already.", full); return; }
        snprintf(mb, sizeof mb, "%llu", e.gb * 1024ull);
        snprintf(what, sizeof what, "Creating the disk (%u GB)...", e.gb);
        const char *a[] = { "-create", full, mb, NULL };
        int code = gm_job_run_dialog(win(s), "Create a disk", what, a, NULL, &out);
        if (code != 0 && code != GM_JOB_CANCELLED) gm_say(win(s), GTK_MESSAGE_ERROR, "Creating the disk failed:\n%s", out);
        g_free(out);
        if (code != 0) return;
    }
    if (e.role == DR_HDA) gtk_combo_box_set_active(GTK_COMBO_BOX(s->hdbus), e.hdbus);
    Drive *x = &s->drv[s->ndrv++];
    x->role = e.role;
    x->d = e.d;
    if (x->role != DR_EXTRA) x->d.bus[0] = 0;
    /* the boot disk and CD first, as vslop numbers them */
    for (int i = s->ndrv - 1; i > 0 && s->drv[i].role < s->drv[i - 1].role; i--) { Drive t = s->drv[i]; s->drv[i] = s->drv[i - 1]; s->drv[i - 1] = t; }
    drives_show(s);
}
static void on_dadd(GtkWidget *b, gpointer u) { (void)b; drive_add((Set *)u, 0); }
static void on_cadd(GtkWidget *b, gpointer u) { (void)b; drive_add((Set *)u, 1); }
static void on_dnew(GtkWidget *b, gpointer u) { (void)b; drive_add((Set *)u, 2); }
static void on_dedit(GtkWidget *b, gpointer u)
{
    Set *s = (Set *)u;
    int k = row_sel(s->disks);
    DiskEdit e;
    (void)b;
    if (k < 0) return;
    memset(&e, 0, sizeof e);
    e.role = s->drv[k].role;
    e.mode = s->drv[k].d.cdrom ? 1 : 0;
    e.d = s->drv[k].d;
    e.hdbus = gm_sel(s->hdbus) < HDBUS_N ? gm_sel(s->hdbus) : 0;
    if (!disk_dialog(s, &e)) return;
    s->drv[k].d = e.d;
    if (e.role != DR_EXTRA) s->drv[k].d.bus[0] = 0;
    if (e.role == DR_HDA) gtk_combo_box_set_active(GTK_COMBO_BOX(s->hdbus), e.hdbus);
    drives_show(s);
}
static void on_dsize(GtkWidget *b, gpointer u)
{
    Set *s = (Set *)u;
    int k = row_sel(s->disks);
    (void)b;
    if (k >= 0 && !s->drv[k].d.cdrom) gm_do_disk_size(win(s), s->it, s->drv[k].d.file);
}
static void on_ddel(GtkWidget *b, gpointer u)
{
    Set *s = (Set *)u;
    int k = row_sel(s->disks);
    (void)b;
    if (k < 0) return;
    memmove(&s->drv[k], &s->drv[k + 1], (size_t)(s->ndrv - k - 1) * sizeof s->drv[0]);
    s->ndrv--;
    drives_show(s);
}
static void on_drow(GtkTreeView *t, gpointer u) { (void)t; drives_state((Set *)u); }
static void on_dact(GtkTreeView *t, GtkTreePath *p, GtkTreeViewColumn *c, gpointer u) { (void)t; (void)p; (void)c; on_dedit(NULL, u); }
static void on_hdbus(GtkComboBox *c, gpointer u) { (void)c; drives_show((Set *)u); }

/* ------------------------------------------------------------ Network */
static void nics_state(Set *s)
{
    int k = row_sel(s->nics);
    gtk_widget_set_sensitive(s->nedit, k >= 0);
    gtk_widget_set_sensitive(s->ndel, k >= 0);
    gtk_widget_set_sensitive(s->nadd, s->nnic < MGR_NICS + 1);
}
static void nics_show(Set *s)
{
    int keep = rows_begin(s->nics);
    for (int i = 0; i < s->nnic; i++) {
        const char *n = s->nic[i];
        char card[16], addr[24], iname[64], t[96] = "";
        int kind = mgr_net_internal(n, iname, sizeof iname) ? 1 : mgr_net_bridge(n, iname, sizeof iname) ? 2 : 0, md = mgr_net_mode(n);
        snprintf(card, sizeof card, "%d", i + 1);
        if (kind == 1) { snprintf(addr, sizeof addr, "static"); snprintf(t, sizeof t, "internal network %s", iname); }
        else if (kind == 2) { snprintf(addr, sizeof addr, "LAN's DHCP"); snprintf(t, sizeof t, "bridged to %s", iname); }
        else snprintf(addr, sizeof addr, "10.0.%d.15", 2 + i);
        const char *c[] = { card, strstr(n, "model=e1000e") ? "Intel e1000e" : "virtio-net", addr,
                            kind == 2 ? "as on the LAN" : kind ? "cannot reach it" : md == 2 || (md != 3 && mgr_net_has(n, "host")) ? "can reach it" : "cannot reach it",
                            kind ? t : mgr_net_mode_text(n) };
        row_add(s->nics, c, 5);
    }
    rows_end(s->nics, keep, s->nnic);
    nics_state(s);
}
enum { NIC_HOSTONLY = 2, NIC_INTERNAL = 4, NIC_BRIDGE = 5 };
static void nic_mode(GtkComboBox *c, gpointer u)
{
    GObject *d = G_OBJECT(u);
    int m = gtk_combo_box_get_active(c);
#define W(n) GTK_WIDGET(g_object_get_data(d, n))
    if (m >= NIC_HOSTONLY) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(W("host")), m == NIC_HOSTONLY);
    gtk_widget_set_sensitive(W("host"), m < NIC_HOSTONLY);
    gtk_widget_set_sensitive(W("dns"), m < NIC_INTERNAL);
    gtk_widget_set_sensitive(W("iname"), m == NIC_INTERNAL);
    gtk_widget_set_sensitive(W("ifname"), m == NIC_BRIDGE);
#undef W
}
/* The hosts file as vm.cfg may name it: a file in the VM's folder by its
 * name; one from elsewhere is copied in as dns-hosts.txt, if the owner
 * agrees. 0 = no, or the copy failed (the dialog stays open). */
static int nic_hosts(GtkWindow *d, const char *dir, char *hosts, size_t n)
{
    char dst[MGR_PATH], *b = NULL;
    gsize len = 0;
    if (!hosts[0] || !strchr(hosts, '/')) return 1;
    size_t dl = strlen(dir);
    if (!strncmp(hosts, dir, dl) && hosts[dl] == '/' && hosts[dl + 1] && !strchr(hosts + dl + 1, '/')) { memmove(hosts, hosts + dl + 1, strlen(hosts + dl + 1) + 1); return 1; }
    if (!gm_ask(d, "Copy", "A VM's settings can name only files in its folder. Copy %s into it as dns-hosts.txt (replacing one there)?\n\n"
                "Later changes to the original are not seen: edit the copy (the control port's \"dns reload\" reads it again).", hosts)) return 0;
    GStatBuf st;
    if (hosts[0] != '/' || g_stat(hosts, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 1 << 20 || !g_file_get_contents(hosts, &b, &len, NULL)) {
        gm_say(d, GTK_MESSAGE_WARNING, "Cannot read %s, or it is bigger than 1 MB (vslop's limit for a hosts file).", hosts);
        return 0;
    }
    int ok = mgr_join(dir, "dns-hosts.txt", dst, sizeof dst) && g_file_set_contents(dst, b, (gssize)len, NULL);
    g_free(b);
    if (!ok) { gm_say(d, GTK_MESSAGE_WARNING, "Cannot write dns-hosts.txt into the VM's folder."); return 0; }
    snprintf(hosts, n, "dns-hosts.txt");
    return 1;
}
/* one more try after a refused value: 0 (said why), 1 = n is the card */
static int nic_take(Set *s, GtkWidget *d, int index, const char *was, char *n)
{
#define W(x) GTK_WIDGET(g_object_get_data(G_OBJECT(d), x))
    GtkWindow *w = GTK_WINDOW(d);
    int mode = gm_sel(W("mode")), e1k = gm_sel(W("model")) == 1;
    char why[200];
    snprintf(n, MGR_NET, "%s", was[0] ? was : "user");   /* options this window does not show (mac=, capture=) stay */
    for (int i = 0; i < s->nnic; i++)
        if (i != index && e1k && strstr(s->nic[i], "model=e1000e")) {
            gm_say(w, GTK_MESSAGE_WARNING, "Card %d is an e1000e already: a VM can have one e1000e (any number of virtio-net cards).", i + 1);
            return 0;
        }
    if (!mgr_net_set_rate(n, MGR_NET, gm_get(W("ratein")), gm_get(W("rateout")), why, sizeof why)) { gm_say(w, GTK_MESSAGE_WARNING, "%s", why); return 0; }
    if (mode == NIC_BRIDGE && !mgr_net_to_bridge(n, MGR_NET, gm_get(W("ifname")))) {
        gm_say(w, GTK_MESSAGE_WARNING, "The bridge adapter: the name of a TAP interface that is on a bridge with the LAN (for example tap0). docs/BRIDGED_NET.md has the setup.");
        return 0;
    }
    if (mode == NIC_INTERNAL && !mgr_net_to_internal(n, MGR_NET, gm_get(W("iname")))) {
        gm_say(w, GTK_MESSAGE_WARNING, "The internal network's name: 1 to 32 letters, digits, - _ or . (not first or last).");
        return 0;
    }
    if (mode < NIC_INTERNAL) {
        if (mgr_net_internal(n, NULL, 0) || mgr_net_bridge(n, NULL, 0)) mgr_net_to_internal(n, MGR_NET, NULL);   /* back to the NAT */
        mgr_net_set(n, MGR_NET, "host", mode < NIC_HOSTONLY && gm_on(W("host")));
        mgr_net_set_mode(n, MGR_NET, mode < 0 ? 0 : mode);
        char hosts[MGR_PATH];
        const char *sink = gm_get(W("sink"));
        if (sink[0] && !mgr_ip4_ok(sink)) { gm_say(w, GTK_MESSAGE_WARNING, "The sinkhole address must be an IPv4 address such as 192.0.2.1."); return 0; }
        snprintf(hosts, sizeof hosts, "%s", gm_get(W("hosts")));
        if (!nic_hosts(w, s->it->dir, hosts, sizeof hosts)) return 0;
        if (!mgr_net_set_dns(n, MGR_NET, gm_on(W("log")), hosts, sink, why, sizeof why)) { gm_say(w, GTK_MESSAGE_WARNING, "%s", why); return 0; }
    }
    mgr_net_set(n, MGR_NET, "model=e1000e", e1k);
    if (e1k) mgr_net_set(n, MGR_NET, "model=virtio", 0);
    return 1;
#undef W
}
static void nic_dialog(Set *s, int k)
{
    static const char *const models[] = { "virtio-net (fastest; Linux has the driver, Windows: NetKVM)", "Intel e1000e (Windows has the driver built in)" };
    static const char *const modes[] = { "Internet and the local network", "Internet only, not the local network", "This computer only (no internet, no local network)",
        "Isolated: no network at all (DHCP only)", "Internal network: only the VMs on the same one", "Bridged: a machine of its own on the LAN (reachable from it)" };
    const char *was = k < s->nnic ? s->nic[k] : "user";
    char t[64], iname[64] = "", ifn[64] = "", rin[32], rout[32], v[MGR_PATH], n[MGR_NET];
    snprintf(t, sizeof t, "Network card %d", k + 1);
    int internal = mgr_net_internal(was, iname, sizeof iname), bridged = mgr_net_bridge(was, ifn, sizeof ifn);
    mgr_net_rates(was, rin, rout, sizeof rin);
    GtkWidget *d = gm_dialog(win(s), t, "OK"), *g = grid(), *dg = grid();
    GObject *o = G_OBJECT(d);
#define KEEP(name, w) g_object_set_data(o, name, w)
    GtkWidget *model = gm_combo(models, 2, strstr(was, "model=e1000e") != NULL), *mode = gm_combo(modes, 6, internal ? NIC_INTERNAL : bridged ? NIC_BRIDGE : mgr_net_mode(was));
    GtkWidget *host = gm_check("Guest can _reach this computer (the gateway address is its 127.0.0.1)", mgr_net_has(was, "host"));
    GtkWidget *in = gm_entry(internal ? iname : "lab", 18), *ifw = gm_entry(ifn, 18), *ri = gm_entry(rin, 8), *ro = gm_entry(rout, 8);
    gm_grid(g, 0, "_Model:", model);
    gm_grid(g, 1, "_Network:", mode);
    wide(g, 2, host);
    gm_grid(g, 3, "Internal network n_ame:", row_of(in, gm_label("(no DHCP: static addresses)"), NULL, NULL));
    gm_grid(g, 4, "Bridge a_dapter:", row_of(ifw, gm_label("(a TAP interface on a bridge with the LAN)"), NULL, NULL));
    GtkWidget *lg = gm_check("_Log the guest's DNS queries (a file in the VM's captures folder)", mgr_net_has(was, "dns-log") || mgr_net_has_prefix(was, "dns-log="));
    GtkWidget *hosts = gm_entry(mgr_net_get(was, "dns-hosts=", v, sizeof v) ? v : "", 0), *sink = gm_entry(mgr_net_get(was, "dns=sinkhole:", v, sizeof v) ? v : "", 16);
    gtk_widget_set_halign(sink, GTK_ALIGN_START);
    gtk_widget_set_hexpand(sink, FALSE);
    wide(dg, 0, lg);
    gm_grid(dg, 1, "_Hosts file:", gm_file_row(hosts, "Hosts file", "Hosts files", "*.txt;hosts*", 0));
    gm_grid(dg, 2, "_Sinkhole:", sink);
    wide(dg, 3, gm_note("Names the hosts file gives get its address; with a sinkhole every other name gets that address. Isolated cards answer only these."));
    wide(g, 5, frame("DNS", dg));
    gm_grid(g, 6, "Speed l_imit in:", row_of(ri, gm_label("out:"), ro, gm_label("bits/s, e.g. 10M (empty: none)")));
    KEEP("model", model); KEEP("mode", mode); KEEP("host", host); KEEP("iname", in); KEEP("ifname", ifw); KEEP("dns", dg); KEEP("log", lg);
    KEEP("hosts", hosts); KEEP("sink", sink); KEEP("ratein", ri); KEEP("rateout", ro);
#undef KEEP
    g_signal_connect(mode, "changed", G_CALLBACK(nic_mode), d);
    nic_mode(GTK_COMBO_BOX(mode), d);
    gtk_container_add(GTK_CONTAINER(content(d)), g);
    gtk_widget_show_all(d);
    int ok = 0;
    while (!ok && gm_dlg_run(d, "set-nic") == GTK_RESPONSE_OK) ok = nic_take(s, d, k, k < s->nnic ? was : "", n);
    gtk_widget_destroy(d);
    if (!ok) return;
    snprintf(s->nic[k], MGR_NET, "%s", n);
    if (k == s->nnic) s->nnic++;
    nics_show(s);
}
static void on_nadd(GtkWidget *b, gpointer u) { Set *s = (Set *)u; (void)b; if (s->nnic < MGR_NICS + 1) nic_dialog(s, s->nnic); }
static void on_nedit(GtkWidget *b, gpointer u) { Set *s = (Set *)u; int k = row_sel(s->nics); (void)b; if (k >= 0) nic_dialog(s, k); }
static void on_ndel(GtkWidget *b, gpointer u)
{
    Set *s = (Set *)u;
    int k = row_sel(s->nics);
    (void)b;
    if (k < 0) return;
    memmove(s->nic[k], s->nic[k + 1], (size_t)(s->nnic - k - 1) * sizeof s->nic[0]);
    s->nnic--;
    nics_show(s);
}
static void on_nrow(GtkTreeView *t, gpointer u) { (void)t; nics_state((Set *)u); }
static void on_nact(GtkTreeView *t, GtkTreePath *p, GtkTreeViewColumn *c, gpointer u) { (void)t; (void)p; (void)c; on_nedit(NULL, u); }

/* ------------------------------------------------------------ Shared folders */
static void shares_state(Set *s)
{
    int k = row_sel(s->shares);
    gtk_widget_set_sensitive(s->sedit, k >= 0);
    gtk_widget_set_sensitive(s->sdel, k >= 0);
    gtk_widget_set_sensitive(s->sadd, s->nshr < MGR_SHARES);
}
static void shares_show(Set *s)
{
    int keep = rows_begin(s->shares);
    for (int i = 0; i < s->nshr; i++) {
        char own[48] = "default";
        if (s->shr[i].uid >= 0 || s->shr[i].gid >= 0) snprintf(own, sizeof own, "%ld:%ld", s->shr[i].uid, s->shr[i].gid);
        const char *c[] = { s->shr[i].tag, s->shr[i].dir, s->shr[i].ro ? "read-only" : "read-write", own };
        row_add(s->shares, c, 4);
    }
    rows_end(s->shares, keep, s->nshr);
    shares_state(s);
}
static void share_dir(GtkWidget *e, gpointer u)   /* the folder's own name, as one the guest can type */
{
    const char *b = base_of(gm_get(e));
    char t[64];
    size_t k = 0;
    if (g_object_get_data(G_OBJECT(u), "typed")) return;
    for (; *b && k + 1 < sizeof t; b++) t[k++] = isalnum((unsigned char)*b) || *b == '-' || *b == '_' ? *b : '_';
    t[k] = 0;
    gtk_entry_set_text(GTK_ENTRY(u), t);
}
static gboolean share_typed(GtkWidget *w, GdkEvent *e, gpointer u) { (void)e; (void)u; g_object_set_data(G_OBJECT(w), "typed", w); return FALSE; }
static int own_id(const char *t, long *v)   /* "" = -1 */
{
    char *e;
    *v = -1;
    if (!t[0]) return 1;
    if (!isdigit((unsigned char)t[0]) || strlen(t) > 9) return 0;
    *v = strtol(t, &e, 10);
    return !*e;
}
static void share_dialog(Set *s, int k)
{
    MgrShare was, n;
    memset(&was, 0, sizeof was);
    was.uid = was.gid = -1;
    if (k < s->nshr) was = s->shr[k];
    char u1[24] = "", g1[24] = "", line[MGR_PATH + 100];
    if (was.uid >= 0) snprintf(u1, sizeof u1, "%ld", was.uid);
    if (was.gid >= 0) snprintf(g1, sizeof g1, "%ld", was.gid);
    GtkWidget *d = gm_dialog(win(s), "Shared folder", "OK"), *g = grid(), *dir = gm_entry(was.dir, 0), *tag = gm_entry(was.tag, 20),
        *ro = gm_check("_Read-only", was.ro), *uid = gm_entry(u1, 7), *gid = gm_entry(g1, 7);
    gtk_widget_set_halign(tag, GTK_ALIGN_START);
    gtk_entry_set_max_length(GTK_ENTRY(tag), 36);
    if (was.tag[0]) g_object_set_data(G_OBJECT(tag), "typed", tag);
    gm_grid(g, 0, "_Folder:", gm_file_row(dir, "The folder to share with the guest", NULL, NULL, 1));
    gm_grid(g, 1, "_Name in the guest:", tag);
    right(g, 2, ro);
    gm_grid(g, 3, "Owner in a Linux guest (optional):", row_of(gm_label("uid"), uid, gm_label("gid"), gid));
    g_signal_connect(dir, "changed", G_CALLBACK(share_dir), tag);
    g_signal_connect(tag, "key-press-event", G_CALLBACK(share_typed), NULL);
    g_object_set_data(G_OBJECT(d), "dir", dir);
    g_object_set_data(G_OBJECT(d), "tag", tag);
    gtk_container_add(GTK_CONTAINER(content(d)), g);
    gtk_window_set_default_size(GTK_WINDOW(d), 560, -1);
    gtk_widget_show_all(d);
    int ok = 0;
    while (!ok && gm_dlg_run(d, "set-share") == GTK_RESPONSE_OK) {
        const char *t = gm_get(tag), *p = gm_get(dir), *why = NULL;
        n = was;
        if (!t[0] || strlen(t) >= sizeof n.tag || strpbrk(t, "=, ")) why = "The name: letters, digits, - and _ (no spaces, = or commas).";
        else if (!own_id(gm_get(uid), &n.uid) || !own_id(gm_get(gid), &n.gid)) why = "uid and gid are numbers, or empty.";
        else if (!p[0] || strlen(p) >= sizeof n.dir) why = "Choose the folder.";
        for (int i = 0; !why && i < s->nshr; i++) if (i != k && !strcmp(s->shr[i].tag, t)) why = "Another folder has this name.";
        if (!why) {
            snprintf(n.tag, sizeof n.tag, "%s", t);
            snprintf(n.dir, sizeof n.dir, "%s", p);
            n.ro = gm_on(ro);
            if (!mgr_share_format(&n, line, sizeof line) || !mgr_value_ok(line) || strlen(line) >= MGR_PATH) why = "Choose the folder.";
        }
        if (why) gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "%s", why);
        else ok = 1;
    }
    gtk_widget_destroy(d);
    if (!ok) return;
    s->shr[k] = n;
    if (k == s->nshr) s->nshr++;
    shares_show(s);
}
static void on_sadd(GtkWidget *b, gpointer u) { Set *s = (Set *)u; (void)b; if (s->nshr < MGR_SHARES) share_dialog(s, s->nshr); }
static void on_sedit(GtkWidget *b, gpointer u) { Set *s = (Set *)u; int k = row_sel(s->shares); (void)b; if (k >= 0) share_dialog(s, k); }
static void on_sdel(GtkWidget *b, gpointer u)
{
    Set *s = (Set *)u;
    int k = row_sel(s->shares);
    (void)b;
    if (k < 0) return;
    memmove(&s->shr[k], &s->shr[k + 1], (size_t)(s->nshr - k - 1) * sizeof s->shr[0]);
    s->nshr--;
    shares_show(s);
}
static void on_srow(GtkTreeView *t, gpointer u) { (void)t; shares_state((Set *)u); }
static void on_sact(GtkTreeView *t, GtkTreePath *p, GtkTreeViewColumn *c, gpointer u) { (void)t; (void)p; (void)c; on_sedit(NULL, u); }

/* ------------------------------------------------------------ the pages */
static int cpumax_value(Set *s)
{
    const char *o = mgr_other_get(&s->it->vm, "max-cpus");
    int n = o ? mgd_cpu_num(o, MGR_CPUS_MAX) : 0, c = gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(s->cpus));
    if (!gm_on(s->cpumax)) return 0;
    if (!n) n = (int)g_get_num_processors();
    return CLAMP(MAX(n, c), 1, MGR_CPUS_MAX);
}
/* what depends on another field; also the box's text */
static void enable(Set *s)
{
    int uefi = gm_sel(s->fw) == 1, vars = uefi && gm_on(s->keepvars), win11 = gm_sel(s->os) == MGR_OS_WIN11, n = cpumax_value(s);
    gtk_widget_set_sensitive(s->ovmfrow, uefi);
    gtk_widget_set_sensitive(s->keepvars, uefi);
    gtk_widget_set_sensitive(s->varsrow, vars);
    gtk_widget_set_sensitive(s->tpmfile, gm_on(s->tpm));
    gtk_widget_set_sensitive(s->toolsrow, gm_on(s->tools));
    gtk_widget_set_sensitive(s->adirrow, gm_on(s->afiles));
    gtk_widget_set_sensitive(s->mic, gm_on(s->audio));
    gtk_widget_set_sensitive(s->mon, gm_sel(s->vga) != 1);   /* Standard VGA has one monitor */
    int vnc = gm_on(s->vnc), ctl = gm_on(s->ctl);
    gtk_widget_set_sensitive(s->vncport, vnc);
    gtk_widget_set_sensitive(s->vncall, vnc);
    gtk_widget_set_sensitive(s->vncpwrow, vnc);
    gtk_widget_set_sensitive(s->ctlport, ctl);
    gtk_widget_set_sensitive(s->ctltok, ctl);
    gtk_widget_set_sensitive(s->ctlnew, ctl);
    char t[160];
    snprintf(t, sizeof t, "CPUs can be changed while r_unning%s", win11 ? ": not with Windows guests" : " (Linux guests)");
    if (n) { size_t l = strlen(t); snprintf(t + l, sizeof t - l, ", up to %d", n); }
    gtk_button_set_label(GTK_BUTTON(s->cpumax), t);
    gtk_widget_set_sensitive(s->cpumax, !win11 || n);   /* a ticked one can always be taken out */
}
static void on_change(GtkWidget *w, gpointer u) { (void)w; enable((Set *)u); }
static void pages_help(GtkWidget *w, gpointer u)
{
    (void)w;
    gm_say(win((Set *)u), GTK_MESSAGE_INFO, "Large RAM pages (-mem-pages large) put the guest's memory in 2 MB pages instead of 4 KB ones. Meant for programs in the guest "
           "that jump around a lot of memory (fewer TLB misses); the gain depends on the hardware and is still being measured.\n\nLinux takes them from the pages an "
           "administrator set aside (vm.nr_hugepages: one per 2 MB of guest memory). Without enough of them the VM's log says what vslop did instead.");
}
static GtkWidget *page(Set *s, int pg, GtkWidget *g)
{
    GtkWidget *b = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10), *t = gm_label(pages[pg].name), *sc = gtk_scrolled_window_new(NULL, NULL);
    gtk_style_context_add_class(gtk_widget_get_style_context(t), "gm-title");
    gtk_box_pack_start(GTK_BOX(b), t, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(b), g, FALSE, FALSE, 0);
    gtk_container_set_border_width(GTK_CONTAINER(b), 6);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sc), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(sc), b);
    char id[8];
    snprintf(id, sizeof id, "%d", pg);
    gtk_stack_add_named(GTK_STACK(s->stack), sc, id);
    return g;
}
static void on_page(GtkListBox *l, GtkListBoxRow *r, gpointer u)
{
    char id[8];
    (void)l;
    if (!r) return;
    snprintf(id, sizeof id, "%d", gtk_list_box_row_get_index(r));
    gtk_stack_set_visible_child_name(GTK_STACK(((Set *)u)->stack), id);
}
#define OPT(k) mgr_other_get(vm, k)
static int is(const char *v, const char *x) { return v && !strcmp(v, x); }

static void build_general(Set *s, const MgrVm *vm)
{
    GtkWidget *g = page(s, PG_GENERAL, grid());
    const char *hk = OPT("host-key"), *hkv[UI_HOSTKEY_NDEFS];
    char *hkl[UI_HOSTKEY_NDEFS], tg[MGR_TAGS * (MGR_TAG_MAX + 2) + 1], *t;
    int r = 0;
    const char *en = OPT("engine");
    if (is(en, "hcs")) wide(g, r++, gm_note("This VM uses the HCS engine (Hyper-V), which only Windows has: vslop refuses to start it here. Choose another engine on Windows, "
                                            "or \"vslop set VM engine=native\"."));
    GtkWidget *nm = gm_entry(gm_vm_name(s->it), 0);
    gtk_editable_set_editable(GTK_EDITABLE(nm), FALSE);
    gtk_widget_set_tooltip_text(nm, "The name is the VM's folder; it does not change here");
    gm_grid(g, r++, "Name:", nm);
    s->os = gm_combo(mgr_os_names, MGR_OS_N, mgr_os_index(vm->os));
    gm_grid(g, r++, "_Type:", s->os);
    s->note = gm_entry(vm->desc, 0);
    gm_grid(g, r++, "_Description:", s->note);
    s->group = gm_entry(vm->lbl.group, 18);
    mgr_tags_text(&vm->lbl, tg, sizeof tg);
    s->tags = gm_entry(tg, 0);
    GtkWidget *gr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8), *tl = gtk_label_new_with_mnemonic("Ta_gs:");
    gtk_label_set_mnemonic_widget(GTK_LABEL(tl), s->tags);
    gtk_widget_set_tooltip_text(s->tags, "Separated by commas");
    gtk_box_pack_start(GTK_BOX(gr), s->group, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gr), tl, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(gr), s->tags, TRUE, TRUE, 0);
    gm_grid(g, r++, "Gro_up:", gr);
    if (vm->lbl.ro) {
        gtk_widget_set_sensitive(gr, FALSE);
        t = g_strdup_printf("%s: %s", MGR_LABELS_FILE, vm->lbl.why);
        char *c = gm_text(t, 1);
        right(g, r++, gm_note(c));
        g_free(t); g_free(c);
    }
    s->close = choice(close_lab, close_val, 3, OPT("close"));
    gm_grid(g, r++, "C_losing the window:", s->close);
    s->crash = choice(crash_lab, crash_val, 3, OPT("on-crash"));
    gm_grid(g, r++, "On a cr_ash:", s->crash);
    s->headless = gm_check("Run without a _window (VNC shows its screen: Remote display)", is(OPT("display"), "none"));
    right(g, r++, s->headless);
    for (int i = 0; i < UI_HOSTKEY_NDEFS; i++) {
        const UiHostKeyDef *k = &ui_hostkey_defs[i];
        hkv[i] = k->opt;
        hkl[i] = g_strdup_printf("%s%s", k->name, !i ? " (default)" : !strcmp(k->opt, "menu") ? " (the context-menu key)" : !strcmp(k->opt, "ralt") ? " (AltGr)" :
                                 !strcmp(k->opt, "win") ? " (no laptop Right Ctrl needed)" : k->sdl2 ? " (both held)" : k->typing ? " (not advised: capitals run shortcuts)" : "");
    }
    s->hostkey = choice((const char *const *)hkl, hkv, UI_HOSTKEY_NDEFS, hk);
    for (int i = 0; i < UI_HOSTKEY_NDEFS; i++) g_free(hkl[i]);
    gm_grid(g, r++, "Host _key:", s->hostkey);
    GtkWidget *dg = grid();
    char **on = g_strsplit(vm->debug, ",", -1);
    for (int i = 0; i < DBG_N; i++) {
        s->dbg[i] = gm_check(dbg_names[i], g_strv_contains((const char *const *)on, dbg_names[i]));
        gtk_grid_attach(GTK_GRID(dg), s->dbg[i], i % 5, i / 5, 1, 1);
    }
    g_strfreev(on);
    wide(g, r++, frame("Debug traces into console.log (VSLOP_DEBUG)", dg));
    s->extra = gm_entry(vm->extra, 0);
    gm_grid(g, r++, "E_xtra options:", s->extra);
    right(g, r, gm_note("Added to vslop's command line."));
}
static void build_system(Set *s, const MgrVm *vm)
{
    static const char *const fws[] = { "Built-in BIOS", "UEFI (OVMF firmware)" }, *const kbds[] = { "US", "Finnish / Swedish" };
    GtkWidget *g = page(s, PG_SYSTEM, grid());
    char fw[MGR_PATH];
    int r = 0;
    const char *o = OPT("mem-max");
    s->ram = spin(MGR_RAM_MIN, MGR_RAM_MAX, 512, vm->ram_mb ? vm->ram_mb : 512);
    s->memmax = gm_entry(o ? o : "", 8);
    gm_grid(g, r++, "_Memory (MB):", row_of(s->ram, gm_label("can grow to:"), s->memmax, NULL));
    gtk_widget_set_tooltip_text(s->memmax, "MB. The memory of the running VM can then be changed (right-click the VM, Memory). Empty: a fixed size");
    s->cpus = spin(1, MGR_CPUS_MAX, 1, vm->cpus ? vm->cpus : 1);
    gm_grid(g, r++, "_CPUs:", s->cpus);
    s->cpumax = gm_check("CPUs", OPT("max-cpus") != NULL);
    right(g, r++, s->cpumax);
    s->fw = gm_combo(fws, 2, vm->bios[0] ? 1 : 0);
    gm_grid(g, r++, "_Firmware:", s->fw);
    gm_fw_default(fw, sizeof fw);
    s->ovmf = gm_entry(vm->bios[0] ? vm->bios : fw, 0);
    s->ovmfrow = gm_file_row(s->ovmf, "UEFI firmware", "Firmware", "*.fd;*.bin", 0);
    gm_grid(g, r++, "OVMF.fd:", s->ovmfrow);
    s->boot = gm_entry(vm->boot, 5);
    gm_grid(g, r++, "_Boot order:", row_of(s->boot, gm_label("a floppy, c disk, d CD; e.g. dc. Empty: the default"), NULL, NULL));
    s->kbd = gm_combo(kbds, 2, strcmp(vm->kbd, "us") != 0);   /* empty: vslop's default, fi */
    gm_grid(g, r++, "_Keyboard layout:", s->kbd);
    o = OPT("uuid");
    s->uuid = gm_entry(o ? o : "", 0);
    GtkWidget *ur = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(ur), s->uuid, TRUE, TRUE, 0);
    button(ur, "Generate", G_CALLBACK(new_uuid), s->uuid);
    gm_grid(g, r++, "SMBIOS UU_ID:", ur);
    s->nested = gm_check("Ne_sted virtualization (Hyper-V, WSL2, KVM in the guest)", vm->nested);
    right(g, r++, s->nested);
    o = OPT("mem-pages");
    s->pages = gm_check("_Large RAM pages", is(o, "large") || is(o, "auto"));
    GtkWidget *pr = row_of(s->pages, NULL, NULL, NULL);
    button(pr, "Why?", G_CALLBACK(pages_help), s);
    right(g, r++, pr);
    s->rtc = gm_check("_Hardware clock in local time (Windows guests; off: UTC, for Linux)", is(OPT("rtc"), "local"));
    right(g, r++, s->rtc);
    o = OPT("hyperv");
    s->hyperv = gm_check("H_yper-V enlightenments (faster Windows guests)", o && strcmp(o, "off"));
    right(g, r++, s->hyperv);
    s->x2apic = gm_check("x_2APIC (faster interrupts between CPUs)", mgr_x2apic_on(vm));
    right(g, r++, s->x2apic);
    o = OPT("cpu-limit");
    s->limit = gm_entry(o ? o : "", 5);
    gm_grid(g, r++, "CPU limi_t (%):", row_of(s->limit, gm_label("Of all processors together; empty: no limit"), NULL, NULL));
}
static void build_display(Set *s, const MgrVm *vm)
{
    static const char *const vgas[] = { "virtio-vga (default)", "Standard VGA only" }, *const mons[] = { "1", "2", "3", "4" };
    GtkWidget *g = page(s, PG_DISPLAY, grid());
    s->vga = gm_combo(vgas, 2, is(OPT("vga"), "std"));
    gm_grid(g, 0, "D_isplay adapter:", s->vga);
    s->usb = gm_check("_USB tablet and keyboard (the mouse needs no capture)", vm->usb);
    right(g, 1, s->usb);
    s->vinput = gm_check("_virtio keyboard and tablet", OPT("virtio-input") != NULL);
    right(g, 2, s->vinput);
    s->gpu3d = gm_check("_3D acceleration (virtio-gpu, Linux guests: OpenGL on the host GPU; needs a vslop built with it)", is(OPT("gpu3d"), "on"));
    right(g, 3, s->gpu3d);
    s->mon = gm_combo(mons, 4, mgr_monitors_sel(OPT("monitors")));
    gtk_widget_set_halign(s->mon, GTK_ALIGN_START);
    gm_grid(g, 4, "_Monitors:", s->mon);
    right(g, 5, gm_note("Each monitor gets its own window. Linux guests use them all; Windows guests (viogpudo) show monitor 1 only. virtio-gpu only."));
    wide(g, 6, gm_note("virtio-gpu (the default) follows the window's size in Linux, and in Windows with viogpudo from the guest tools disc. Standard VGA works with every "
                       "guest. The USB or virtio tablet lets the pointer move in and out of the window freely."));
}
static void build_storage(Set *s, const MgrVm *vm)
{
    static const char *const cols[] = { "Drive", "File", "Controller", "Access" };
    static const int w[] = { 100, 250, 120, 90 };
    GtkWidget *g = page(s, PG_STORAGE, grid()), *b = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    char td[MGR_PATH] = "";
    const char *gt = OPT("guest-tools");
    wide(g, 0, table(cols, w, 4, &s->disks));
    s->dadd = button(b, "Add _disk...", G_CALLBACK(on_dadd), s);
    s->dnew = button(b, "Cr_eate disk...", G_CALLBACK(on_dnew), s);
    s->cadd = button(b, "Add _CD/DVD...", G_CALLBACK(on_cadd), s);
    s->dedit = button(b, "C_hange...", G_CALLBACK(on_dedit), s);
    s->dsize = button(b, "Si_ze...", G_CALLBACK(on_dsize), s);
    s->ddel = button(b, "_Remove", G_CALLBACK(on_ddel), s);
    wide(g, 1, b);
    const char *hb = OPT("hd-bus");
    s->hdbus = choice(hdbus_lab, hdbus_val, HDBUS_N, is(hb, "sata") ? "ahci" : hb);
    gm_grid(g, 2, "Boot disk c_ontroller:", s->hdbus);
    if (gm_env.vslop[0]) { char dir[MGR_PATH]; mgr_dirname(gm_env.vslop, dir, sizeof dir); if (!mgr_join(dir, "vslop-tools.iso", td, sizeof td)) td[0] = 0; }
    s->tools = gm_check("Guest _tools disc:", gt != NULL);
    s->toolsfile = gm_entry(gt && *gt ? gt : td, 0);
    s->toolsrow = gm_file_row(s->toolsfile, "Guest tools disc", "CD/DVD images", "*.iso;*.ISO", 0);
    gtk_grid_attach(GTK_GRID(g), s->tools, 0, 3, 1, 1);
    right(g, 3, s->toolsrow);
    wide(g, 4, gm_note("The first hard disk starts the VM; a CD starts it when the boot order has d first. Disks stay where they are: Remove takes a disk out of this VM and "
                       "does not delete its file. Up to 8 more disks and CDs. Create disk and Size... work at once, not at OK."));
    if (vm->hda[0]) { Drive *x = &s->drv[s->ndrv++]; x->role = DR_HDA; snprintf(x->d.file, MGR_PATH, "%s", vm->hda); }
    if (vm->cdrom[0]) { Drive *x = &s->drv[s->ndrv++]; x->role = DR_CD; x->d.cdrom = 1; snprintf(x->d.file, MGR_PATH, "%s", vm->cdrom); }
    for (int i = 0; i < vm->ndisk; i++) { Drive *x = &s->drv[s->ndrv++]; x->role = DR_EXTRA; x->d = vm->disk[i]; }
    g_signal_connect(s->disks, "cursor-changed", G_CALLBACK(on_drow), s);
    g_signal_connect(s->disks, "row-activated", G_CALLBACK(on_dact), s);
    g_signal_connect(s->hdbus, "changed", G_CALLBACK(on_hdbus), s);
}
static void build_net_share(Set *s, const MgrVm *vm)
{
    static const char *const nc[] = { "Card", "Model", "Guest address", "This computer", "Network" }, *const sc[] = { "Name", "Folder", "Access", "Owner (Linux)" };
    static const int nw[] = { 50, 110, 110, 120, 170 }, sw[] = { 110, 250, 90, 110 };
    GtkWidget *g = page(s, PG_NETWORK, grid()), *b = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    wide(g, 0, table(nc, nw, 5, &s->nics));
    s->nadd = button(b, "_Add card...", G_CALLBACK(on_nadd), s);
    s->nedit = button(b, "C_hange...", G_CALLBACK(on_nedit), s);
    s->ndel = button(b, "_Remove", G_CALLBACK(on_ndel), s);
    wide(g, 1, b);
    wide(g, 2, gm_note("Up to 4 cards. A NAT card (the default) has a built-in NAT of its own: the guest gets 10.0.2.15 on the first card, 10.0.3.15 on the second, and so on, "
                       "reaches the network through this computer's connections, and cannot reach this computer unless the card allows it. Nothing outside can reach the guest."));
    if (vm->net[0]) {
        snprintf(s->nic[s->nnic++], MGR_NET, "%s", vm->net);
        for (int i = 0; i < vm->nnic; i++) snprintf(s->nic[s->nnic++], MGR_NET, "%s", vm->nic[i]);
    }
    g_signal_connect(s->nics, "cursor-changed", G_CALLBACK(on_nrow), s);
    g_signal_connect(s->nics, "row-activated", G_CALLBACK(on_nact), s);

    g = page(s, PG_SHARE, grid());
    b = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    wide(g, 0, table(sc, sw, 4, &s->shares));
    s->sadd = button(b, "_Add folder...", G_CALLBACK(on_sadd), s);
    s->sedit = button(b, "C_hange...", G_CALLBACK(on_sedit), s);
    s->sdel = button(b, "_Remove", G_CALLBACK(on_sdel), s);
    wide(g, 1, b);
    wide(g, 2, gm_note("A Linux guest mounts a folder by its name: mount -t virtiofs NAME /mnt. A Windows guest needs viofs and WinFsp from the guest tools disc; the folder "
                       "then appears as a drive."));
    const char *ad = OPT("agent-dir");
    s->afiles = gm_check("_Drag and drop: files to and from the guest (needs the guest agent)", mgr_agent_files_on(OPT("agent-files")));
    wide(g, 3, s->afiles);
    s->adir = gm_entry(ad ? ad : "", 0);
    gtk_entry_set_placeholder_text(GTK_ENTRY(s->adir), "vslop-transfer in the VM's folder");
    s->adirrow = gm_file_row(s->adir, "The folder for files from the guest", NULL, NULL, 1);
    gm_grid(g, 4, "Files from the _guest go to:", s->adirrow);
    wide(g, 5, gm_note("Files dropped on the VM window land in the guest's Downloads/vslop folder. In the guest, Send to > VirtualSlop host (Windows) or vslop-agent send FILE "
                       "(Linux) puts files in the folder above."));
    for (int i = 0; i < vm->nshare; i++) if (mgr_share_parse(vm->share[i], &s->shr[s->nshr])) s->nshr++;
    g_signal_connect(s->shares, "cursor-changed", G_CALLBACK(on_srow), s);
    g_signal_connect(s->shares, "row-activated", G_CALLBACK(on_sact), s);
}
static void build_rest(Set *s, const MgrVm *vm)
{
    GtkWidget *g = page(s, PG_SOUND, grid());
    const char *o = OPT("audio"), *m = OPT("mic");
    s->audio = gm_check("Sou_nd card (Intel HD Audio), played on this computer's speakers", o && strcmp(o, "off"));
    wide(g, 0, s->audio);
    s->mic = gm_check("_Microphone: the guest hears this computer's microphone while it records", m && strcmp(m, "off"));
    gtk_widget_set_margin_start(s->mic, 24);
    wide(g, 1, s->mic);
    GtkWidget *n = gm_note("Off by default: the guest then records silence. On, vslop opens the microphone only while the guest records and closes it when it stops.");
    gtk_widget_set_margin_start(n, 24);
    wide(g, 2, n);
    wide(g, 3, gm_note("Linux and Windows have the driver built in. The secure profile has no sound card."));

    g = page(s, PG_SECURITY, grid());
    char tb[MGR_PATH];
    const char *tf = mgr_tpm_file(vm, tb, sizeof tb), *bv = OPT("bios-vars");
    s->tpm = gm_check("_TPM 2.0, state file:", tf != NULL);
    s->tpmfile = gm_entry(tf ? tf : "tpm.state", 0);
    gtk_grid_attach(GTK_GRID(g), s->tpm, 0, 0, 1, 1);
    right(g, 0, s->tpmfile);
    s->tpmuser = gm_check("_Encrypted for a Windows user: Linux cannot open it. Untick for a VM that starts here", is(OPT("tpm-protect"), "user"));
    if (is(OPT("tpm-protect"), "user")) wide(g, 1, s->tpmuser);
    else g_object_ref_sink(s->tpmuser);
    wide(g, 2, gm_note("Windows 11 needs it. The file holds the TPM's keys (BitLocker, Windows Hello): keep it as safe as the disk, and keep the two together."));
    if (gm_env.vslop_ok && !gm_env.has_tpm) wide(g, 3, gm_note("This vslop was built without a TPM: a VM with one does not start with it."));
    s->keepvars = gm_check("Keep UEFI _variables:", bv && *bv);
    s->vars = gm_entry(bv && *bv ? bv : MGR_VARS_FILE, 0);
    s->varsrow = gm_file_row(s->vars, "UEFI variables", "UEFI variables", "*.fd;*.vars", 0);
    gtk_grid_attach(GTK_GRID(g), s->keepvars, 0, 4, 1, 1);
    right(g, 4, s->varsrow);
    wide(g, 5, gm_note("With UEFI firmware: boot entries, the boot order and Secure Boot keys stay from one start to the next in this file (made at the first start). Off: "
                       "every start begins with the firmware's own variables."));
    wide(g, 6, gm_note("Without a window (a background VM), vslop runs in its own process sandbox: once the guest runs, it cannot open other files or listen on new ports. "
                       "The VM window needs the desktop's own files and runs without that part; the VM's log says which."));

    g = page(s, PG_REMOTE, grid());
    MgrVnc x;
    memset(&x, 0, sizeof x);
    int on = vm->vnc[0] && mgr_vnc_parse(vm->vnc, &x);
    GtkWidget *vg = grid(), *cg = grid();
    s->vnc = gm_check("_VNC server on port", on);
    s->vncport = spin(1, 65535, 1, on ? x.port : 5901);
    wide(vg, 0, row_of(s->vnc, s->vncport, gm_label("viewers connect to 127.0.0.1 and this port"), NULL));
    s->vncall = gm_check("Allow _other computers (listens on every network; needs a password)", on && x.addr[0] && strncmp(x.addr, "127.", 4));
    wide(vg, 1, s->vncall);
    s->vncpw = gm_entry(on ? x.password : "", 0);
    s->vncpwrow = gm_file_row(s->vncpw, "Password file", "Text files", "*.txt", 0);
    gm_grid(vg, 2, "_Password file:", s->vncpwrow);
    wide(vg, 3, gm_note("The file's first line, 1-8 characters. VNC's password check is weak and nothing is encrypted: from another computer, prefer an SSH tunnel to 127.0.0.1."));
    wide(g, 0, frame("VNC (screen, keyboard and mouse from any VNC viewer)", vg));
    s->ctl = gm_check("Control _port (127.0.0.1):", vm->control_port != 0);
    s->ctlport = spin(1, 65535, 1, vm->control_port ? vm->control_port : 5555);
    s->ctltok = gm_entry(vm->control_token, 0);
    gtk_editable_set_editable(GTK_EDITABLE(s->ctltok), FALSE);
    wide(cg, 0, row_of(s->ctl, s->ctlport, NULL, NULL));
    GtkWidget *tr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(tr), s->ctltok, TRUE, TRUE, 0);
    s->ctlnew = button(tr, "Ne_w", G_CALLBACK(new_token), s->ctltok);
    gm_grid(cg, 1, "Token:", tr);
    if (!vm->control_token[0]) new_token(NULL, s->ctltok);
    wide(g, 1, frame("Control port (scripts: tools/vslop_ctl.py)", cg));
}

/* ------------------------------------------------------------ OK */
/* a disk taken out that the VM's snapshots hold: its layers merged or set
 * aside first. 1 = go on */
static int detach_disks(Set *s, const MgrVm *nv)
{
    static char sd[SNAP_DISKS][MGR_PATH];
    char sp[MGR_PATH], *b = NULL;
    GStatBuf st;
    gsize n = 0;
    const char *was[MGR_DISKS + 1], *now[MGR_DISKS + 1], *dir = s->it->dir;
    if (!mgr_join(dir, "snapshots.cfg", sp, sizeof sp) || g_stat(sp, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 512 * 1024 || !g_file_get_contents(sp, &b, &n, NULL)) return 1;
    int ns = mgr_snap_disks(b, n, sd, SNAP_DISKS), nw = mgr_rw_disks(&s->it->vm, was, MGR_DISKS + 1), nn = mgr_rw_disks(nv, now, MGR_DISKS + 1);
    g_free(b);
    for (int i = 0; i < nw; i++) {
        char f[MGR_PATH], f2[MGR_PATH];
        int kept = 0, snap = 0;
        if (!mgr_join(dir, was[i], f, sizeof f)) continue;
        for (int k = 0; k < nn && !kept; k++) kept = mgr_join(dir, now[k], f2, sizeof f2) && !strcmp(f, f2);
        for (int k = 0; k < ns && !snap && !kept; k++) snap = mgr_join(dir, sd[k], f2, sizeof f2) && !strcmp(f, f2);
        if (kept || !snap) continue;
        char *bn = gm_text(base_of(was[i]), 1), *t = g_strdup_printf("The disk %s is in this VM's snapshots.", bn);
        GtkWidget *d = gm_dialog(win(s), "Remove a disk", "OK"), *keep = gtk_radio_button_new_with_label(NULL,
            "Keep its snapshots, set aside: the disk stays as it was at its first snapshot"),
            *merge = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(keep), "Delete its snapshots: they are merged into the disk, which then holds what it has now");
        gtk_container_add(GTK_CONTAINER(content(d)), gm_label(t));
        gtk_container_add(GTK_CONTAINER(content(d)), keep);
        gtk_container_add(GTK_CONTAINER(content(d)), merge);
        gtk_container_add(GTK_CONTAINER(content(d)), gm_note("The other disks keep their snapshots either way. Merging can take a while for a large disk."));
        gtk_widget_show_all(d);
        int r = gm_dlg_run(d, "set-detach") == GTK_RESPONSE_OK, mg = gm_on(merge), code = -1;
        gtk_widget_destroy(d);
        if (r) {
            char *out = NULL;
            const char *a[] = { "-snapshot", dir, "detach-disk", f, mg ? "merge" : "keep", NULL };
            code = gm_job_run_dialog(win(s), "Remove a disk", mg ? "Merging the disk's snapshots into it..." : "Setting the disk's snapshots aside...", a, NULL, &out);
            if (code != 0) gm_say(win(s), GTK_MESSAGE_WARNING, "The disk was not removed: its snapshots could not be %s.\n\n%s", mg ? "merged" : "set aside",
                                  code == GM_JOB_CANCELLED ? "Cancelled (vslop snapshot VM repair finishes an interrupted merge)." : out && out[0] ? out : "vslop failed.");
            g_free(out);
        }
        g_free(bn); g_free(t);
        if (code != 0) return 0;
    }
    return 1;
}
static int uuid_ok(Set *s, const MgrVm *was, const char *uu)
{
    if (uu[0] && !mgr_uuid_ok(uu)) return bad(s, PG_SYSTEM, s->uuid, "SMBIOS UUID: xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx (hex digits), or empty.");
    const char *old = mgr_other_get(was, "uuid");
    if (!g_ascii_strcasecmp(old ? old : "", uu)) return 1;
    char tb[MGR_PATH], p[MGR_PATH], why[600], head[8];
    const char *tf = mgr_tpm_file(was, tb, sizeof tb);
    int ts = MGR_TPMS_NONE;
    if (tf && !mgr_join(s->it->dir, tf, p, sizeof p)) ts = MGR_TPMS_UNKNOWN;
    else if (tf && g_file_test(p, G_FILE_TEST_EXISTS)) {   /* its first bytes say whether it is sealed */
        FILE *f = g_file_test(p, G_FILE_TEST_IS_REGULAR) ? fopen(p, "rbe") : NULL;
        size_t n = f ? fread(head, 1, sizeof head, f) : 0;
        ts = mgr_tpm_state_of(f ? head : NULL, n);
        if (f) fclose(f);
    }
    MgrVm *nu = (MgrVm *)g_memdup2(was, sizeof *was);
    if (!mgr_other_set(nu, "uuid", uu[0] ? uu : NULL)) ts = MGR_TPMS_UNKNOWN;
    int ok = mgr_uuid_change_ok(was, nu, ts, why, sizeof why);
    g_free(nu);
    return ok ? 1 : bad(s, PG_SYSTEM, s->uuid, "The UUID cannot change now: %s.", why);
}
/* the window into v; 0 = said what is wrong */
static int store(Set *s, MgrVm *v)
{
    const MgrVm *was = &s->it->vm;
    char why[600], t[MGR_PATH], bvf[MGR_PATH] = "";
    v->ram_mb = (unsigned)spun(s->ram);
    v->cpus = spun(s->cpus);
    if (!mgr_mem_max_set(v, gm_get(s->memmax), why, sizeof why)) return bad(s, PG_SYSTEM, s->memmax, "%s", why);
    int os = gm_sel(s->os);
    if (os >= 0 && os < MGR_OS_N && (v->os[0] || os != mgr_os_index(""))) snprintf(v->os, sizeof v->os, "%s", mgr_os_ids[os]);
    const char *e = gm_get(s->note);
    if (strlen(e) >= sizeof v->desc || (e[0] && !mgr_value_ok(e))) return bad(s, PG_GENERAL, s->note, "Description: one line of text.");
    snprintf(v->desc, sizeof v->desc, "%s", e);
    if (!v->lbl.ro) {
        MgrLabels lb = v->lbl;
        if (!mgr_labels_set_group(&lb, gm_get(s->group), why, sizeof why)) return bad(s, PG_GENERAL, s->group, "Group: %s.", why);
        if (!mgr_tags_parse(gm_get(s->tags), &lb, why, sizeof why))
            return bad(s, PG_GENERAL, s->tags, "%s Separate tags with commas; at most %d, each up to %d bytes.", why, MGR_TAGS, MGR_TAG_MAX);
        v->lbl = lb;
    }
    v->bios[0] = 0;
    if (gm_sel(s->fw) == 1) {
        e = gm_get(s->ovmf);
        if (!e[0] || strlen(e) >= sizeof v->bios || !mgr_value_ok(e)) return bad(s, PG_SYSTEM, s->ovmf, "UEFI needs the OVMF.fd file.\n\n%s", GM_FW_HELP);
        snprintf(v->bios, sizeof v->bios, "%s", e);
    }
    v->hda[0] = v->cdrom[0] = 0;
    v->ndisk = 0;
    for (int i = 0; i < s->ndrv; i++) {
        if (s->drv[i].role == DR_HDA) snprintf(v->hda, sizeof v->hda, "%s", s->drv[i].d.file);
        else if (s->drv[i].role == DR_CD) snprintf(v->cdrom, sizeof v->cdrom, "%s", s->drv[i].d.file);
        else if (v->ndisk < MGR_DISKS) v->disk[v->ndisk++] = s->drv[i].d;
    }
    e = gm_get(s->boot);
    if (strlen(e) >= sizeof v->boot || (e[0] && !mgr_boot_ok(e))) return bad(s, PG_SYSTEM, s->boot, "Boot order: the letters a, c and d only.");
    snprintf(v->boot, sizeof v->boot, "%s", e);
    v->net[0] = 0;
    v->nnic = 0;
    for (int i = 0; i < s->nnic; i++) {
        if (!i) snprintf(v->net, sizeof v->net, "%s", s->nic[0]);
        else snprintf(v->nic[v->nnic++], sizeof v->nic[0], "%s", s->nic[i]);
    }
    v->nshare = 0;
    for (int i = 0; i < s->nshr; i++) if (mgr_share_format(&s->shr[i], v->share[v->nshare], MGR_PATH)) v->nshare++;
    v->usb = gm_on(s->usb);
    v->nested = gm_on(s->nested);
    char lim[16] = "", cpumax[16] = "";
    e = gm_get(s->limit);
    if (e[0]) {
        int n = mgd_cpu_num(e, 100);
        if (!n) return bad(s, PG_SYSTEM, s->limit, "CPU limit: 1 to 100 (percent of this computer's processors), or empty for none.");
        snprintf(lim, sizeof lim, "%d", n);
    }
    int cm = cpumax_value(s), had = 0, live = 0;
    e = mgr_other_get(was, "max-cpus");
    if (e) had = mgd_cpu_num(e, MGR_CPUS_MAX);
    if (cm != had) {   /* snapshots taken running load only with the old one */
        GmSnaps *l = g_new0(GmSnaps, 1);
        gm_snaps_load(s->it->dir, l);
        for (int i = 0; i < l->n; i++) live += l->s[i].state;
        g_free(l);
        if (live && !gm_ask(win(s), "Change", "This VM has %d snapshot%s taken while it ran. %s load%s only with \"CPUs can be changed while running\" as it is now: to go back "
                            "to one, set the box back first.\n\nChange it anyway?", live, live == 1 ? "" : "s", live == 1 ? "It" : "They", live == 1 ? "s" : "")) return 0;
    }
    if (cm) snprintf(cpumax, sizeof cpumax, "%d", cm);
    const char *ad = gm_get(s->adir);
    if (strlen(ad) >= MGR_PATH || (ad[0] && !mgr_value_ok(ad))) return bad(s, PG_SHARE, s->adir, "The folder for files from the guest: one line of text, or empty for the VM's vslop-transfer folder.");
    if (gm_on(s->tpm)) {
        e = gm_get(s->tpmfile);
        if (strlen(e) >= sizeof v->tpm || (e[0] && !mgr_value_ok(e))) return bad(s, PG_SECURITY, s->tpmfile, "The TPM's state file: a file name.");
        snprintf(v->tpm, sizeof v->tpm, "%s", !e[0] || !strcmp(e, "none") || !strcmp(e, "on") ? "tpm.state" : e);
    } else {   /* "none" where vslop would give it the default one */
        v->tpm[0] = 0;
        if (mgr_tpm_file(v, t, sizeof t)) snprintf(v->tpm, sizeof v->tpm, "none");
    }
    snprintf(v->kbd, sizeof v->kbd, "%s", gm_sel(s->kbd) == 1 ? "fi" : "us");
    v->control_port = 0;
    v->control_token[0] = 0;
    if (gm_on(s->ctl)) {
        v->control_port = spun(s->ctlport);
        if (strlen(gm_get(s->ctltok)) < MGR_TOKEN_MIN) new_token(NULL, s->ctltok);
        snprintf(v->control_token, sizeof v->control_token, "%s", gm_get(s->ctltok));
        if (strlen(v->control_token) < MGR_TOKEN_MIN) return bad(s, PG_REMOTE, s->ctlport, "No token could be made for the control port.");
    }
    v->vnc[0] = 0;
    if (gm_on(s->vnc)) {
        MgrVnc x;
        memset(&x, 0, sizeof x);
        x.port = spun(s->vncport);
        if (v->control_port == x.port) return bad(s, PG_REMOTE, s->vncport, "VNC and the control port need different ports.");
        if (gm_on(s->vncall)) snprintf(x.addr, sizeof x.addr, "0.0.0.0");
        if (strlen(gm_get(s->vncpw)) >= sizeof x.password) return bad(s, PG_REMOTE, s->vncpw, "VNC: the password file's path is too long.");
        snprintf(x.password, sizeof x.password, "%s", gm_get(s->vncpw));
        if (!mgr_vnc_ok(&x)) return bad(s, PG_REMOTE, s->vncpw, "Other computers may connect only with a password: choose a password file (its first line, 1-8 characters).");
        if (x.password[0] && (!mgr_join(s->it->dir, x.password, t, sizeof t) || !g_file_test(t, G_FILE_TEST_IS_REGULAR)))
            return bad(s, PG_REMOTE, s->vncpw, "The password file %s does not exist.", x.password);
        if (!mgr_vnc_format(&x, v->vnc, sizeof v->vnc) || !mgr_value_ok(v->vnc)) return bad(s, PG_REMOTE, s->vncpw, "VNC: the password file's path is too long.");
    }
    /* traces this window has no box for stay */
    GString *dbg = g_string_new(NULL);
    char **old = g_strsplit(was->debug, ",", -1);
    for (int i = 0; i < DBG_N; i++) if (gm_on(s->dbg[i])) g_string_append_printf(dbg, "%s%s", dbg->len ? "," : "", dbg_names[i]);
    for (int i = 0; old[i]; i++) {
        int known = !old[i][0];
        for (int k = 0; k < DBG_N; k++) known |= !strcmp(old[i], dbg_names[k]);
        if (!known) g_string_append_printf(dbg, "%s%s", dbg->len ? "," : "", old[i]);
    }
    g_strfreev(old);
    int fits = dbg->len < sizeof v->debug;
    if (fits) snprintf(v->debug, sizeof v->debug, "%s", dbg->str);
    g_string_free(dbg, TRUE);
    if (!fits) return bad(s, PG_GENERAL, NULL, "Too many debug traces.");
    e = gm_get(s->extra);
    if (strlen(e) >= sizeof v->extra) return bad(s, PG_GENERAL, s->extra, "The extra options are too long.");
    snprintf(v->extra, sizeof v->extra, "%s", e);
    if (!mgr_extra_ok(v->extra, why, sizeof why)) return bad(s, PG_GENERAL, s->extra, "%s", why);
    const char *uu = gm_get(s->uuid), *gt = gm_get(s->toolsfile), *bv = gm_get(s->vars);
    if (!uuid_ok(s, was, uu)) return 0;
    if (strlen(gt) >= MGR_PATH || (gt[0] && !mgr_value_ok(gt))) return bad(s, PG_STORAGE, s->toolsfile, "The guest tools disc: a file.");
    if (strlen(bv) >= MGR_PATH || (bv[0] && !mgr_value_ok(bv))) return bad(s, PG_SECURITY, s->vars, "The UEFI variables: a file name.");
    if (!v->bios[0] || !gm_on(s->keepvars)) bv = NULL;   /* only with UEFI firmware, and kept */
    else if (!bv[0]) bv = MGR_VARS_FILE;
    e = mgr_other_get(was, "bios-vars-from");
    if (bv && !(e && *e) && !gm_fw_one_image(v->bios) && !gm_fw_vars_for(v->bios, 0, bvf, sizeof bvf)) {   /* a code-only firmware: from its template */
        bvf[0] = 0;
        if (!mgr_other_get(was, "bios-vars") && !(mgr_join(s->it->dir, bv, t, sizeof t) && g_file_test(t, G_FILE_TEST_IS_REGULAR)))
            return bad(s, PG_SECURITY, s->vars, "This firmware (%s) has no UEFI variable store of its own, so vslop cannot make the file from it.\n\nUse the OVMF.fd that is one "
                       "file, or copy the OVMF_VARS file that belongs with this firmware into the VM's folder as %s.", base_of(v->bios), bv);
    }
    int std = gm_sel(s->vga) == 1, au = gm_on(s->audio);
    const char *mp = mgr_other_get(was, "mem-pages"), *rt = mgr_other_get(was, "rtc"), *di = mgr_other_get(was, "display"), *g3 = mgr_other_get(was, "gpu3d");
    if (!mgr_other_set(v, "vga", std ? "std" : mgr_other_get(was, "vga") ? "virtio" : NULL) ||
        !mgr_other_set(v, "display", gm_on(s->headless) ? "none" : is(di, "none") ? NULL : di) ||
        !mgr_other_set(v, "host-key", gm_sel(s->hostkey) <= 0 ? NULL : gm_sel(s->hostkey) < UI_HOSTKEY_NDEFS ? ui_hostkey_defs[gm_sel(s->hostkey)].opt : mgr_other_get(was, "host-key")) ||
        !mgr_other_set(v, "close", chosen(s->close, close_val, 3, mgr_other_get(was, "close"))) ||
        !mgr_other_set(v, "hd-bus", chosen(s->hdbus, hdbus_val, HDBUS_N, mgr_other_get(was, "hd-bus"))) ||
        !mgr_other_set(v, "on-crash", chosen(s->crash, crash_val, 3, mgr_other_get(was, "on-crash"))) ||
        !mgr_other_flag(v, "virtio-input", gm_on(s->vinput)) ||
        !mgr_other_set(v, "gpu3d", gm_on(s->gpu3d) ? "on" : is(g3, "on") ? NULL : g3) ||
        !mgr_other_set(v, "monitors", std ? NULL : mgr_monitors_value(gm_sel(s->mon))) ||
        !mgr_audio_set(v, au) || !mgr_mic_set(v, au, gm_on(s->mic)) ||
        !mgr_other_set(v, "mem-pages", !gm_on(s->pages) ? NULL : is(mp, "auto") ? "auto" : "large") ||
        !mgr_other_set(v, "rtc", gm_on(s->rtc) ? "local" : is(rt, "local") ? NULL : rt) ||
        !mgr_other_set(v, "hyperv", mgr_hyperv_value(mgr_other_get(was, "hyperv"), gm_on(s->hyperv))) ||
        !mgr_other_set(v, "x2apic", gm_on(s->x2apic) ? NULL : "off") ||
        !mgr_other_set(v, "agent-files", mgr_agent_files_value(mgr_other_get(was, "agent-files"), gm_on(s->afiles))) ||
        !mgr_other_set(v, "agent-dir", ad[0] ? ad : NULL) ||
        !mgr_other_set(v, "cpu-limit", lim[0] ? lim : NULL) ||
        !mgr_other_set(v, "max-cpus", cpumax[0] ? cpumax : NULL) ||
        !mgr_other_set(v, "uuid", uu[0] ? uu : NULL) ||
        (is(mgr_other_get(was, "tpm-protect"), "user") && !gm_on(s->tpmuser) && !mgr_other_set(v, "tpm-protect", NULL)) ||
        !mgr_other_set(v, "bios-vars", bv) || (bvf[0] && !mgr_other_set(v, "bios-vars-from", bvf)) ||
        !mgr_other_set(v, "guest-tools", gm_on(s->tools) ? gt : NULL)) {
        gm_say(win(s), GTK_MESSAGE_WARNING, "Too many other options in vm.cfg.");
        return 0;
    }
    return 1;
}
/* What the running VM wrote to vm.cfg itself while the window was open
 * (its memory, CPUs and CPU limit), unless the window changed it too */
static void take_live(Set *s, MgrVm *v)
{
    GmVm *f = (GmVm *)g_memdup2(s->it, sizeof *s->it);
    const MgrVm *was = &s->it->vm;
    if (gm_vm_running(s->it->dir) && gm_vm_load(f)) {
        const char *a = mgr_other_get(was, "cpu-limit"), *b = mgr_other_get(v, "cpu-limit");
        if (v->cpus == (was->cpus ? was->cpus : 1)) v->cpus = f->vm.cpus;
        if (!g_strcmp0(a, b)) mgr_other_set(v, "cpu-limit", mgr_other_get(&f->vm, "cpu-limit"));
        mgr_other_set(v, "mem-now", mgr_other_get(v, "mem-max") ? mgr_other_get(&f->vm, "mem-now") : NULL);
    }
    g_free(f);
}
static int save(Set *s)
{
    char err[400] = "";
    MgrVm *v = (MgrVm *)g_memdup2(&s->it->vm, sizeof s->it->vm);   /* the name, the USB devices and every other line stay */
    int ok = store(s, v) && detach_disks(s, v);
    if (ok) {
        take_live(s, v);
        ok = gm_vm_save(s->it->dir, v, err, sizeof err);
        if (!ok) gm_say(win(s), GTK_MESSAGE_ERROR, "Cannot save: %s", err);
    }
    g_free(v);
    return ok;
}

void gm_do_settings(const GmVm *sel)
{
    Set *s = g_new0(Set, 1);
    s->it = (GmVm *)g_memdup2(sel, sizeof *sel);
    if (!gm_vm_load(s->it)) { gm_say(GTK_WINDOW(gm_main), GTK_MESSAGE_WARNING, "%s", s->it->err); g_free(s->it); g_free(s); return; }
    if (!sel->running && sel->saved &&
        !gm_ask(GTK_WINDOW(gm_main), "Settings", "This VM has a saved state, taken with its settings as they are. A changed setting can keep it from resuming (the VM then stops as "
                "crashed, and Reset starts it fresh).\n\nChange the settings anyway?")) { g_free(s->it); g_free(s); return; }
    const MgrVm *vm = &s->it->vm;
    char *t = g_strdup_printf("Settings: %s", gm_vm_name(s->it)), *title = gm_text(t, 1);
    s->d = gm_dialog(GTK_WINDOW(gm_main), title, "OK");
    g_free(t); g_free(title);
    GtkWidget *h = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12), *ls = gtk_scrolled_window_new(NULL, NULL);
    s->list = gtk_list_box_new();
    s->stack = gtk_stack_new();
    for (int i = 0; i < PG_N; i++) {
        GtkWidget *r = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_container_set_border_width(GTK_CONTAINER(r), 7);
        gtk_box_pack_start(GTK_BOX(r), gm_icon_new(pages[i].icon, 20), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(r), gm_label(pages[i].name), FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(s->list), r);
    }
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(ls), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(ls), GTK_SHADOW_IN);
    gtk_widget_set_size_request(ls, 170, -1);
    gtk_container_add(GTK_CONTAINER(ls), s->list);
    build_general(s, vm);
    build_system(s, vm);
    build_display(s, vm);
    build_storage(s, vm);
    build_net_share(s, vm);
    build_rest(s, vm);
    gtk_box_pack_start(GTK_BOX(h), ls, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(h), s->stack, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(content(s->d)), h, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(content(s->d)), gm_note("Changes take effect at the next start."), FALSE, FALSE, 0);
    GtkWidget *ch[] = { s->fw, s->os, s->vga }, *tg[] = { s->keepvars, s->tpm, s->tools, s->afiles, s->audio, s->vnc, s->ctl, s->cpumax };
    for (size_t i = 0; i < G_N_ELEMENTS(ch); i++) g_signal_connect(ch[i], "changed", G_CALLBACK(on_change), s);
    for (size_t i = 0; i < G_N_ELEMENTS(tg); i++) g_signal_connect(tg[i], "toggled", G_CALLBACK(on_change), s);
    g_signal_connect(s->cpus, "value-changed", G_CALLBACK(on_change), s);
    g_signal_connect(s->list, "row-selected", G_CALLBACK(on_page), s);
    drives_show(s);
    nics_show(s);
    shares_show(s);
    enable(s);
    const struct { const char *n; GtkWidget *w; } keep[] = { { "list", s->list }, { "note", s->note }, { "group", s->group }, { "tags", s->tags }, { "ram", s->ram },
        { "memmax", s->memmax }, { "cpus", s->cpus }, { "limit", s->limit }, { "boot", s->boot }, { "uuid", s->uuid }, { "vnc", s->vnc }, { "vncall", s->vncall },
        { "ctl", s->ctl }, { "ctlport", s->ctlport }, { "vncport", s->vncport }, { "dnew", s->dnew }, { "nadd", s->nadd }, { "sadd", s->sadd }, { "audio", s->audio },
        { "dsize", s->dsize }, { "disks", s->disks }, { "ddel", s->ddel }, { "extra", s->extra } };
    for (size_t i = 0; i < G_N_ELEMENTS(keep); i++) g_object_set_data(G_OBJECT(s->d), keep[i].n, keep[i].w);
    gtk_window_set_default_size(GTK_WINDOW(s->d), 840, 640);
    gtk_widget_show_all(s->d);
    set_page(s, PG_GENERAL);
    int ok = 0;
    while (!ok && gm_dlg_run(s->d, "settings") == GTK_RESPONSE_OK) ok = save(s);
    if (!gtk_widget_get_parent(s->tpmuser)) g_object_unref(s->tpmuser);
    gtk_widget_destroy(s->d);
    if (ok) {
        if (gm_vm_running(s->it->dir)) gm_say(GTK_WINDOW(gm_main), GTK_MESSAGE_INFO, "Saved. The VM is running: the changes take effect at its next start.");
        gm_refresh(NULL);
    }
    g_free(s->it);
    g_free(s);
}
