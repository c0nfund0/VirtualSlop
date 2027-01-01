/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_gtk_job.c - the Linux manager's work away from the UI thread (see
 * manager_gtk.h): vslop as a child process, its output read as it comes,
 * its "(N%)" shown as a progress bar; and gm_task(), a function in a thread.
 *
 * The child's output is untrusted text (it names files and quotes guests):
 * bounded (the last GM_OUT_MAX bytes are kept) and cleaned by gm_text().
 * Cancel ends the child at once, as the Windows manager does; what it left
 * (a hidden ".NAME.clone" folder ...) is removed by whoever started it.
 */
#include "manager_gtk.h"

#define GM_OUT_MAX 32768

struct GmJob {
    GSubprocess *p;
    GInputStream *in;
    char buf[4096];
    GString *out, *cur;           /* all of it; the line being read */
    GmJobLine line;
    GmJobDone done;
    gpointer u;
    int cancelled;
};
static int g_jobs;
int gm_jobs_running(void) { return g_jobs; }

/* the last "N%" of a line, -1 if it has none */
static int line_pct(const char *s)
{
    int pct = -1;
    for (const char *p = strchr(s, '%'); p; p = strchr(p + 1, '%')) {
        const char *q = p;
        while (q > s && g_ascii_isdigit(q[-1])) q--;
        if (q < p && p - q <= 3) { int v = atoi(q); if (v <= 100) pct = v; }
    }
    return pct;
}
static void job_text(GmJob *j, const char *b, gssize n)
{
    for (gssize i = 0; i < n; i++) {
        if (b[i] != '\n' && b[i] != '\r') { if (j->cur->len < 2000 && b[i]) g_string_append_c(j->cur, b[i]); continue; }
        if (!j->cur->len) continue;
        int pct = line_pct(j->cur->str);
        /* progress lines are shown, not kept: the answer is the rest */
        if (pct < 0 || pct == 100) { g_string_append(j->out, j->cur->str); g_string_append_c(j->out, '\n'); }
        if (j->out->len > GM_OUT_MAX) g_string_erase(j->out, 0, (gssize)(j->out->len - GM_OUT_MAX));
        if (j->line) { char *t = gm_tidy(j->cur->str); j->line(t, pct, j->u); g_free(t); }
        g_string_truncate(j->cur, 0);
    }
}
static void job_end(GObject *o, GAsyncResult *r, gpointer u)
{
    GmJob *j = (GmJob *)u;
    g_subprocess_wait_finish(G_SUBPROCESS(o), r, NULL);
    int code = j->cancelled ? GM_JOB_CANCELLED : g_subprocess_get_if_exited(j->p) ? g_subprocess_get_exit_status(j->p) : 128;
    g_jobs--;
    if (j->done) j->done(code, j->out->str, j->u);
    g_object_unref(j->p);
    g_string_free(j->out, TRUE);
    g_string_free(j->cur, TRUE);
    g_free(j);
}
static void job_read(GObject *o, GAsyncResult *r, gpointer u)
{
    GmJob *j = (GmJob *)u;
    gssize n = g_input_stream_read_finish(G_INPUT_STREAM(o), r, NULL);
    if (n > 0) {
        job_text(j, j->buf, n);
        g_input_stream_read_async(j->in, j->buf, sizeof j->buf, G_PRIORITY_DEFAULT, NULL, job_read, j);
        return;
    }
    job_text(j, "\n", 1);
    g_subprocess_wait_async(j->p, NULL, job_end, j);
}
GmJob *gm_job_start(const char *const *args, GmJobLine line, GmJobDone done, gpointer u)
{
    const char *argv[32];
    int n = 0;
    GError *e = NULL;
    argv[n++] = gm_env.vslop;
    while (args[n - 1] && n < 31) { argv[n] = args[n - 1]; n++; }
    argv[n] = NULL;
    GSubprocess *p = gm_env.vslop[0] ? g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE, &e) : NULL;
    if (!p) {
        char *m = g_strdup_printf("vslop cannot be run: %s", e ? e->message : gm_env.vslop_why);
        g_clear_error(&e);
        if (done) done(GM_JOB_FAILED, m, u);
        g_free(m);
        return NULL;
    }
    GmJob *j = g_new0(GmJob, 1);
    j->p = p;
    j->in = g_subprocess_get_stdout_pipe(p);
    j->out = g_string_new(NULL);
    j->cur = g_string_new(NULL);
    j->line = line; j->done = done; j->u = u;
    g_jobs++;
    g_input_stream_read_async(j->in, j->buf, sizeof j->buf, G_PRIORITY_DEFAULT, NULL, job_read, j);
    return j;
}
void gm_job_cancel(GmJob *j)
{
    if (!j || j->cancelled) return;
    j->cancelled = 1;
    g_subprocess_force_exit(j->p);
}

