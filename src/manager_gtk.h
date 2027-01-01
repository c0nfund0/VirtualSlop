/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_gtk.h - vslop-manager for Linux (GTK 3): what its files share.
 *
 *   manager_gtk.c        the main window: toolbar, list, details, actions
 *   manager_gtk_lib.c    the library without any window: VM folders read,
 *                        written, made and deleted, the control socket
 *   manager_gtk_job.c    vslop as a child process, progress, worker threads
 *   manager_gtk_icons.c  the icons (manager_ui_win.h's shapes, in cairo)
 *   manager_gtk_dlg.c    New VM, Log, Preferences, Clone, Import, Export
 *   manager_gtk_set.c    Settings, and its disk, card and folder dialogs
 *   manager_gtk_snap.c   Snapshots
 *   manager_gtk_live.c   CPUs and memory of a running VM; a disk's size
 *   manager_gtk_test.c   --selftest
 *
 * The rules all of them keep:
 *  - VMs are started, stopped, copied and snapshotted by running vslop
 *    itself ("vslop start DIR --library LIB" ...), so the manager, the
 *    command line and the Windows manager agree on what a folder means.
 *    Arguments are an argv array; nothing goes through a shell.
 *  - Nothing that can wait (a file system, a child, the control socket)
 *    runs on the UI thread: gm_job_*() and gm_task().
 *  - Text from files, guests and child processes is untrusted. It is shown
 *    with gtk_label_set_text() and "text" cells only, never as markup, after
 *    gm_text() made it valid UTF-8 without control characters.
 */
#ifndef MANAGER_GTK_H
#define MANAGER_GTK_H
#include <gtk/gtk.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
#pragma GCC diagnostic ignored "-Wunused-function"   /* headers of static functions: each file uses a part */
#endif
#include "manager_core.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

/* ------------------------------------------------------------ library */
/* One VM folder as last read: vm.cfg, manager.cfg and labels.cfg, and what
 * a running VM said about itself. Filled by a worker thread. */
typedef struct {
    char dir[MGR_PATH], folder[256];
    int ok;                       /* vm.cfg reads */
    char err[320];
    MgrVm vm;
    int running, saved, paused;   /* paused -1: not known */
    int polled;                   /* the VM was asked in this scan */
    long pid;
    char ip[200], clock[200], agent[200];   /* the selected running VM: `agent`, `agent ip` */
} GmVm;
typedef struct { GmVm *v; int n; int lib_ok; char lib[MGR_PATH]; } GmList;

typedef struct {
    MgrSettings set;              /* ~/.config/vslop/manager.cfg */
    char library[MGR_PATH];       /* the one in use: --library, $VSLOP_LIBRARY, the settings, ~/vslop VMs */
    const char *library_why;      /* not from the settings: who set it */
    int settings_bad;             /* manager.cfg did not parse: not written over */
    char vslop[MGR_PATH];         /* the vslop program; "" = not found */
    char vslop_ver[64];
    int vslop_ok, has_sdl, has_tpm;   /* it runs and is new enough; its build */
    char vslop_why[400];
} GmEnv;
extern GmEnv gm_env;

void gm_env_init(const char *library);           /* settings, library, vslop's place */
void gm_env_probe(void);                         /* runs vslop -version (a worker thread) */
int  gm_settings_save(char *err, size_t errn);
const char *gm_vm_name(const GmVm *v);
const char *gm_state_text(const GmVm *v);
void gm_list_scan(GmList *l, const char *lib, const char *selected, int poll);
void gm_list_free(GmList *l);
int  gm_vm_load(GmVm *v);
int  gm_vm_save(const char *dir, const MgrVm *vm, char *err, size_t errn);
int  gm_vm_running(const char *dir);
int  gm_vm_saved(const char *dir);
int  gm_vm_delete(const GmVm *v, int disks, char *msg, size_t msgn);
int  gm_vm_delete_list(const GmVm *v, char *out, size_t outn);   /* the disk and TPM files a delete removes */
int  gm_kvm_check(char *why, size_t whyn);
/* cmd on the VM's control socket: 1 ok, 0 refused (err), -1 no socket. */
int  gm_ctl(const GmVm *v, const char *cmd, int wait_s, char *reply, size_t replyn, char *err, size_t errn);
/* firmware */
void gm_fw_default(char *out, size_t n);          /* for a new VM: the settings', vslop's own, the distribution's */
int  gm_fw_vars_for(const char *code, int secure_boot, char *out, size_t n);
int  gm_fw_one_image(const char *path);
#define GM_FW_HELP "Windows 11 and Linux VMs start with UEFI firmware. On Ubuntu and Debian it is the package \"ovmf\" " \
    "(/usr/share/ovmf/OVMF.fd), on Fedora \"edk2-ovmf\", on Arch \"edk2-ovmf\"; firmware that came with vslop, in its " \
    "firmware folder, is found by itself. Each VM keeps its own UEFI variables in its folder."

typedef struct {
    char name[MGR_NAME];
    int os, disk;                 /* disk: 0 new, 1 existing, 2 none */
    unsigned disk_gb, ram_mb;     /* ram_mb, cpus 0: the type's default */
    int cpus, format;             /* format: 0 raw (sparse), 1 VDI, 2 VHDX */
    char disk_path[MGR_PATH], iso[MGR_PATH], fw[MGR_PATH];
    int secure_boot;
} GmNew;
int  gm_new_check(const GmNew *nv, char *err, size_t errn);
int  gm_new_begin(const GmNew *nv, char *dir, size_t dirn, char *diskp, size_t diskpn, char *err, size_t errn);
int  gm_new_finish(const GmNew *nv, const char *dir, const char *diskname, char *err, size_t errn);
void gm_new_undo(const char *dir, const char *diskp);
void gm_rm_plain(const char *dir, int snapshots);   /* a cancelled clone's or import's hidden folder */

/* snapshots.cfg, to show it (vslop checks it in full) */
#define GM_SNAPS 200
typedef struct { int id, parent, state; char name[104], time[44], note[2004]; } GmSnap;
typedef struct { GmSnap s[GM_SNAPS]; int n, current, pending, have; char err[300]; } GmSnaps;
void gm_snaps_load(const char *dir, GmSnaps *l);
const GmSnap *gm_snap_find(const GmSnaps *l, int id);

/* text to show: valid UTF-8, no control characters but \n and \t (\n too
 * is a space with one_line); vslop's "vslop: " prefixes dropped by gm_tidy() */
char *gm_text(const char *in, int one_line);      /* g_free() */
char *gm_tidy(const char *out);                   /* g_free() */

/* ------------------------------------------------------------ jobs */
typedef struct GmJob GmJob;
#define GM_JOB_FAILED    (-1)     /* could not run (out says why) */
#define GM_JOB_CANCELLED (-2)
/* code: vslop's exit code, or one of the two above; out: what it printed */
typedef void (*GmJobDone)(int code, const char *out, gpointer u);
typedef void (*GmJobLine)(const char *line, int pct, gpointer u);   /* pct -1: the line has none */
GmJob *gm_job_start(const char *const *args, GmJobLine line, GmJobDone done, gpointer u);   /* args after "vslop", NULL at the end */
void   gm_job_cancel(GmJob *j);
/* The same behind a small window with a progress bar and Cancel; returns
 * when the child has ended. *out: g_free(). */
int    gm_job_run_dialog(GtkWindow *parent, const char *title, const char *what, const char *const *args, const char *cancel_ask, char **out);
/* work(u) in a thread, then done(u) on the UI thread */
void   gm_task(void (*work)(gpointer), void (*done)(gpointer), gpointer u);
int    gm_jobs_running(void);

/* ------------------------------------------------------------ icons */
enum {
    IC_NEW, IC_IMPORT, IC_SETTINGS, IC_START, IC_SHUTDOWN, IC_STOP, IC_RESET, IC_LOG, IC_FOLDER,
    IC_DELETE, IC_PREFS, IC_SHOT, IC_REC, IC_RECSTOP, IC_SNAP, IC_CAPTS, IC_PAUSE,
    IC_OS_WIN, IC_OS_LINUX, IC_OS_OTHER, IC_OS_SECURE, IC_OS_ERROR,
    IC_DOT_RUN, IC_DOT_STOP, IC_DOT_BUSY, IC_DOT_ERR,
    IC_CAT_GENERAL, IC_CAT_SYSTEM, IC_CAT_DISPLAY, IC_CAT_STORAGE, IC_CAT_NETWORK, IC_CAT_SHARE, IC_CAT_SOUND,
    IC_CAT_SECURITY, IC_CAT_REMOTE, IC_CAT_USB, IC_N
};
void gm_icon_draw(cairo_t *cr, int icon, double px, int disabled, int dark);
cairo_surface_t *gm_icon_surface(int icon, int px, int scale, int dark);
GtkWidget *gm_icon_new(int icon, int px);         /* drawn sharp at any scale, grey while insensitive */
void gm_icon_set(GtkWidget *w, int icon);
int  gm_os_icon(const GmVm *v);
int  gm_dark(void);                               /* the theme's text is light on dark */
void gm_app_icon(void);                           /* the windows' icon (src/vslop.ico) */

/* ------------------------------------------------------------ windows */
extern GtkWidget *gm_main;
const GmVm *gm_selected(void);
void gm_refresh(const char *select);              /* read the library again (soon, in a thread); select: a VM's folder */
void gm_status(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
/* a message with OK, or a question whose default is No; 1 = yes / OK */
int  gm_say(GtkWindow *parent, GtkMessageType t, const char *fmt, ...) G_GNUC_PRINTF(3, 4);
int  gm_ask(GtkWindow *parent, const char *yes, const char *fmt, ...) G_GNUC_PRINTF(3, 4);
int  gm_dlg_run(GtkWidget *dlg, const char *name);   /* gtk_dialog_run(); --selftest answers instead */
void gm_libargs(const char **a, int *n);          /* --library LIB */

GtkWidget *gm_dialog(GtkWindow *parent, const char *title, const char *ok);   /* Cancel and OK (NULL: Close) */
GtkWidget *gm_label(const char *text);            /* left-aligned */
GtkWidget *gm_note(const char *text);             /* small, wrapped, dim */
GtkWidget *gm_entry(const char *text, int chars);
GtkWidget *gm_check(const char *text, int on);
GtkWidget *gm_combo(const char *const *items, int n, int sel);
GtkWidget *gm_file_row(GtkWidget *entry, const char *title, const char *filter, const char *patterns, int folder);
GtkWidget *gm_text_view(GtkWidget **view, int mono);   /* read-only, in a scroller */
const char *gm_get(GtkWidget *entry);
int  gm_on(GtkWidget *check);
int  gm_sel(GtkWidget *combo);
void gm_grid(GtkWidget *grid, int row, const char *label, GtkWidget *w);

void gm_do_new(void);
void gm_do_delete(const GmVm *v);
void gm_do_settings(const GmVm *v);
void gm_do_snapshots(const GmVm *v);
void gm_do_live(const GmVm *v, int mem);          /* a running VM's CPUs and CPU limit; mem: its memory */
void gm_do_disk_size(GtkWindow *parent, const GmVm *v, const char *file);   /* file as vm.cfg names it */
void gm_do_clone(const GmVm *v);
void gm_do_export(const GmVm *v);
void gm_do_import(void);
void gm_do_log(const GmVm *v);
void gm_do_prefs(void);
void gm_do_cmdline(const GmVm *v);
void gm_do_captures(const GmVm *v);
#define GM_CL_HIDDEN 1                            /* gm_cmdline()'s flags: a credential is not shown, */
#define GM_CL_USB    2                            /* USB devices are added at the start */
int  gm_cmdline(const GmVm *v, char *out, size_t outn, unsigned *flags, char *err, size_t errn);
void gm_act(const char *what);                    /* a toolbar button by its label, for --selftest */

/* ------------------------------------------------------------ --selftest */
extern int gm_selftest;
int gm_test_dialog(GtkWidget *dlg, const char *name);   /* the response the test gives */
int gm_test_ask(const char *text);
const char *gm_test_file(const char *what);             /* the file window's answer */
void gm_test_open(const char *path);                    /* a folder that would be opened: noted, nothing is started */
int gm_test_main(const char *dir, const char *iso);
#endif
