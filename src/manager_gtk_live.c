/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_gtk_live.c - the Linux manager's windows that change a running
 * VM (see manager_gtk.h): CPUs... and Memory..., with the layout and texts
 * of the Windows ones (src/live_dlg_win.h, live_cpu_win.h, live_mem_win.h):
 * a slider per value, what it is now and what was chosen beside each, why
 * one cannot change under it. Also a disk's Size..., which works on a
 * stopped VM too. The control socket's words are docs/CONTROL_API.md's.
 *
 * The VM is asked in a thread every second; its answers are checked by the
 * shared parsers (manager_cpu.h, manager_mem.h, manager_disk.h) and shown
 * as text only. vslop writes a changed value to vm.cfg itself.
 */
#include "manager_gtk.h"
#include "manager_cpu.h"
#include "manager_disk.h"
#include "manager_mem.h"
#include <fcntl.h>
#include <sys/stat.h>

#define ROWS 2
#define WAIT_S 10   /* a guest gets 3 s to give a CPU back */
typedef struct { int min, max, step, now, asked, can, aux; char why[300], note[200]; } Row;
typedef struct {
    GmVm v;
    int mem, nrow;                /* the Memory window; its rows */
    /* the worker's while busy */
    int job[ROWS], jobs, result;  /* values to apply, to which rows; 1 taken, 0 refused, -1 nothing applied */
    Row got[ROWS];
    int have;
    char err[400], msg[700];
    /* the window's */
    Row r[ROWS];
    int busy, again, gone, closing, touched[ROWS], filling, shown, applied;
    GtkWidget *d, *scale[ROWS], *lnow[ROWS], *lnew[ROWS], *below[ROWS], *status, *apply;
} Live;

/* ------------------------------------------------------------ the VM's side (worker) */
static int read_cpu(Live *l)
{
    char t[2048], e[300] = "";
    MgdCpu c;
    Row *r = l->got;
    memset(r, 0, sizeof l->got);
    if (gm_ctl(&l->v, "cpu", WAIT_S, t, sizeof t, e, sizeof e) <= 0) return snprintf(l->err, sizeof l->err, "%s", e), 0;
    if (!mgd_cpu_parse(t, &c)) return snprintf(l->err, sizeof l->err, "The VM's answer about its CPUs makes no sense."), 0;
    r[0].min = 1; r[0].max = c.max; r[0].step = 1;
    r[0].now = c.count; r[0].asked = c.asked; r[0].can = c.change;
    if (strstr(c.why, "is fixed"))
        snprintf(r[0].why, sizeof r[0].why, "Fixed while this VM runs. For a Linux guest: shut it down and tick \"CPUs can be changed while running\" in Settings > System.");
    else snprintf(r[0].why, sizeof r[0].why, "Not now: %.200s.", c.why);
    if (c.refused) snprintf(r[0].note, sizeof r[0].note, "the guest refused to give one up. The next reset or start has the new number.");
    r[1].min = 1; r[1].max = 100; r[1].step = 1;
    r[1].now = r[1].asked = c.limit ? c.limit : 100;
    r[1].can = 1;
    r[1].aux = c.host;
    return 1;
}
static int read_mem(Live *l)
{
    char t[1400], e[300] = "";
    MgrMem m;
    Row *r = l->got;
    memset(r, 0, sizeof l->got);
    if (gm_ctl(&l->v, "memory", WAIT_S, t, sizeof t, e, sizeof e) <= 0) return snprintf(l->err, sizeof l->err, "%s", e), 0;
    if (!mgr_mem_parse(t, &m) || m.max > MGR_MEM_MAX) return snprintf(l->err, sizeof l->err, "The VM's answer about its memory makes no sense."), 0;
    r->min = (int)m.start; r->max = (int)m.max; r->step = m.step && m.step <= MGR_MEM_MAX ? (int)m.step : 1;
    r->now = (int)m.now; r->asked = (int)m.asked;
    r->can = !m.why[0];
    if (strstr(m.why, "without a maximum"))
        snprintf(r->why, sizeof r->why, "Fixed while this VM runs. To change that: shut it down and set how far its memory \"can grow to\" in Settings > System.");
    else snprintf(r->why, sizeof r->why, "Not now: %.220s.", m.why);
    if (strstr(t, " note: the host had no memory")) snprintf(r->note, sizeof r->note, "This PC had no memory free for the last growth: the size before is asked for again.");
    return 1;
}
static void live_work(gpointer u)
{
    Live *l = (Live *)u;
    l->result = -1;
    l->err[0] = 0;
    if (l->jobs) l->msg[0] = 0;   /* a plain read keeps what the last change said */
    for (int i = 0; i < l->nrow; i++) {
        char c[40], t[1400], e[500] = "";
        if (!(l->jobs >> i & 1)) continue;
        if (l->mem) snprintf(c, sizeof c, "memory set %d", l->job[i]);
        else if (!i) snprintf(c, sizeof c, "cpu count %d", l->job[i]);
        else if (l->job[i] < 100) snprintf(c, sizeof c, "cpu limit %d", l->job[i]);
        else snprintf(c, sizeof c, "cpu limit off");
        int ok = gm_ctl(&l->v, c, WAIT_S, t, sizeof t, e, sizeof e) > 0;
        if (!ok) snprintf(l->msg, sizeof l->msg, "%s", e[0] ? e : "The VM did not answer.");
        else if (strstr(t, "could not be changed")) snprintf(l->msg, sizeof l->msg, "Changed, but vm.cfg could not be written: the next start has the old value.");
        l->result = ok && l->result != 0;
        if (!ok) break;
    }
    l->have = l->mem ? read_mem(l) : read_cpu(l);
}