/* ------------------------------------------------------------ the progress window */
typedef struct { GtkWidget *d, *bar, *text; GmJob *job; const char *ask; int code, over; char *out; guint pulse; } GmPd;
static gboolean pd_pulse(gpointer u) { gtk_progress_bar_pulse(GTK_PROGRESS_BAR(((GmPd *)u)->bar)); return TRUE; }
static void pd_line(const char *line, int pct, gpointer u)
{
    GmPd *p = (GmPd *)u;
    gtk_label_set_text(GTK_LABEL(p->text), line);
    if (pct < 0) return;
    if (p->pulse) { g_source_remove(p->pulse); p->pulse = 0; }
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(p->bar), pct / 100.0);
}
static void pd_done(int code, const char *out, gpointer u)
{
    GmPd *p = (GmPd *)u;
    p->job = NULL;
    p->over = 1;
    p->code = code;
    p->out = gm_tidy(out);
    if (p->d) gtk_dialog_response(GTK_DIALOG(p->d), GTK_RESPONSE_OK);
}
int gm_job_run_dialog(GtkWindow *parent, const char *title, const char *what, const char *const *args, const char *cancel_ask, char **out)
{
    GmPd p;
    memset(&p, 0, sizeof p);
    p.ask = cancel_ask;
    p.d = gtk_dialog_new_with_buttons(title, parent, GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, "_Cancel", GTK_RESPONSE_CANCEL, NULL);
    gtk_window_set_default_size(GTK_WINDOW(p.d), 460, -1);
    GtkWidget *box = gtk_dialog_get_content_area(GTK_DIALOG(p.d));
    gtk_container_set_border_width(GTK_CONTAINER(box), 12);
    gtk_box_set_spacing(GTK_BOX(box), 10);
    p.text = gm_label(what);
    gtk_label_set_ellipsize(GTK_LABEL(p.text), PANGO_ELLIPSIZE_MIDDLE);
    p.bar = gtk_progress_bar_new();
    gtk_container_add(GTK_CONTAINER(box), p.text);
    gtk_container_add(GTK_CONTAINER(box), p.bar);
    p.pulse = g_timeout_add(120, pd_pulse, &p);
    p.job = gm_job_start(args, pd_line, pd_done, &p);
    gtk_widget_show_all(p.d);
    while (!p.over) {
        gtk_dialog_run(GTK_DIALOG(p.d));
        if (p.over) break;
        if (p.ask && !gm_ask(GTK_WINDOW(p.d), "Stop", "%s", p.ask)) continue;
        if (p.over) break;
        gm_job_cancel(p.job);
        gtk_label_set_text(GTK_LABEL(p.text), "Stopping...");
        gtk_dialog_set_response_sensitive(GTK_DIALOG(p.d), GTK_RESPONSE_CANCEL, FALSE);
    }
    if (p.pulse) g_source_remove(p.pulse);
    gtk_widget_destroy(p.d);
    *out = p.out;
    return p.code;
}

/* ------------------------------------------------------------ threads */
typedef struct { void (*work)(gpointer), (*done)(gpointer); gpointer u; } GmTask;
static gboolean task_done(gpointer d)
{
    GmTask *t = (GmTask *)d;
    if (t->done) t->done(t->u);
    g_free(t);
    return G_SOURCE_REMOVE;
}
static gpointer task_run(gpointer d)
{
    GmTask *t = (GmTask *)d;
    t->work(t->u);
    g_idle_add_full(G_PRIORITY_DEFAULT, task_done, t, NULL);
    return NULL;
}
void gm_task(void (*work)(gpointer), void (*done)(gpointer), gpointer u)
{
    GmTask *t = g_new0(GmTask, 1);
    t->work = work; t->done = done; t->u = u;
    g_thread_unref(g_thread_new("gm-task", task_run, t));
}