/* ------------------------------------------------------------ the window */
static void row_text(const Live *l, int i, int v, int below, char *out, size_t n)
{
    const Row *r = &l->r[i];
    if (l->mem) {
        if (!below && v < 1024) snprintf(out, n, "%d MB", v);
        else if (!below) snprintf(out, n, "%d MB (%.1f GB)", v, v / 1024.0);
        else snprintf(out, n, "From what the VM started with to its maximum. The guest's driver gives memory back only when it can do without it.");
    } else if (!i) {
        if (!below) snprintf(out, n, "%d CPU%s", v, v == 1 ? "" : "s");
        else snprintf(out, n, "For Linux guests: Windows takes no change while it runs. An added CPU has to be switched on in the guest; the guest tools do that.");
    } else if (!below) {
        if (v >= 100) snprintf(out, n, "No limit"); else snprintf(out, n, "%d%%", v);
    } else {
        int m = v * r->aux * 10;   /* thousandths of a processor; at least a tenth, as core/cpu_throttle.h */
        if (m < 100) m = 100;
        if (!r->aux) snprintf(out, n, "Percent of all of this PC's processors together. Works with every guest.");
        else if (v >= 100) snprintf(out, n, "No limit: up to all of this PC's %d processors. Works with every guest.", r->aux);
        else snprintf(out, n, "%d%% = %d.%d of this PC's %d processors. Works with every guest.", v, m / 1000, m % 1000 / 100, r->aux);
    }
}
static int value(const Live *l, int i) { return l->r[i].min + (int)(gtk_range_get_value(GTK_RANGE(l->scale[i])) + 0.5) * l->r[i].step; }
static int changed(const Live *l)
{
    int c = 0;
    for (int i = 0; l->shown && i < l->nrow; i++) if (l->r[i].can && l->touched[i] && value(l, i) != l->r[i].asked) c |= 1 << i;
    return c;
}
static void label(GtkWidget *w, const char *t)
{
    char *c = gm_text(t, 1);
    if (strcmp(gtk_label_get_text(GTK_LABEL(w)), c)) gtk_label_set_text(GTK_LABEL(w), c);
    g_free(c);
}
/* while a change is on its way, msg belongs to the worker and is not read */
static void live_show(Live *l)
{
    char t[400], u[440], st[800] = "";
    int sent = l->busy && l->jobs;
    for (int i = 0; l->shown && i < l->nrow; i++) {
        const Row *r = &l->r[i];
        row_text(l, i, r->now, 0, t, sizeof t);
        snprintf(u, sizeof u, "Now: %s", t);
        label(l->lnow[i], u);
        row_text(l, i, value(l, i), 0, t, sizeof t);
        snprintf(u, sizeof u, "New: %s", t);
        label(l->lnew[i], r->can ? u : "");
        row_text(l, i, value(l, i), 1, t, sizeof t);
        label(l->below[i], r->can ? t : r->why);
        int want = sent && (l->jobs >> i & 1) ? l->job[i] : r->asked;
        if (want != r->now && !st[0]) {
            char w[100];
            row_text(l, i, r->now, 0, t, sizeof t);
            row_text(l, i, want, 0, w, sizeof w);
            snprintf(st, sizeof st, "%.100s now, %.90s asked for: %s", t, w, r->note[0] ? r->note : "waiting for the guest");
        } else if (r->note[0] && !st[0]) snprintf(st, sizeof st, "%s", r->note);
    }
    if (!sent && l->msg[0]) snprintf(st, sizeof st, "%s", l->msg);
    else if (!l->busy && l->err[0]) snprintf(st, sizeof st, "%s", l->err);
    else if (!l->shown || (sent && !st[0])) snprintf(st, sizeof st, "Asking the VM...");
    else if (!st[0] && l->applied) snprintf(st, sizeof st, "Done.");
    label(l->status, st);
    gtk_widget_set_sensitive(l->apply, !sent && changed(l));
}
static void live_done(gpointer u);
static void live_go(Live *l, int jobs)
{
    if (l->busy) { l->again |= jobs; return; }
    l->jobs = jobs;
    for (int i = 0; i < l->nrow; i++) if (jobs >> i & 1) l->job[i] = value(l, i);
    l->busy = 1;
    if (jobs) l->applied = 0;
    gm_task(live_work, live_done, l);
}
static void live_done(gpointer u)
{
    Live *l = (Live *)u;
    l->busy = 0;
    if (l->gone) { g_free(l); return; }
    if (l->result == 1) {
        l->applied = 1;
        for (int i = 0; i < l->nrow; i++) if ((l->jobs >> i & 1) && value(l, i) == l->job[i]) l->touched[i] = 0;   /* one moved meanwhile stays */
        if (l->closing && !l->msg[0]) { gtk_dialog_response(GTK_DIALOG(l->d), GTK_RESPONSE_CANCEL); return; }
    }
    if (l->result >= 0) l->closing = 0;
    if (l->have) {
        memcpy(l->r, l->got, sizeof l->r);
        l->filling = 1;
        for (int i = 0; i < l->nrow; i++) {
            const Row *r = &l->r[i];
            int n = r->step > 0 && r->max > r->min ? (r->max - r->min) / r->step : 0;
            double at = l->touched[i] ? gtk_range_get_value(GTK_RANGE(l->scale[i])) : r->step > 0 ? (r->asked - r->min) / r->step : 0;
            gtk_range_set_range(GTK_RANGE(l->scale[i]), 0, n ? n : 1);
            gtk_range_set_value(GTK_RANGE(l->scale[i]), at);
            gtk_widget_set_sensitive(l->scale[i], r->can && n);
        }
        l->filling = 0;
        l->shown = 1;
    }
    int again = l->again;
    l->again = 0;
    live_show(l);
    if (again) live_go(l, again);
}
static gboolean live_tick(gpointer u) { Live *l = (Live *)u; if (!l->busy) live_go(l, 0); return TRUE; }
static void live_moved(GtkRange *g, gpointer u)
{
    Live *l = (Live *)u;
    if (l->filling) return;
    for (int i = 0; i < l->nrow; i++) if (GTK_WIDGET(g) == l->scale[i]) l->touched[i] = 1;
    if (!(l->busy && l->jobs)) l->msg[0] = 0;
    l->applied = 0;
    live_show(l);
}
static void live_apply(GtkWidget *b, gpointer u) { Live *l = (Live *)u; int c = changed(l); (void)b; if (c) { live_go(l, c); live_show(l); } }
static void live_response(GtkDialog *d, int r, gpointer u)   /* OK with a change: applied first, then the window closes */
{
    Live *l = (Live *)u;
    int c = changed(l);
    if (r != GTK_RESPONSE_OK || !c) return;
    g_signal_stop_emission_by_name(d, "response");
    l->closing = 1;
    live_go(l, c);
    live_show(l);
}
void gm_do_live(const GmVm *v, int mem)
{
    static const char *const names[2][ROWS] = { { "_CPUs:", "CPU _limit:" }, { "_Memory:", NULL } };
    Live *l = g_new0(Live, 1);
    l->v = *v;
    l->mem = mem;
    l->nrow = mem ? 1 : 2;
    l->d = gm_dialog(GTK_WINDOW(gm_main), mem ? "Memory of the running VM" : "CPUs of the running VM", "OK");
    GtkWidget *g = gtk_grid_new(), *box = gtk_dialog_get_content_area(GTK_DIALOG(l->d));
    gtk_grid_set_column_spacing(GTK_GRID(g), 12);
    gtk_grid_set_row_spacing(GTK_GRID(g), 4);
    for (int i = 0; i < l->nrow; i++) {
        GtkWidget *n = gtk_label_new_with_mnemonic(names[mem != 0][i]);
        l->scale[i] = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, 1);
        gtk_scale_set_draw_value(GTK_SCALE(l->scale[i]), FALSE);
        gtk_range_set_round_digits(GTK_RANGE(l->scale[i]), 0);
        gtk_widget_set_hexpand(l->scale[i], TRUE);
        gtk_widget_set_sensitive(l->scale[i], FALSE);
        gtk_label_set_mnemonic_widget(GTK_LABEL(n), l->scale[i]);
        gtk_label_set_xalign(GTK_LABEL(n), 0);
        l->lnow[i] = gm_label("");
        l->lnew[i] = gm_label("");
        gtk_label_set_width_chars(GTK_LABEL(l->lnow[i]), 22);
        l->below[i] = gm_note("");
        gtk_label_set_max_width_chars(GTK_LABEL(l->below[i]), 70);
        gtk_grid_attach(GTK_GRID(g), n, 0, i * 3, 1, 1);
        gtk_grid_attach(GTK_GRID(g), l->scale[i], 1, i * 3, 2, 1);
        gtk_grid_attach(GTK_GRID(g), l->lnow[i], 1, i * 3 + 1, 1, 1);
        gtk_grid_attach(GTK_GRID(g), l->lnew[i], 2, i * 3 + 1, 1, 1);
        gtk_grid_attach(GTK_GRID(g), l->below[i], 1, i * 3 + 2, 2, 1);
        gtk_widget_set_margin_bottom(l->below[i], 10);
        g_signal_connect(l->scale[i], "value-changed", G_CALLBACK(live_moved), l);
    }
    l->status = gm_label("");
    gtk_label_set_line_wrap(GTK_LABEL(l->status), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(l->status), 70);
    l->apply = gtk_button_new_with_mnemonic("_Apply");   /* no response of its own: the window stays */
    gtk_widget_set_halign(l->apply, GTK_ALIGN_START);
    gtk_container_add(GTK_CONTAINER(box), g);
    gtk_container_add(GTK_CONTAINER(box), l->status);
    gtk_container_add(GTK_CONTAINER(box), l->apply);
    g_signal_connect(l->apply, "clicked", G_CALLBACK(live_apply), l);
    g_signal_connect(l->d, "response", G_CALLBACK(live_response), l);
    g_object_set_data(G_OBJECT(l->d), "scale0", l->scale[0]);
    g_object_set_data(G_OBJECT(l->d), "scale1", l->scale[1]);
    g_object_set_data(G_OBJECT(l->d), "apply", l->apply);
    g_object_set_data(G_OBJECT(l->d), "status", l->status);
    gtk_window_set_default_size(GTK_WINDOW(l->d), 620, -1);
    gtk_widget_show_all(l->d);
    live_show(l);
    live_go(l, 0);
    guint t = g_timeout_add(1000, live_tick, l);
    gm_dlg_run(l->d, mem ? "live-memory" : "live-cpus");
    g_source_remove(t);
    gtk_widget_destroy(l->d);
    if (l->busy) l->gone = 1;   /* live_done() frees it */
    else g_free(l);
    gm_refresh(NULL);           /* vslop wrote the new values to vm.cfg */
}

/* ------------------------------------------------------------ Size... */
/* An image's size as the guest sees it: a VDI's header says it, a raw
 * image is its file. 0 = not known here (VHD, VHDX: vslop checks) */
static unsigned long long disk_bytes(const char *path)
{
    unsigned char b[0x180];
    unsigned long long v = 0;
    struct stat st;
    const char *dot = strrchr(path, '.');
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);   /* O_NONBLOCK: a FIFO does not hold us up */
    if (fd < 0) return 0;
    FILE *f = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) ? fdopen(fd, "rb") : NULL;
    if (!f) { close(fd); return 0; }
    size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    if (n == sizeof b && b[0x40] == 0x7F && b[0x41] == 0x10 && b[0x42] == 0xDA && b[0x43] == 0xBE) {
        for (int k = 7; k >= 0; k--) v = v << 8 | b[0x170 + k];
        return v;
    }
    return dot && !g_ascii_strncasecmp(dot, ".vhd", 4) ? 0 : (unsigned long long)st.st_size;
}
static unsigned size_ask(GtkWindow *parent, const char *name, unsigned long long now)
{
    unsigned gb = 0;
    GtkWidget *d = gm_dialog(parent, "Disk size", "Resize"), *box = gtk_dialog_get_content_area(GTK_DIALOG(d)), *g = gtk_grid_new();
    char *t = now ? g_strdup_printf("%s: %.1f GB now.", name, (double)now / (1024.0 * 1024 * 1024)) : g_strdup(name), *c = gm_text(t, 1);
    unsigned long long n1 = (now >> 30) + 1, sug = n1 + n1 / 2;
    GtkWidget *sp = gtk_spin_button_new_with_range(1, 16384, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(sp), (double)sug);
    gtk_grid_set_column_spacing(GTK_GRID(g), 10);
    gtk_container_add(GTK_CONTAINER(box), gm_label(c));
    gm_grid(g, 0, "_New size (GB):", sp);
    gtk_container_add(GTK_CONTAINER(box), g);
    gtk_container_add(GTK_CONTAINER(box), gm_note("Only larger. The guest then extends its partition (Disk Management, or growpart and resize2fs in Linux)."));
    g_object_set_data(G_OBJECT(d), "gb", sp);
    gtk_widget_show_all(d);
    while (!gb && gm_dlg_run(d, "disk-size") == GTK_RESPONSE_OK) {
        gtk_spin_button_update(GTK_SPIN_BUTTON(sp));
        gb = (unsigned)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(sp));
        if (((unsigned long long)gb << 30) <= now) { gb = 0; gm_say(GTK_WINDOW(d), GTK_MESSAGE_WARNING, "Give a size larger than now, at most 16384 GB."); }
    }
    gtk_widget_destroy(d);
    g_free(t); g_free(c);
    return gb;
}
typedef struct { GmVm v; char cmd[64], reply[4096], err[1400]; int k, done; } Ask;
static void ask_work(gpointer u) { Ask *a = (Ask *)u; a->k = gm_ctl(&a->v, a->cmd, 30, a->reply, sizeof a->reply, a->err, sizeof a->err); }
static void ask_done(gpointer u) { ((Ask *)u)->done = 1; }
/* waits for the running VM's answer with the window greyed; the UI goes on */
static void ask_wait(GtkWindow *parent, Ask *a)
{
    a->done = 0;
    gtk_widget_set_sensitive(GTK_WIDGET(parent), FALSE);
    gm_task(ask_work, ask_done, a);
    while (!a->done) gtk_main_iteration();
    gtk_widget_set_sensitive(GTK_WIDGET(parent), TRUE);
}
void gm_do_disk_size(GtkWindow *parent, const GmVm *v, const char *file)
{
    char full[MGR_PATH], arg[16], what[80], *out = NULL;
    if (gm_vm_running(v->dir)) {   /* by the VM itself */
        Ask *a = g_new0(Ask, 1);
        MgdGrow g[MGD_GROW_MAX];
        a->v = *v;
        snprintf(a->cmd, sizeof a->cmd, "disk list");
        ask_wait(parent, a);
        int n = a->k > 0 ? mgd_grow_parse(a->reply, g, MGD_GROW_MAX) : 0, k = mgd_grow_find(g, n, file);
        if (a->k <= 0) gm_say(parent, GTK_MESSAGE_INFO, "%s", a->err);
        else if (k == -2) gm_say(parent, GTK_MESSAGE_INFO, "Two of the running VM's disks have this file name: shut it down to change the size.");
        else if (k < 0) gm_say(parent, GTK_MESSAGE_INFO, "The running VM does not have this disk yet: it gets it at its next start.");
        else if (!g[k].grow) gm_say(parent, GTK_MESSAGE_INFO, "%s: %s.", g[k].name, g[k].why[0] ? g[k].why : "its size cannot change while the VM runs");
        else {
            unsigned gb = size_ask(parent, g[k].name, g[k].mb << 20);
            if (gb) {
                snprintf(a->cmd, sizeof a->cmd, "disk grow %s %uG", g[k].id, gb);
                ask_wait(parent, a);
                gm_say(parent, a->k > 0 ? GTK_MESSAGE_INFO : GTK_MESSAGE_WARNING, "%s", a->k > 0 ? a->reply : a->err);
            }
        }
        g_free(a);
        return;
    }
    if (!mgr_join(v->dir, file, full, sizeof full)) { gm_say(parent, GTK_MESSAGE_ERROR, "The path is too long."); return; }
    if (!g_file_test(full, G_FILE_TEST_IS_REGULAR)) { gm_say(parent, GTK_MESSAGE_WARNING, "%s does not exist.", full); return; }
    unsigned gb = size_ask(parent, strrchr(full, '/') + 1, disk_bytes(full));
    if (!gb) return;
    snprintf(arg, sizeof arg, "%uG", gb);
    snprintf(what, sizeof what, "Making the disk larger (%u GB)...", gb);
    const char *args[] = { "-resize", full, arg, NULL };
    int code = gm_job_run_dialog(parent, "Disk size", what, args, NULL, &out);
    char *t = gm_tidy(out ? out : "");
    if (code == GM_JOB_CANCELLED) gm_say(parent, GTK_MESSAGE_INFO, "Stopped. The disk is whole, at its old size or the new one; Size... again finishes the change.");
    else gm_say(parent, code == 0 ? GTK_MESSAGE_INFO : GTK_MESSAGE_WARNING, "%s", t[0] ? t : code == 0 ? "Done." : "vslop -resize failed.");
    g_free(t); g_free(out);
}
