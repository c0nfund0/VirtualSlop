/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vmlib.c - the "vslop list|show|start|stop|open|snapshot|set|clone|import|export" commands on
 * vslop-manager's VM library (ctl/vmlib.h says what is shared with the
 * manager, and why).
 *
 * Every file read here is untrusted: the manager's settings, vm.cfg and
 * manager.cfg go through manager_core.h's parsers with CFG_MAX_FILE as the
 * bound, and every path is built with bounded copies (mgr_join).
 */
#include "ctl/vmlib.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
/* manager_core.h is a header of static functions (the manager and its
 * tests include it whole); this file uses part of it */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wformat-truncation"   /* its messages are cut to fit on purpose */
#endif
#include "manager_core.h"
#include "manager_usb.h"
#include "manager_cmdline.h"   /* mgr_secret_hide(): show's extra options */
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#include "core/hcs_doc.h"         /* hcs_disk_plan(): the file an "engine = hcs" VM runs on */
#include "core/term_filter.h"

#define VL_SHUTDOWN_S   120    /* the guest's time before vslop switches off: the manager's Shut down (SVC_TIMEOUT) */
#define VL_WAIT_STOP_S  150    /* how long stop waits by default: that, and a margin */
#define VL_WAIT_FORCE_S 10     /* stop --force: then the process is ended (the manager's STOP_WAIT_MS) */
#define VL_START_CHECK_MS 1500 /* start: a vslop that ends this soon could not start the VM */
#define VL_EXTRA_MAX    64     /* options after "--" */
#define VL_ARGS_MAX     (MGR_RUN_ARGS + 2 + VL_EXTRA_MAX)

typedef struct {
    char dir[MGR_PATH];        /* the VM's folder, a full path */
    char folder[MGR_PATH];     /* its last part */
    MgrVm vm;
    int ok;                    /* vm.cfg read */
    char err[300];
} VlVm;

typedef struct {
    const VmlibHost *h;
    char lib[MGR_PATH];        /* the library folder */
    const char *lib_arg;       /* --library */
    const char *exe;           /* --vslop: what start runs (tests), else h->exe */
    int json, headless, force, timeout;   /* timeout -1: the default */
    int save;                  /* stop --save */
    int keep_mac;              /* clone --keep-mac */
    const char *linked;        /* clone --linked SNAPSHOT */
    int list;                  /* set --list */
    const char *imp_name;      /* import --name */
    const char *firmware;      /* import --firmware CODE.fd */
    const char *vars_tpl;      /* import --vars-template VARS.fd */
    int dry_run, no_sb;        /* import --dry-run, --no-secure-boot */
    char ovmf[MGR_PATH];       /* the manager's firmware setting (its settings file) */
    char *pos[8]; int npos;    /* words that are not options */
    char **pass; int npass;    /* start: after "--"; snapshot: after the VM's name */
} VlCtx;

static const char *const vl_cmds[] = { "list", "show", "start", "stop", "open", "snapshot", "set", "clone", "import", "export", "usb", "help" };

int vmlib_is_command(const char *word)
{
    for (size_t i = 0; i < sizeof vl_cmds / sizeof vl_cmds[0]; i++) if (!strcmp(word, vl_cmds[i])) return 1;
    return 0;
}

int vmlib_cmdline(const char *const *args, int n, char *out, size_t outn) { return mgr_cmdline(args, n, out, outn); }

/* ASCII letters without case; other bytes (UTF-8) as they are */
static int vl_casecmp(const char *a, const char *b)
{
    for (;; a++, b++) {
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb || !ca) return ca - cb;
    }
}
static int vl_is_sep(char c) { return c == '/' || (cfg_win_paths && c == '\\'); }
static const char *vl_base(const char *p)
{
    const char *b = p;
    for (const char *s = p; *s; s++) if (vl_is_sep(*s) && s[1]) b = s + 1;
    return b;
}
static void vl_strip_sep(char *p)
{
    size_t n = strlen(p);
    while (n > 1 && vl_is_sep(p[n - 1]) && !(n == 3 && p[1] == ':')) p[--n] = 0;
}
static const char *vl_name(const VlVm *v) { return v->vm.name[0] ? v->vm.name : v->folder; }
static void vl_id(const VlVm *v, char *id, size_t n) { mgr_attach_id(vl_name(v), id, n); }   /* as the manager's vm_ids() */

/* ------------------------------------------------------------ library */
static int vl_library(VlCtx *c, char *err, size_t errn)
{
    const VmlibHost *h = c->h;
    const char *given = c->lib_arg;
    if (!given) { const char *e = getenv("VSLOP_LIBRARY"); if (e && *e) given = e; }
    if (given) {
        if (!h->full_path(given, c->lib, sizeof c->lib)) { snprintf(err, errn, "the library folder %s: path too long", given); return 0; }
        vl_strip_sep(c->lib);
        return 1;
    }
    char sp[MGR_PATH];
    MgrSettings s;
    memset(&s, 0, sizeof s);
    h->settings_file(sp, sizeof sp);
    size_t n;
    char *b = sp[0] ? h->read_file(sp, CFG_MAX_FILE, &n) : NULL;
    if (b) {
        char e[300];
        if (!mgr_settings_parse(b, n, &s, e, sizeof e)) {
            fprintf(stderr, "vslop: %s: %s (using the default library)\n", sp, e);
            memset(&s, 0, sizeof s);
        }
        free(b);
    }
    snprintf(c->ovmf, sizeof c->ovmf, "%s", s.ovmf);
    if (s.library[0]) snprintf(c->lib, sizeof c->lib, "%s", s.library);
    else h->default_library(c->lib, sizeof c->lib);
    vl_strip_sep(c->lib);
    if (!c->lib[0]) { snprintf(err, errn, "no library folder: give --library DIR"); return 0; }
    return 1;
}

/* vm.cfg and manager.cfg of v->dir, as the manager's vm_load() reads them */
static int vl_load(const VmlibHost *h, VlVm *v)
{
    char p[MGR_PATH], e[300];
    size_t n;
    v->ok = 0;
    v->err[0] = 0;
    memset(&v->vm, 0, sizeof v->vm);
    if (mgr_join(v->dir, "manager.cfg", p, sizeof p)) {
        char *b = h->read_file(p, CFG_MAX_FILE, &n);
        if (b) {
            if (!mgr_vmside_parse(b, n, &v->vm, e, sizeof e)) v->vm.debug[0] = v->vm.extra[0] = 0;
            free(b);
        }
    }
    char *b = mgr_join(v->dir, "vm.cfg", p, sizeof p) ? h->read_file(p, CFG_MAX_FILE, &n) : NULL;
    if (!b) { snprintf(v->err, sizeof v->err, "vm.cfg cannot be read (or is larger than 64 KB)"); return 0; }
    v->ok = mgr_vm_parse(b, n, &v->vm, e, sizeof e);
    free(b);
    if (!v->ok) snprintf(v->err, sizeof v->err, "vm.cfg: %.280s", e);
    /* labels.cfg (the group and tags, 0.6): after vm.cfg, which clears them */
    b = mgr_join(v->dir, MGR_LABELS_FILE, p, sizeof p) ? h->read_file(p, MGR_LABELS_MAX_FILE + 1, &n) : NULL;
    if (b) { mgr_labels_parse(b, n, &v->vm.lbl); free(b); }
    return v->ok;
}

typedef struct { const VmlibHost *h; const char *lib; VlVm *v; int n, cap, oom; } VlScan;
static void vl_scan_one(void *ctx, const char *name)
{
    VlScan *s = (VlScan *)ctx;
    char dir[MGR_PATH], cfg[MGR_PATH];
    if (s->oom || name[0] == '.' || !mgr_join(s->lib, name, dir, sizeof dir) || !mgr_join(dir, "vm.cfg", cfg, sizeof cfg)) return;
    if (!s->h->is_file(cfg)) return;
    if (s->n == s->cap) {
        int cap = s->cap ? s->cap * 2 : 8;
        VlVm *nv = (VlVm *)realloc(s->v, (size_t)cap * sizeof *nv);
        if (!nv) { s->oom = 1; return; }
        s->v = nv; s->cap = cap;
    }
    VlVm *v = &s->v[s->n++];
    memset(v, 0, sizeof *v);
    snprintf(v->dir, sizeof v->dir, "%s", dir);
    snprintf(v->folder, sizeof v->folder, "%s", name);
    vl_load(s->h, v);
}
static int vl_cmp(const void *a, const void *b) { return vl_casecmp(((const VlVm *)a)->folder, ((const VlVm *)b)->folder); }
/* every VM folder of the library (a folder with a vm.cfg), by folder name
 * as the manager lists them; count (*out malloc'ed), 0 for none or an
 * unreadable library */
static int vl_scan(const VmlibHost *h, const char *lib, VlVm **out)
{
    VlScan s = { h, lib, NULL, 0, 0, 0 };
    *out = NULL;
    if (!h->is_dir(lib) || !h->list_dirs(lib, vl_scan_one, &s)) { free(s.v); return 0; }
    if (s.n > 1) qsort(s.v, (size_t)s.n, sizeof *s.v, vl_cmp);
    *out = s.v;
    return s.n;
}

int vmlib_disk_owner(const VmlibHost *h, const char *disk, int (*frozen_in)(const char *folder, const char *path),
                     char *vm, size_t vmn)
{
    VlCtx c;
    char err[300], full[MGR_PATH];
    memset(&c, 0, sizeof c);
    c.h = h;
    if (!h->full_path(disk, full, sizeof full) || !vl_library(&c, err, sizeof err)) return 0;
    VlVm *v;
    int n = vl_scan(h, c.lib, &v), found = 0;
    for (int i = 0; i < n && !found; i++)
        if (frozen_in(v[i].dir, full)) { snprintf(vm, vmn, "%s", vl_name(&v[i])); found = 1; }
    free(v);
    return found;
}

/* NAME: the VM's name in the library (any case), else its folder (a path,
 * or the VM folder's vm.cfg). 1 = *out loaded (or with v->ok 0 and why) */
static int vl_find(VlCtx *c, const char *name, VlVm *out, char *err, size_t errn)
{
    const VmlibHost *h = c->h;
    int pathy = 0;
    for (const char *p = name; *p; p++) pathy |= vl_is_sep(*p);
    if (!pathy && !strcmp(name, ".")) pathy = 1;
    if (!pathy) {
        VlVm *v;
        int n = vl_scan(h, c->lib, &v), hit = -1, hits = 0, exact = -1, exacts = 0;
        for (int pass = 0; pass < 2 && !hits; pass++)   /* the name shown, then the folder's */
            for (int i = 0; i < n; i++) {
                const char *s = pass ? v[i].folder : vl_name(&v[i]);
                if (vl_casecmp(s, name)) continue;
                hit = i; hits++;
                if (!strcmp(s, name)) { exact = i; exacts++; }
            }
        if (hits > 1 && exacts == 1) { hit = exact; hits = 1; }
        if (hits == 1) { *out = v[hit]; free(v); return 1; }
        if (hits > 1) {
            int o = snprintf(err, errn, "\"%s\" names %d VMs; give its folder instead:", name, hits);
            for (int i = 0; i < n && o > 0 && (size_t)o < errn; i++)
                if (!vl_casecmp(vl_name(&v[i]), name) || !vl_casecmp(v[i].folder, name)) o += snprintf(err + o, errn - (size_t)o, "\n  %s", v[i].dir);
            free(v);
            return 0;
        }
        free(v);
        char cfg[MGR_PATH];
        if (!(h->is_dir(name) && mgr_join(name, "vm.cfg", cfg, sizeof cfg) && h->is_file(cfg))) {
            snprintf(err, errn, "no VM named \"%s\" in %s (vslop list shows them)", name, c->lib);
            return 0;
        }
    }
    char full[MGR_PATH], dir[MGR_PATH];
    if (!h->full_path(name, full, sizeof full)) { snprintf(err, errn, "%s: path too long", name); return 0; }
    vl_strip_sep(full);
    if (h->is_file(full) && !vl_casecmp(vl_base(full), "vm.cfg")) mgr_dirname(full, dir, sizeof dir);
    else snprintf(dir, sizeof dir, "%s", full);
    char cfg[MGR_PATH];
    if (!h->is_dir(dir) || !mgr_join(dir, "vm.cfg", cfg, sizeof cfg) || !h->is_file(cfg)) {
        snprintf(err, errn, "%s is not a VM folder (no vm.cfg in it)", name);
        return 0;
    }
    memset(out, 0, sizeof *out);
    snprintf(out->dir, sizeof out->dir, "%s", dir);
    snprintf(out->folder, sizeof out->folder, "%s", vl_base(dir));
    vl_strip_sep(out->folder);
    vl_load(h, out);
    return 1;
}

/* ------------------------------------------------------------ state */
enum { VL_STOPPED, VL_RUNNING, VL_SVC_STOPPED, VL_SVC_RUNNING, VL_SVC_STARTING, VL_SVC_STOPPING, VL_ERROR, VL_SAVED };
static const char *const vl_state_names[] = {
    "stopped", "running", "stopped (service)", "running (service)", "starting (service)", "shutting down (service)", "error in vm.cfg", "saved"
};
static void vl_svc_name(const VlVm *v, char *out, size_t n) { mgr_service_name(vl_name(v), out, n); }
/* as the manager's list: its own run (running.pid), else the service's state */
static int vl_state(const VmlibHost *h, const VlVm *v, long *pid)
{
    *pid = 0;
    if (h->running(v->dir, pid)) return VL_RUNNING;
    if (!v->ok) return VL_ERROR;
    if (h->service) {
        char svc[MGR_ID_MAX + 8], e[200];
        vl_svc_name(v, svc, sizeof svc);
        int st = h->service(svc, 0, e, sizeof e);
        if (st == 0) return VL_SVC_STOPPED;
        if (st == 1) return VL_SVC_RUNNING;
        if (st == 2) return VL_SVC_STARTING;
        if (st == 3) return VL_SVC_STOPPING;
    }
    char p[MGR_PATH];   /* save state: its next start resumes (snapshots.cfg) */
    size_t n;
    char *b = mgr_join(v->dir, "snapshots.cfg", p, sizeof p) ? h->read_file(p, 512 * 1024, &n) : NULL;
    int saved = b && mgr_snap_saved(b, n);
    free(b);
    return saved ? VL_SAVED : VL_STOPPED;
}
static int vl_up(int st) { return st == VL_RUNNING || st == VL_SVC_RUNNING || st == VL_SVC_STARTING || st == VL_SVC_STOPPING; }

/* ------------------------------------------------------------ list */
static void vl_json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') fprintf(f, "\\%c", ch);
        else if (ch < 0x20) fprintf(f, "\\u%04x", ch);
        else fputc(ch, f);
    }
    fputc('"', f);
}
static const char *vl_type(const VlVm *v) { return v->vm.os[0] ? mgr_os_names[mgr_os_index(v->vm.os)] : ""; }
static void vl_mem(const VlVm *v, char *out, size_t n)
{
    if (v->vm.ram_mb) snprintf(out, n, "%u MB", v->vm.ram_mb);
    else snprintf(out, n, "default");
}

static void vl_print_list(FILE *f, const VmlibHost *h, VlVm *v, int n, int json)
{
    if (json) {
        fputs("[", f);
        for (int i = 0; i < n; i++) {
            long pid;
            int st = vl_state(h, &v[i], &pid);
            fputs(i ? ",\n  {" : "\n  {", f);
            fputs("\"name\": ", f); vl_json_str(f, vl_name(&v[i]));
            fputs(", \"folder\": ", f); vl_json_str(f, v[i].dir);
            fputs(", \"os\": ", f); vl_json_str(f, v[i].vm.os);
            fputs(", \"type\": ", f); vl_json_str(f, vl_type(&v[i]));
            fputs(", \"group\": ", f);   /* 0.6: labels.cfg */
            if (v[i].vm.lbl.group[0]) vl_json_str(f, v[i].vm.lbl.group); else fputs("null", f);
            fputs(", \"tags\": [", f);
            for (int t = 0; t < v[i].vm.lbl.ntag; t++) { if (t) fputs(", ", f); vl_json_str(f, v[i].vm.lbl.tag[t]); }
            fputs("]", f);
            fputs(", \"state\": ", f);
            vl_json_str(f, st == VL_ERROR ? "error" : vl_up(st) ? (st == VL_SVC_STARTING ? "starting" : st == VL_SVC_STOPPING ? "stopping" : "running") :
                                                st == VL_SAVED ? "saved" : "stopped");
            fprintf(f, ", \"service\": %s", st >= VL_SVC_STOPPED && st <= VL_SVC_STOPPING ? "true" : "false");
            if (v[i].vm.ram_mb) fprintf(f, ", \"memory_mb\": %u", v[i].vm.ram_mb); else fputs(", \"memory_mb\": null", f);
            fprintf(f, ", \"cpus\": %d", v[i].vm.cpus ? v[i].vm.cpus : 1);
            if (pid) fprintf(f, ", \"pid\": %ld", pid); else fputs(", \"pid\": null", f);
            if (!v[i].ok) { fputs(", \"error\": ", f); vl_json_str(f, v[i].err); }
            fputs("}", f);
        }
        fputs(n ? "\n]\n" : "]\n", f);
        return;
    }
    size_t wn = 4, wt = 4, ws = 5, wm = 6;
    for (int i = 0; i < n; i++) {
        long pid;
        char m[32];
        vl_mem(&v[i], m, sizeof m);
        size_t a = strlen(vl_name(&v[i])), b = strlen(vl_type(&v[i])), s = strlen(vl_state_names[vl_state(h, &v[i], &pid)]);
        if (a > wn) wn = a;
        if (b > wt) wt = b;
        if (s > ws) ws = s;
        if (strlen(m) > wm) wm = strlen(m);
    }
    if (wn > 40) wn = 40;
    fprintf(f, "%-*s  %-*s  %-*s  %-*s  %4s  %s\n", (int)wn, "NAME", (int)wt, "TYPE", (int)ws, "STATE", (int)wm, "MEMORY", "CPUS", "FOLDER");
    for (int i = 0; i < n; i++) {
        long pid;
        char m[32];
        vl_mem(&v[i], m, sizeof m);
        fprintf(f, "%-*s  %-*s  %-*s  %-*s  %4d  %s\n", (int)wn, vl_name(&v[i]), (int)wt, vl_type(&v[i]),
                (int)ws, vl_state_names[vl_state(h, &v[i], &pid)], (int)wm, m, v[i].vm.cpus ? v[i].vm.cpus : 1, v[i].dir);
    }
}

/* ------------------------------------------------------------ start */
/* the full paths of the disks a VM writes (the manager's vm_disk_files()):
 * its boot disk and read-write "disk" lines */
static int vl_disk_files(const VmlibHost *h, const VlVm *v, char out[][MGR_PATH])
{
    int n = 0;
    char j[MGR_PATH];
    if (v->vm.hda[0] && mgr_join(v->dir, v->vm.hda, j, sizeof j) && h->full_path(j, out[n], MGR_PATH)) n++;
    for (int i = 0; i < v->vm.ndisk; i++)
        if (!v->vm.disk[i].cdrom && !v->vm.disk[i].ro && mgr_join(v->dir, v->vm.disk[i].file, j, sizeof j) &&
            h->full_path(j, out[n], MGR_PATH)) n++;
    return n;
}
/* A disk of v that a running VM of the library writes too: 0 = none, else
 * 1 and why (the manager's message) */
static int vl_disk_busy(VlCtx *c, const VlVm *v, char *err, size_t errn)
{
    static char mine[1 + MGR_DISKS][MGR_PATH], theirs[1 + MGR_DISKS][MGR_PATH];
    VlVm *all;
    int n = vl_scan(c->h, c->lib, &all), busy = 0;
    int nm = vl_disk_files(c->h, v, mine);
    for (int r = 0; r < n && !busy; r++) {
        long pid;
        if (mgr_same_path(all[r].dir, v->dir) || !all[r].ok || !c->h->running(all[r].dir, &pid)) continue;
        int nt = vl_disk_files(c->h, &all[r], theirs);
        const char *tp[1 + MGR_DISKS];
        for (int k = 0; k < nt; k++) tp[k] = theirs[k];
        for (int k = 0; k < nm && !busy; k++)
            if (mgr_disk_in_use(mine[k], tp, nt) >= 0) {
                snprintf(err, errn, "The disk %.500s is in use by the running VM in %.500s. Two VMs on one disk would corrupt it.", mine[k], all[r].dir);
                busy = 1;
            }
    }
    free(all);
    return busy;
}

/* What start runs: the manager's command line (mgr_run_args(): EXE
 * -config DIR/vm.cfg -attach ID -control pipe:ID [manager.cfg's extra
 * options]); without -attach where the build has none; then -display none
 * (--headless) and the options after "--". Count, or -1 and why. */
static int vl_start_args(const VmlibHost *h, const char *exe, const VlVm *v, int headless, char *const *extra, int nextra,
                         const char **args, char store[][MGR_PATH], char *err, size_t errn)
{
    char cfg[MGR_PATH], why[300];
    static char cfg_store[MGR_PATH];
    if (!mgr_join(v->dir, "vm.cfg", cfg, sizeof cfg)) { snprintf(err, errn, "the VM's folder path is too long"); return -1; }
    snprintf(cfg_store, sizeof cfg_store, "%s", cfg);
    if (v->vm.extra[0] && !mgr_extra_ok(v->vm.extra, why, sizeof why)) { snprintf(err, errn, "manager.cfg: %s", why); return -1; }
    if (nextra > VL_EXTRA_MAX) { snprintf(err, errn, "too many options after --"); return -1; }
    int n = mgr_run_args(&v->vm, v->folder, exe, cfg_store, args, store, MGR_RUN_ARGS);
    if (n < 0) { snprintf(err, errn, "manager.cfg's extra options: too many, or one is too long"); return -1; }
    if (!h->has_attach)   /* "-attach ID" (args[3], [4]): Windows only */
        for (int i = 0; i + 1 < n; i++)
            if (!strcmp(args[i], "-attach")) { memmove(&args[i], &args[i + 2], (size_t)(n - i - 2) * sizeof args[0]); n -= 2; break; }
    if (headless) { args[n++] = "-display"; args[n++] = "none"; }
    for (int i = 0; i < nextra; i++) {
        const char *s = extra[i];
        if (s[0] == '-' && s[1] == '-') s++;
        if (!strcmp(s, "-config") || !strcmp(s, "-create")) { snprintf(err, errn, "%s cannot be given to start (the VM's vm.cfg is its config)", extra[i]); return -1; }
        args[n++] = extra[i];
    }
    return n;
}

/* the command line as text, for show: Windows' quoting, else the shell's */
static void vl_cmdline_text(const char *const *args, int n, char *out, size_t outn)
{
    if (cfg_win_paths) { if (!mgr_cmdline(args, n, out, outn)) snprintf(out, outn, "(too long)"); return; }
    size_t o = 0;
    out[0] = 0;
    for (int i = 0; i < n && o + 4 < outn; i++) {
        int plain = args[i][0] != 0;
        for (const char *p = args[i]; *p; p++) plain &= isalnum((unsigned char)*p) || strchr("-_./:=,+@%", *p) != NULL;
        if (i) out[o++] = ' ';
        if (!plain) out[o++] = '\'';
        for (const char *p = args[i]; *p && o + 6 < outn; p++) {
            if (*p == '\'') { memcpy(out + o, "'\\''", 4); o += 4; }
            else out[o++] = *p;
        }
        if (!plain) out[o++] = '\'';
        out[o] = 0;
    }
}

static void vl_print_tail(const VmlibHost *h, const char *dir)
{
    char p[MGR_PATH];
    size_t n;
    char *b = mgr_join(dir, "console.log", p, sizeof p) ? h->read_file(p, 1u << 20, &n) : NULL;
    if (!b) return;
    const char *s = n > 2000 ? b + n - 2000 : b;
    fprintf(stderr, "---- %s ----\n%s%s-----\n", p, s, n && b[n - 1] != '\n' ? "\n" : "");
    free(b);
}

static int vl_has_boot(const MgrVm *vm)
{
    if (vm->hda[0] || vm->cdrom[0] || vm->bios[0] || vm->ndisk) return 1;
    for (int i = 0; i < vm->nother; i++) if (!strcmp(vm->other[i].key, "fda") || !strcmp(vm->other[i].key, "kernel")) return 1;
    return 0;
}

/* vm.cfg's usb-device lines: each one's bus ID now (u->at), one list per
 * server port; why the others are left out into notes */
static void vl_usb_resolve(const VmlibHost *h, MgrVm *vm, char *notes, size_t notesn)
{
    static MgrUsbHost dev[MGR_USBIPD_DEVS];
    for (int i = 0; i < vm->nusb; i++) vm->usbd[i].at[0] = 0;
    for (int i = 0; i < vm->nusb; i++) {
        int port = mgr_usb_port(&vm->usbd[i]), seen = 0;
        size_t o = strlen(notes);
        if (!vm->usbd[i].vid[0]) continue;
        for (int k = 0; k < i; k++) seen |= vm->usbd[k].vid[0] && mgr_usb_port(&vm->usbd[k]) == port;
        if (seen) continue;
        char err[300];
        int n = h->usb_list ? h->usb_list(port, dev, MGR_USBIPD_DEVS, err, sizeof err) : -1;
        if (!h->usb_list) snprintf(err, sizeof err, "not supported by this build");
        if (n >= 0) mgr_usb_resolve(vm, dev, n, port, notes, notesn);
        else if (o < notesn) snprintf(notes + o, notesn - o, "USB devices (server port %d) left out: %s\n", port, err);
    }
}

static int vl_start(VlCtx *c, VlVm *v)
{
    const VmlibHost *h = c->h;
    char err[1200], svc[MGR_ID_MAX + 8];
    long pid;
    if (!v->ok) { fprintf(stderr, "vslop: %s: %s\n", v->dir, v->err); return 1; }
    int st = vl_state(h, v, &pid);
    if (vl_up(st)) { fprintf(stderr, "vslop: \"%s\" is running already (%s)\n", vl_name(v), vl_state_names[st]); return 1; }
    if (st == VL_SVC_STOPPED) {   /* a service VM: the service starts it (the manager's Start) */
        vl_svc_name(v, svc, sizeof svc);
        if (c->headless || c->npass) fprintf(stderr, "vslop: note: \"%s\" runs as the Windows service %s: --headless and options after -- do not apply\n", vl_name(v), svc);
        if (!h->service(svc, 1, err, sizeof err)) { fprintf(stderr, "vslop: cannot start: %s\n", err); return 1; }
        printf("Started the service %s of \"%s\".\n", svc, vl_name(v));
        return 0;
    }
    if (!vl_has_boot(&v->vm)) { fprintf(stderr, "vslop: \"%s\" has no disk, CD or firmware to start from (vslop-manager's Settings)\n", vl_name(v)); return 1; }
    if (vl_disk_busy(c, v, err, sizeof err)) { fprintf(stderr, "vslop: cannot start: %s\n", err); return 1; }
    if (v->vm.bios[0] && !fw_bundled_of(v->vm.bios)) {   /* bundled:NAME: vslop finds it next to itself, or says where it looked */
        char j[MGR_PATH], fw[MGR_PATH];
        if (!mgr_join(v->dir, v->vm.bios, j, sizeof j) || !h->full_path(j, fw, sizeof fw) || !h->is_file(fw)) {
            fprintf(stderr, "vslop: the firmware file %s does not exist (vslop-manager's Preferences say where to get OVMF.fd)\n", v->vm.bios);
            return 1;
        }
    }
    if (!h->is_file(c->exe)) { fprintf(stderr, "vslop: %s is missing\n", c->exe); return 1; }
    static char store[MGR_RUN_ARGS][MGR_PATH];
    const char *args[VL_ARGS_MAX];
    char notes[1024] = "";
    vl_usb_resolve(h, &v->vm, notes, sizeof notes);
    for (char *l = notes, *e; *l; l = e + 1) {   /* our own text and checked IDs: nothing to filter */
        if (!(e = strchr(l, '\n'))) break;
        fprintf(stderr, "vslop: note: %.*s\n", (int)(e - l), l);
    }
    int n = vl_start_args(h, c->exe, v, c->headless, c->pass, c->npass, args, store, err, sizeof err);
    if (n < 0) { fprintf(stderr, "vslop: cannot start: %s\n", err); return 1; }
    if (!h->spawn(v->dir, args, n, v->vm.debug, &pid, err, sizeof err)) { fprintf(stderr, "vslop: cannot start: %s\n", err); return 1; }
    for (int t = 0; t < VL_START_CHECK_MS; t += 100) {   /* a VM that cannot start ends at once: say why */
        long p2;
        if (!h->running(v->dir, &p2)) {
            fprintf(stderr, "vslop: \"%s\" stopped at once; its output:\n", vl_name(v));
            vl_print_tail(h, v->dir);
            return 1;
        }
        h->sleep_ms(100);
    }
    printf("Started \"%s\" (process %ld); its output goes to %s%sconsole.log.\n", vl_name(v), pid, v->dir, cfg_win_paths ? "\\" : "/");
    if (h->has_attach && c->headless) printf("  vslop open \"%s\"   shows its screen\n", vl_name(v));
    printf("  vslop stop \"%s\"   shuts it down\n", vl_name(v));
    return 0;
}

/* ------------------------------------------------------------ stop */
/* until v is no longer running (or its service stopped): 1 = it stopped */
static int vl_wait_down(const VmlibHost *h, const VlVm *v, int seconds)
{
    for (int t = 0; ; t += 200) {
        long pid;
        if (!vl_up(vl_state(h, v, &pid))) return 1;
        if (t >= seconds * 1000) return 0;
        h->sleep_ms(200);
    }
}

static int vl_stop(VlCtx *c, VlVm *v)
{
    const VmlibHost *h = c->h;
    char err[600] = "", err2[300] = "", reply[300], id[MGR_ID_MAX + 1], svc[MGR_ID_MAX + 8];
    long pid;
    int st = vl_state(h, v, &pid);
    int wait = c->timeout >= 0 ? c->timeout : c->force ? VL_WAIT_FORCE_S : VL_WAIT_STOP_S;
    vl_id(v, id, sizeof id);
    if (c->save && c->force) { fprintf(stderr, "vslop stop: --save or --force, not both\n"); return 1; }
    if (c->save && st >= VL_SVC_STOPPED && st <= VL_SVC_STOPPING) {
        fprintf(stderr, "vslop stop --save: \"%s\" runs as a service; its state is saved only from a VM started by vslop-manager or vslop start\n", vl_name(v));
        return 1;
    }
    if (st == VL_SVC_RUNNING || st == VL_SVC_STARTING || st == VL_SVC_STOPPING) {   /* the manager's Shut down of a service VM */
        vl_svc_name(v, svc, sizeof svc);
        if (c->force) fprintf(stderr, "vslop: note: \"%s\" runs as a service: stopping the service (vslop presses the power button and switches off after %d s)\n", vl_name(v), VL_SHUTDOWN_S);
        if (st != VL_SVC_STOPPING && !h->service(svc, 2, err, sizeof err)) { fprintf(stderr, "vslop: %s\n", err); return 1; }
        printf("Stopping the service %s of \"%s\"...\n", svc, vl_name(v));
    } else if (st != VL_RUNNING) {
        printf("\"%s\" is not running.\n", vl_name(v));
        return 0;
    } else if (c->save) {   /* the manager's Save state: a live snapshot "Saved state", then off */
        int r = h->ctl(id, "savestate", reply, sizeof reply, err, sizeof err);
        if (r <= 0) {
            fprintf(stderr, "vslop: cannot save the state of \"%s\": %s\n", vl_name(v), r < 0 ? "it has no control pipe (started by an older vslop?)" : err);
            return 1;
        }
        printf("Saved the state of \"%s\"; vslop start \"%s\" resumes it.\n", vl_name(v), vl_name(v));
    } else if (!c->force) {   /* the manager's Shut down: the power button; vslop switches off after VL_SHUTDOWN_S */
        char cmd[32];
        snprintf(cmd, sizeof cmd, "shutdown %d", VL_SHUTDOWN_S);
        int r = h->ctl(id, cmd, reply, sizeof reply, err, sizeof err);
        if (r <= 0 && h->power_button && h->power_button(id, err2, sizeof err2)) r = 1;
        if (r <= 0) {
            fprintf(stderr, "vslop: cannot press the power button of \"%s\": %s%s%s\n  vslop stop \"%s\" --force switches it off\n",
                    vl_name(v), r < 0 && !err[0] ? "it has no control pipe (started by an older vslop?)" : err, err2[0] ? "; " : "", err2, vl_name(v));
            return 1;
        }
        if (strstr(reply, "guest agent"))
            printf("Asked the guest agent of \"%s\" to shut it down; vslop presses the power button if it still runs in 30 s, "
                   "and switches it off if the guest has not shut down in %d s.\n", vl_name(v), VL_SHUTDOWN_S);
        else printf("Pressed the power button of \"%s\"; vslop switches it off if the guest has not shut down in %d s.\n", vl_name(v), VL_SHUTDOWN_S);
    } else {   /* the manager's Stop: off now, like pulling the plug */
        int r = h->ctl(id, "poweroff", reply, sizeof reply, err, sizeof err);
        if (r <= 0) {
            fprintf(stderr, "vslop: note: %s; ending the process\n", r < 0 ? "no control pipe" : err);
            h->kill(v->dir, pid);
        }
        printf("Switching \"%s\" off...\n", vl_name(v));
    }
    fflush(stdout);   /* before the wait, and before a message on stderr */
    if (!wait) return 0;
    if (vl_wait_down(h, v, wait)) { printf("\"%s\" is stopped.\n", vl_name(v)); return 0; }
    if (c->force && st == VL_RUNNING) {
        long p2;
        if (h->running(v->dir, &p2)) h->kill(v->dir, p2);
        if (vl_wait_down(h, v, 5)) { printf("\"%s\" is stopped (its process ended).\n", vl_name(v)); return 0; }
        fprintf(stderr, "vslop: \"%s\" did not stop\n", vl_name(v));
        return 1;
    }
    fprintf(stderr, "vslop: \"%s\" is still running after %d s (the guest may be asking something, or ignoring the button).\n"
                    "  vslop stop \"%s\" --force switches it off\n", vl_name(v), wait, vl_name(v));
    return 1;
}

/* ------------------------------------------------------------ snapshot */
/* s %-encoded for the control port's "snapshot take|restore" (control.c
 * ctl_pct()): space, %, and bytes below 0x21 as %XX. 1 = it fit. */
static int vl_pct(const char *s, char *out, size_t outn)
{
    size_t k = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p <= ' ' || *p == '%' || *p == 0x7f) {
            if (k + 4 > outn) return 0;
            snprintf(out + k, 4, "%%%02X", *p);
            k += 3;
        } else {
            if (k + 2 > outn) return 0;
            out[k++] = (char)*p;
        }
    }
    if (!outn) return 0;
    out[k] = 0;
    return 1;
}
/* "vslop snapshot NAME take|restore ..." on a running VM: through its
 * control pipe (the VM itself takes them: it holds its disks open); the
 * other commands need it powered off. */
static int vl_snap_live(VlCtx *c, VlVm *v)
{
    char **a = c->pass;
    int n = c->npass, take = !strcmp(a[0], "take"), restore = !strcmp(a[0], "restore");
    if (!take && !restore) {
        fprintf(stderr, "vslop: \"%s\" is running: snapshots are combined, deleted and repaired with the VM powered off (vslop stop \"%s\"); "
                        "take and restore work while it runs\n", vl_name(v), vl_name(v));
        return 1;
    }
    const char *opt = take ? "-note" : "-keep";
    if (!(n == 2 || (n == 4 && !strcmp(a[2], opt)))) {
        fprintf(stderr, "usage: vslop snapshot VM %s NAME [%s %s]\n", a[0], opt, take ? "TEXT" : "NAME");
        return 1;
    }
    static char cmd[4100], w1[1000], w2[3000];
    if (!vl_pct(a[1], w1, sizeof w1) || (n == 4 && !vl_pct(a[3], w2, sizeof w2))) {
        fprintf(stderr, "vslop: the %s is too long for a running VM's control pipe\n", n == 4 && take ? "note" : "name");
        return 1;
    }
    snprintf(cmd, sizeof cmd, "snapshot %s %s%s%s", a[0], w1, n == 4 ? " " : "", n == 4 ? w2 : "");
    char id[MGR_ID_MAX + 1], reply[1500], err[1500] = "";
    vl_id(v, id, sizeof id);
    int r = c->h->ctl(id, cmd, reply, sizeof reply, err, sizeof err);
    if (r < 0) {
        fprintf(stderr, "vslop: \"%s\": " VMLIB_OLD_VSLOP " (it has no control pipe; vslop start \"%s\" also starts it with one)\n",
                vl_name(v), a[0], vl_name(v));
        return 1;
    }
    if (!r) { fprintf(stderr, "vslop: %s\n", err); return 1; }
    printf("%s\n", reply);
    return 0;
}

/* ------------------------------------------------------------ usb */
/* "vslop usb NAME [list | attach DEV | detach DEV]": this
 * computer's USB devices (usbipd-win's list on Windows, the USB/IP
 * server's on Linux) and a running VM's attach/detach through its control
 * pipe - the VM window's Devices > USB menu and the manager's Attach now
 * for a terminal. DEV is a bus ID or VID:PID. Sharing a device (usbipd
 * bind, administrator rights) is not done here (option B): only
 * vslop-manager does it, or by hand; vslop prints the steps. */
static void vl_usb_missing(void)
{
    printf("usbipd-win is not installed: vslop passes this computer's USB devices to VMs through it.\n"
           "Install it with the Windows Package Manager:\n    " MGR_USBIPD_WINGET "\n"
           "or by hand: download the .msi from " MGR_USBIPD_URL " (the newest release's Assets),\n"
           "run it, and run this command again.\n");
}
static int vl_is_vidpid(const char *s)
{
    char v[5], p[5];
    return strlen(s) == 9 && s[4] == ':' && mgr_usb_hex4(s, 4, v) && mgr_usb_hex4(s + 5, 4, p);
}
static const char *vl_usb_state(const MgrUsbHost *d)
{
    return d->attached ? "in use (a USB/IP client)" : d->shared ? "shared" : "not shared";
}
/* the plugged-in device DEV names in d[0..n), or -1 with why */
static int vl_usb_pick(const MgrUsbHost *d, int n, const char *dev, char *err, size_t errn)
{
    int vp = vl_is_vidpid(dev), hit = -1, hits = 0;
    for (int i = 0; i < n; i++) {
        if (!d[i].busid[0]) continue;
        if (vp ? (!mgr_ascii_ncmp(d[i].vid, dev, 4) && !mgr_ascii_ncmp(d[i].pid, dev + 5, 4)) : !strcmp(d[i].busid, dev)) { hit = i; hits++; }
    }
    if (!hits) { snprintf(err, errn, "no plugged-in USB device %s (vslop usb NAME lists them)", dev); return -1; }
    if (hits > 1) { snprintf(err, errn, "%d plugged-in USB devices are %s: give the bus ID", hits, dev); return -1; }
    return hit;
}
static int vl_usb(VlCtx *c, VlVm *v)
{
    const VmlibHost *h = c->h;
    const char *op = c->npos >= 2 ? c->pos[1] : "list", *dev = c->npos >= 3 ? c->pos[2] : NULL;
    int list = !strcmp(op, "list"), att = !strcmp(op, "attach"), det = !strcmp(op, "detach");
    if ((!list && !att && !det) || (list && dev) || (!list && (!dev || c->npos > 3))) {
        fprintf(stderr, "usage: vslop usb NAME [list | attach BUSID|VID:PID | detach BUSID|VID:PID]\n");
        return 1;
    }
    if (dev && !mgr_usb_busid_ok(dev)) { fprintf(stderr, "vslop usb: \"%s\" is neither a bus ID (1-4) nor VID:PID (0781:5581)\n", dev); return 1; }
    static MgrUsbHost d[MGR_USBIPD_DEVS];
    char err[600] = "", busid[MGR_USB_BUSID];
    int n = -1;
    if (!(det && !vl_is_vidpid(dev))) {   /* detach by bus ID needs no list */
        n = h->usb_list ? h->usb_list(3240, d, MGR_USBIPD_DEVS, err, sizeof err) : -1;
        if (!h->usb_list) snprintf(err, sizeof err, "not supported by this build");
        if (n == -2) { vl_usb_missing(); return 1; }
        if (n < 0) { fprintf(stderr, "vslop: cannot list this computer's USB devices: %s\n", err); return 1; }
    }
    if (list) {   /* strings: checked IDs, and descriptions cleaned by the parser (mgr_usb_clean) */
        int shown = 0;
        for (int i = 0; i < n; i++) {
            if (!d[i].busid[0]) continue;
            if (!shown++) printf("%-8s %-10s %-25s %s\n", "BUS ID", "VID:PID", "STATE", "NAME");
            char id[12];
            snprintf(id, sizeof id, "%s:%s", d[i].vid, d[i].pid);
            printf("%-8s %-10s %-25s %s\n", d[i].busid, id, vl_usb_state(&d[i]), d[i].desc);
        }
        if (!shown) printf("No USB devices found (the USB/IP server lists only the devices it shares: usbip bind -b BUSID).\n");
        printf("\n  vslop usb \"%s\" attach BUSID|VID:PID   plug one into the running VM\n"
               "  vslop usb \"%s\" detach BUSID|VID:PID   give it back to this computer\n"
               "  Share a device first in vslop-manager (Settings > USB devices) or as administrator: usbipd bind -b BUSID\n", vl_name(v), vl_name(v));
        return 0;
    }
    long pid;
    if (!vl_up(vl_state(h, v, &pid))) { fprintf(stderr, "vslop: \"%s\" is not running (vslop start \"%s\")\n", vl_name(v), vl_name(v)); return 1; }
    if (n >= 0) {
        int k = vl_usb_pick(d, n, dev, err, sizeof err);
        if (k < 0) { fprintf(stderr, "vslop: %s\n", err); return 1; }
        mgr_copy(busid, sizeof busid, d[k].busid);
        if (att && d[k].attached) {
            fprintf(stderr, "vslop: USB device %s is in use by a USB/IP client (another VM, WSL or computer): detach it there first\n", busid);
            return 1;
        }
        if (att && !d[k].shared) {
            fprintf(stderr, "vslop: USB device %s is not shared yet. Sharing lends it to VMs; it needs administrator rights once and\n"
                            "stays until you unshare it (usbipd unbind --busid %s). Do it in vslop-manager (Settings > USB devices > Share)\n"
                            "or by hand, as administrator:\n    usbipd bind --busid %s\nthen attach again.\n", busid, busid, busid);
            return 1;
        }
    } else mgr_copy(busid, sizeof busid, dev);
    char cmd[64], id[MGR_ID_MAX + 1], reply[700];
    snprintf(cmd, sizeof cmd, "usb %s %s", att ? "attach" : "detach", busid);
    vl_id(v, id, sizeof id);
    err[0] = reply[0] = 0;
    int r = h->ctl ? h->ctl(id, cmd, reply, sizeof reply, err, sizeof err) : -1;
    if (r < 0) { fprintf(stderr, "vslop: \"%s\" is running without a control pipe (started by an older vslop?): restart it\n", vl_name(v)); return 1; }
    mgr_usb_clean(r ? reply : err);   /* the VM's answer: another process's text */
    if (!r) { fprintf(stderr, "vslop: %s\n", err); return 1; }
    printf("%s\n", reply);
    return 0;
}

/* ------------------------------------------------------------ show */
/* a value with any "token=SECRET" hidden */
static void vl_hide_token(const char *in, char *out, size_t outn)
{
    snprintf(out, outn, "%s", in);
    for (char *p = strstr(out, "token="); p; p = strstr(p, "token=")) {
        char *e = p + 6;
        size_t k = strcspn(e, ",");
        if (k) { memmove(e + 3, e + k, strlen(e + k) + 1); memcpy(e, "...", 3); }
        p = e;
    }
}
static void vl_line(const char *key, const char *val) { if (val && *val) printf("%-15s %s\n", key, val); }

static void vl_say(FILE *f, const char *s);
static int vl_show(VlCtx *c, VlVm *v)
{
    const VmlibHost *h = c->h;
    const MgrVm *vm = &v->vm;
    char b[MGR_PATH + 200], t[MGR_PATH];
    long pid;
    int st = vl_state(h, v, &pid);
    vl_line("Name:", vl_name(v));
    vl_line("Folder:", v->dir);
    if (st == VL_RUNNING) { snprintf(b, sizeof b, "running (process %ld)", pid); vl_line("State:", b); }
    else vl_line("State:", vl_state_names[st]);
    if (st == VL_RUNNING) {   /* the guest agent's list; only address characters reach the terminal (mgr_agent_ips()) */
        char id[MGR_ID_MAX + 1], reply[4200], err[300], ips[600];
        vl_id(v, id, sizeof id);
        int r = h->ctl(id, "agent ip", reply, sizeof reply, err, sizeof err);
        if (r > 0 && mgr_agent_ips(reply, ips, sizeof ips)) vl_line("Guest IP:", ips);
        else vl_line("Guest IP:", "unknown (needs the guest agent in the guest)");
    }
    if (!v->ok) { vl_line("Error:", v->err); return 1; }
    vl_line("Type:", vl_type(v));
    vl_line("Note:", vm->desc);
    if (vm->lbl.group[0]) { printf("%-15s ", "Group:"); vl_say(stdout, vm->lbl.group); printf("\n"); }
    if (vm->lbl.ntag) {
        char tg[MGR_TAGS * (MGR_TAG_MAX + 2) + 1];
        mgr_tags_text(&vm->lbl, tg, sizeof tg);
        printf("%-15s ", "Tags:"); vl_say(stdout, tg); printf("\n");
    }
    if (vm->lbl.ro && vm->lbl.why[0]) { printf("%-15s ", MGR_LABELS_FILE ":"); vl_say(stdout, vm->lbl.why); printf("\n"); }
    snprintf(b, sizeof b, vm->ram_mb ? "%u MB" : "default", vm->ram_mb); vl_line("Memory:", b);
    snprintf(b, sizeof b, "%d", vm->cpus ? vm->cpus : 1); vl_line("CPUs:", b);
    vl_line("Firmware:", vm->bios[0] ? vm->bios : "built-in BIOS");
    vl_line("Disk:", vm->hda);
    vl_line("CD:", vm->cdrom);
    for (int i = 0; i < vm->ndisk; i++) {
        snprintf(b, sizeof b, "%s%s%s%s%s", vm->disk[i].file, vm->disk[i].bus[0] ? ", bus " : "", vm->disk[i].bus,
                 vm->disk[i].cdrom ? ", CD" : "", vm->disk[i].ro ? ", read-only" : "");
        vl_line(vm->disk[i].cdrom ? "CD:" : "Disk:", b);
    }
    vl_line("Boot order:", vm->boot);
    vl_line("Network:", vm->net[0] ? vm->net : "none");
    for (int i = 0; i < vm->nnic; i++) vl_line("Network:", vm->nic[i]);
    for (int i = 0; i < vm->nshare; i++) vl_line("Shared folder:", vm->share[i]);
    vl_line("USB:", vm->usb ? "on" : "off");
    vl_line("Nested:", vm->nested ? "on" : "off");
    {
        char tb[MGR_PATH];
        const char *tf = mgr_tpm_file(vm, tb, sizeof tb);
        vl_line("TPM:", tf ? tf : "none");
    }
    vl_line("Keyboard:", vm->kbd);
    if (vm->control_port) { snprintf(b, sizeof b, "127.0.0.1:%d (with a token)", vm->control_port); vl_line("Control port:", b); }
    vl_line("VNC:", vm->vnc);
    for (int i = 0; i < vm->nother; i++) {
        vl_hide_token(vm->other[i].has_val ? vm->other[i].val : "on", t, sizeof t);
        snprintf(b, sizeof b, "%s = %s", vm->other[i].key, t);
        vl_line("Option:", b);
    }
    vl_line("Debug:", vm->debug);
    {   /* a token in the extra options is not shown (manager_cmdline.h) */
        char ex[MGR_EXTRA + 64];
        mgr_secret_hide_ex(vm->extra, ex, sizeof ex, 1);
        vl_line("Extra options:", ex);
    }
    static char store[MGR_RUN_ARGS][MGR_PATH], hid[VL_ARGS_MAX][MGR_PATH];
    const char *args[VL_ARGS_MAX];
    char err[300];
    static char line[8192];
    int n = vl_start_args(h, c->exe, v, 0, NULL, 0, args, store, err, sizeof err);
    if (n > 0) {   /* -control pipe:ID has no token; the extra options may have one */
        for (int i = 0; i < n; i++) { mgr_secret_hide(args[i], hid[i], MGR_PATH); args[i] = hid[i]; }
        vl_cmdline_text(args, n, line, sizeof line);
        vl_line("Start command:", line);
    } else vl_line("Start command:", err);
    return 0;
}

/* ------------------------------------------------------------ set */
/* text from vm.cfg (untrusted) to the terminal: through term_filter() */
static void vl_say(FILE *f, const char *s)
{
    TermFilter tf;
    uint8_t ob[TF_SEQ_MAX + 2];
    memset(&tf, 0, sizeof tf);
    for (; *s; s++) {
        size_t k = term_filter(&tf, (uint8_t)*s, ob);
        if (k) fwrite(ob, 1, k, f);
    }
}
/* what each key takes, for --list (the rest: vslop's option of that name) */
static const struct { const char *key, *what; } vl_set_help[] = {
    { "name", "the name shown" }, { "note", "one line of description" },
    { "os", "windows11, linux, linux-secure, other" }, { "icon", "windows, linux, dos, other" },
    { "m", "memory in MB, 16 to 1048576" }, { "smp", "CPUs, 1 to 64" }, { "max-cpus", "the most CPUs while it runs (Linux guests), 1 to 64" }, { "cpu-limit", "percent of this computer's CPU time, 1 to 100" }, { "boot", "a, c, d in order (e.g. dc)" },
    { "bios", "firmware file (OVMF); empty: the built-in BIOS" }, { "tpm", "TPM state file, or none" },
    { "hda", "boot disk (format 1)" }, { "cdrom", "boot CD (format 1)" },
    { "disk", "FILE[,bus=ide|ahci|virtio][,media=disk|cdrom][,ro]; repeat for more" },
    { "net", "user[,host][,restrict=internet][,model=virtio|e1000e], or none; repeat for more cards" },
    { "share", "TAG=FOLDER[,ro][,uid=N][,gid=N][,reserve=MB]; repeat for more" },
    { "usb-device", "VID:PID[,serial=S][,server=127.0.0.1[:PORT]]; repeat for more" },
    { "usbdev", "[usbip:HOST[:PORT],busid=]ID; repeat for more" },
    { "usb", "on or off" }, { "nested", "on or off" }, { "kbd", "us or fi" },
    { "control", "PORT,token=SECRET (8 or more characters)" }, { "vnc", "[ADDR:]PORT[,password=FILE]" },
    { "uuid", "SMBIOS UUID xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" },
    { "tpm-protect", "user (the TPM state encrypted for this Windows user, bound to uuid) or none" },
};
typedef struct { const char *key; FILE *f; int n; } VlSetShow;
static int vl_set_show_one(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    VlSetShow *s = (VlSetShow *)ctx;
    (void)line; (void)err; (void)errn;
    if (strcmp(mgr_set_canon(key), s->key)) return 1;
    fputs(s->n++ ? ", " : "", s->f);
    vl_say(s->f, val ? val : "on");
    return 1;
}
/* every key with the VM's value(s) now, as vm.cfg would be written */
static int vl_set_list(const VlVm *v)
{
    static char text[CFG_MAX_FILE + 1], copy[CFG_MAX_FILE + 1];
    char err[300];
    if (!mgr_vm_write(&v->vm, text, sizeof text - 1, err, sizeof err)) { fprintf(stderr, "vslop: %s\n", err); return 1; }
    printf("vslop set \"");
    vl_say(stdout, vl_name(v));
    printf("\" KEY=VALUE ...  (an empty VALUE removes the key: vslop's default)\n");
    for (size_t i = 0; i < sizeof cfg_opts / sizeof cfg_opts[0]; i++) {
        const char *k = cfg_opts[i].key, *what = NULL;
        if (cfg_opts[i].kind == CFG_GONE || cfg_opts[i].kind == CFG_FORMAT || strcmp(mgr_set_canon(k), k)) continue;
        for (size_t j = 0; j < sizeof vl_set_help / sizeof vl_set_help[0]; j++) if (!strcmp(vl_set_help[j].key, k)) what = vl_set_help[j].what;
        VlSetShow s = { k, stdout, 0 };
        printf("  %-16s ", k);
        size_t n = strlen(text);
        memcpy(copy, text, n + 1);
        cfg_lex(copy, n, vl_set_show_one, &s, err, sizeof err);
        if (!s.n) printf("-");
        if (what) printf("   (%s)\n", what);
        else printf("   (as vslop's -%s)\n", k);
    }
    return 0;
}

/* -tpm-protect user binds the TPM's encrypted state to the VM's UUID
 * (mgr_uuid_change_ok()): what the state file holds now decides */
static int vl_tpm_state(const VmlibHost *h, const VlVm *v)
{
    char tb[MGR_PATH], p[MGR_PATH];
    const char *tf = mgr_tpm_file(&v->vm, tb, sizeof tb);
    if (!tf) return MGR_TPMS_NONE;
    if (!mgr_join(v->dir, tf, p, sizeof p) || !h->read_file) return MGR_TPMS_UNKNOWN;
    if (!h->is_file(p)) return MGR_TPMS_NONE;   /* not made yet: the next start makes it with the new UUID */
    size_t n = 0;
    char *b = h->read_file(p, 32u << 20, &n);   /* tpm_file.h: TPMF_STATE_MAX, 16 MB */
    int st = mgr_tpm_state_of(b, n);
    free(b);
    return st;
}
static int vl_uuid_change_ok(const VmlibHost *h, const VlVm *v, const MgrVm *nw, char *why, size_t whyn)
{
    const char *a = mgr_other_get(&v->vm, "uuid"), *b = mgr_other_get(nw, "uuid");
    if ((!a && !b) || (a && b && !strcmp(a, b))) return 1;   /* unchanged: the file need not be read */
    return mgr_uuid_change_ok(&v->vm, nw, vl_tpm_state(h, v), why, whyn);
}

static int vl_set(VlCtx *c, VlVm *v)
{
    const VmlibHost *h = c->h;
    long pid;
    char why[600];
    if (!v->ok) { fprintf(stderr, "vslop: %s: %s (fix it by hand first)\n", v->dir, v->err); return 1; }
    if (c->list) return vl_set_list(v);
    if (!c->npass) { fprintf(stderr, "usage: vslop set NAME KEY=VALUE [KEY=VALUE...]   (vslop set NAME --list shows the keys)\n"); return 1; }
    int st = vl_state(h, v, &pid);
    if (vl_up(st)) {   /* vslop reads vm.cfg at start: a change now would not apply, and the manager may write it too */
        fprintf(stderr, "vslop: \"%s\" is %s: power it off to change its settings (vslop stop \"%s\")\n", vl_name(v), vl_state_names[st], vl_name(v));
        return 1;
    }
    if (st == VL_SAVED) {   /* the saved state holds the old settings: its resume would be refused */
        fprintf(stderr, "vslop: \"%s\" has a saved state, taken with its settings as they are: start it and shut it down first,\n"
                        "  or discard the saved state (vslop snapshot \"%s\" delete \"%s\")\n", vl_name(v), vl_name(v), MGR_SAVED_NAME);
        return 1;
    }
    if (!h->save_file) { fprintf(stderr, "vslop set: not supported by this build\n"); return 1; }
    static MgrVm vm;
    vm = v->vm;
    char seen[8][CFG_MAX_KEY + 1];
    int nseen = 0;
    for (int i = 0; i < c->npass; i++) {
        char key[CFG_MAX_KEY + 1], opt[CFG_MAX_KEY + 2], arg[MGR_PATH];
        const char *w = c->pass[i], *eq = strchr(w, '=');
        while (*w == '-') w++;
        size_t kl = eq ? (size_t)(eq - w) : 0;
        if (!eq || !kl || kl > CFG_MAX_KEY || eq < w) {
            fprintf(stderr, "vslop set: \"%s\": KEY=VALUE (vslop set NAME --list shows the keys)\n", c->pass[i]);
            return 1;
        }
        for (size_t k = 0; k < kl; k++) key[k] = (char)tolower((unsigned char)w[k]);
        key[kl] = 0;
        const char *val = eq + 1, *ck = mgr_set_canon(key);
        int first = 1;
        for (int k = 0; k < nseen; k++) if (!strcmp(seen[k], ck)) first = 0;
        if (first && mgr_set_is_list(ck) && nseen < 8) mgr_copy(seen[nseen++], sizeof seen[0], ck);
        if (!mgr_set_key(&vm, key, val, first, why, sizeof why)) {
            fprintf(stderr, "vslop set: %s: %s\n", key, why);
            return 1;
        }
        if (h->check_opt && mgr_set_check_args(v->dir, key, val, opt, sizeof opt, arg, sizeof arg)) {
            char *args[3] = { (char *)"vslop", opt, arg };
            if (!h->check_opt(3, args, why, sizeof why)) {
                fprintf(stderr, "vslop set: %s: ", key);
                vl_say(stderr, why);   /* the option's message quotes the value */
                fputc('\n', stderr);
                return 1;
            }
        }
    }
    if (!mgr_set_finish(&vm, why, sizeof why)) { fprintf(stderr, "vslop set: %s\n", why); return 1; }
    if (!vl_uuid_change_ok(h, v, &vm, why, sizeof why)) { fprintf(stderr, "vslop set: uuid: %s\n", why); return 1; }
    MgrVnc x;
    if (vm.vnc[0] && mgr_vnc_parse(vm.vnc, &x) && x.password[0]) {   /* the Settings dialog's check */
        char pw[MGR_PATH];
        if (!mgr_join(v->dir, x.password, pw, sizeof pw) || !h->is_file(pw)) {
            fprintf(stderr, "vslop set: vnc: the password file %s does not exist\n", x.password);
            return 1;
        }
    }
    /* written as the manager writes it, and read back before it replaces vm.cfg */
    static char text[CFG_MAX_FILE + 1], copy[CFG_MAX_FILE + 1];
    static MgrVm back;
    char cfg[MGR_PATH];
    mgr_vm_relative(&vm, v->dir);   /* as the manager saves: paths inside the VM's folder relative to it */
    if (!mgr_vm_write(&vm, text, sizeof text - 1, why, sizeof why)) { fprintf(stderr, "vslop set: %s\n", why); return 1; }
    size_t n = strlen(text);
    memcpy(copy, text, n + 1);
    memset(&back, 0, sizeof back);
    if (n > CFG_MAX_FILE || !mgr_vm_parse(copy, n, &back, why, sizeof why)) {
        fprintf(stderr, "vslop set: the new vm.cfg would not read back (%s); nothing changed\n", n > CFG_MAX_FILE ? "too large" : why);
        return 1;
    }
    if (!mgr_join(v->dir, "vm.cfg", cfg, sizeof cfg) || !h->save_file(cfg, text, n)) {
        fprintf(stderr, "vslop set: cannot write %s; nothing changed\n", cfg);
        return 1;
    }
    printf("Changed \"");
    vl_say(stdout, vl_name(v));
    printf("\":");
    for (int i = 0; i < c->npass; i++) { printf(" "); vl_say(stdout, c->pass[i]); }
    printf("\n");
    return 0;
}

/* ------------------------------------------------------------ help */
/* ------------------------------------------------------------ clone */
/* vslop clone NAME NEWNAME: plan here (names, the new vm.cfg), files in
 * h->clone (disk/disk_copy.h). The new VM: its writable disks copied as
 * they are now (no snapshots), a floppy, the UEFI variables and
 * manager.cfg copied; a new TPM (its state not copied: a new machine,
 * new keys), a new SMBIOS UUID; CDs, read-only disks, firmware, kernel,
 * shared folders and the like named by absolute path (the same files);
 * output folders (snapdir, capture-dir, agent-dir, audio's WAV file)
 * stay relative: the clone's own. */
typedef struct {
    DcJob job[DC_JOBS_MAX];
    char src[DC_JOBS_MAX][MGR_PATH], dst[DC_JOBS_MAX][MGR_PATH];
    int n;
    char used[DC_JOBS_MAX + 4][MGR_PATH];   /* file names taken in the new folder */
    int nused;
} VlClone;
/* a file name for the new folder from path's last part, unique ("disk-2.vdi") */
static int vl_clone_name(VlClone *k, const char *path, const char *ext, char *out, size_t outn)
{
    char base[MGR_PATH];
    snprintf(base, sizeof base, "%s", vl_base(path));
    char *dot = strrchr(base, '.');
    if (ext && dot) *dot = 0;
    for (int i = 1; i < 100; i++) {
        char suf[16] = "";
        const char *e = ext ? ext : "";
        if (i > 1) snprintf(suf, sizeof suf, "-%d", i);
        char *d2 = ext ? NULL : strrchr(base, '.');
        int w = d2 && d2 != base ? snprintf(out, outn, "%.*s%s%s", (int)(d2 - base), base, suf, d2)
                                 : snprintf(out, outn, "%s%s%s", base, suf, e);
        if (w < 0 || (size_t)w >= outn || !out[0] || out[0] == '.') return 0;
        int taken = !vl_casecmp(out, "vm.cfg") || !vl_casecmp(out, "manager.cfg") || !vl_casecmp(out, "snapshots.cfg") ||
                    !vl_casecmp(out, MGR_LABELS_FILE);
        for (int j = 0; j < k->nused && !taken; j++) taken = !vl_casecmp(k->used[j], out);
        if (taken) continue;
        if (k->nused < DC_JOBS_MAX + 4) snprintf(k->used[k->nused++], MGR_PATH, "%s", out);
        return 1;
    }
    return 0;
}
/* a copy job for the file vm.cfg names as *val (relative to dir); *val
 * becomes the copy's name in the new folder */
static int vl_clone_job(VlClone *k, const char *dir, char *val, size_t valn, int kind, const char *ext)
{
    if (k->n >= DC_JOBS_MAX) return 0;
    if (!mgr_join(dir, val, k->src[k->n], MGR_PATH) || !vl_clone_name(k, val, ext, k->dst[k->n], MGR_PATH)) return 0;
    k->job[k->n].src = k->src[k->n];
    k->job[k->n].dst = k->dst[k->n];
    k->job[k->n].kind = kind;
    snprintf(val, valn, "%s", k->dst[k->n]);
    k->n++;
    return 1;
}
/* --linked: the disk vm.cfg names as *val stays the source's; *val becomes
 * the absolute path of the image snapshot c->linked froze for it, on
 * which the clone's differencing image goes (dcopy_clone()) */
static int vl_link_job(const VlCtx *c, VlClone *k, const char *dir, char *val, size_t valn, char *why, size_t whyn)
{
    if (k->n >= DC_JOBS_MAX) { snprintf(why, whyn, "more than %d disks", DC_JOBS_MAX); return 0; }
    if (!mgr_join(dir, val, k->src[k->n], MGR_PATH)) { snprintf(why, whyn, "a path too long"); return 0; }
    if (!c->h->linked_image(dir, c->linked, k->src[k->n], k->dst[k->n], MGR_PATH, why, whyn)) return 0;
    if (strlen(k->dst[k->n]) >= valn) { snprintf(why, whyn, "a path too long"); return 0; }
    k->job[k->n].src = k->src[k->n];
    k->job[k->n].dst = k->dst[k->n];
    k->job[k->n].kind = DC_LINK;
    snprintf(val, valn, "%s", k->dst[k->n]);
    k->n++;
    return 1;
}
static int vl_abs(const char *dir, char *val, size_t valn)
{
    char t[MGR_PATH];
    if (!val[0] || mgr_path_abs(val)) return 1;
    if (!mgr_join(dir, val, t, sizeof t) || strlen(t) >= valn) return 0;
    snprintf(val, valn, "%s", t);
    return 1;
}
static int vl_ends(const char *s, const char *e)
{
    size_t n = strlen(s), m = strlen(e);
    return n > m && !vl_casecmp(s + n - m, e);
}

static int vl_clone(VlCtx *c, VlVm *v, const char *newname)
{
    const VmlibHost *h = c->h;
    char why[600], dst[MGR_PATH], tmp[MGR_PATH], tname[MGR_NAME + 16];
    if (!v->ok) { fprintf(stderr, "vslop clone: \"%s\": %s\n", vl_name(v), v->err); return 1; }
    if (!h->clone || !h->random) { fprintf(stderr, "vslop clone: not built in\n"); return 1; }
    long pid;
    int st = vl_state(h, v, &pid);
    if (vl_up(st)) {
        fprintf(stderr, "vslop clone: \"%s\" is %s: shut it down first (its disks change while it runs)\n", vl_name(v), vl_state_names[st]);
        return 1;
    }
    if (!mgr_name_ok(newname, why, sizeof why)) { fprintf(stderr, "vslop clone: \"%s\": %s\n", newname, why); return 1; }
    VlVm *all;
    int n = vl_scan(h, c->lib, &all), clash = 0;
    for (int i = 0; i < n; i++) clash |= !vl_casecmp(vl_name(&all[i]), newname) || !vl_casecmp(all[i].folder, newname);
    free(all);
    snprintf(tname, sizeof tname, ".%s.clone", newname);
    if (clash || !mgr_join(c->lib, newname, dst, sizeof dst) || h->is_dir(dst) || h->is_file(dst) ||
        !mgr_join(c->lib, tname, tmp, sizeof tmp)) {
        fprintf(stderr, "vslop clone: the library has a VM or folder named \"%s\" already\n", newname);
        return 1;
    }
    static MgrVm nv;
    static VlClone k;
    memset(&k, 0, sizeof k);
    nv = v->vm;
    const char *dir = v->dir;
    int ok = mgr_copy(nv.name, sizeof nv.name, newname);
    if (c->linked && !h->linked_image) { fprintf(stderr, "vslop clone: --linked is not built in\n"); return 1; }
    if (c->linked) {   /* the disks it writes: differencing images on the snapshot's (dcopy_clone()) */
        why[0] = 0;
        if (ok && nv.hda[0]) ok = vl_link_job(c, &k, dir, nv.hda, sizeof nv.hda, why, sizeof why);
        for (int i = 0; ok && i < nv.ndisk; i++) {
            MgrDisk *d = &nv.disk[i];
            if (d->cdrom || d->ro) ok = vl_abs(dir, d->file, sizeof d->file);
            else ok = vl_link_job(c, &k, dir, d->file, sizeof d->file, why, sizeof why);
        }
        if (!ok) {
            fprintf(stderr, "vslop clone --linked \"");
            vl_say(stderr, c->linked);
            fprintf(stderr, "\": ");
            vl_say(stderr, why[0] ? why : "out of memory");
            fprintf(stderr, "\n");
            return 1;
        }
    }
    /* the disks it writes: copied; CDs and read-only disks: the same files */
    if (ok && nv.hda[0] && !c->linked) ok = vl_clone_job(&k, dir, nv.hda, sizeof nv.hda, DC_DISK, vl_ends(nv.hda, ".vbox") ? ".vdi" : NULL);
    for (int i = 0; ok && i < nv.ndisk && !c->linked; i++) {
        MgrDisk *d = &nv.disk[i];
        if (d->cdrom || d->ro) ok = vl_abs(dir, d->file, sizeof d->file);
        else ok = vl_clone_job(&k, dir, d->file, sizeof d->file, DC_DISK, vl_ends(d->file, ".vbox") ? ".vdi" : NULL);
    }
    ok = ok && vl_abs(dir, nv.bios, sizeof nv.bios) && vl_abs(dir, nv.cdrom, sizeof nv.cdrom);
    /* a TPM of its own: the state is not copied (vslop makes a new one) */
    if (ok && nv.tpm[0] && strcmp(nv.tpm, "none")) ok = vl_clone_name(&k, nv.tpm, NULL, nv.tpm, sizeof nv.tpm);
    for (int i = 0; ok && i < nv.nshare; i++) {
        MgrShare sh;
        ok = mgr_share_parse(nv.share[i], &sh) && vl_abs(dir, sh.dir, sizeof sh.dir) && mgr_share_format(&sh, nv.share[i], sizeof nv.share[i]);
    }
    if (ok && nv.vnc[0]) {
        MgrVnc x;
        ok = mgr_vnc_parse(nv.vnc, &x) && vl_abs(dir, x.password, sizeof x.password) && mgr_vnc_format(&x, nv.vnc, sizeof nv.vnc);
    }
    for (int i = 0; ok && i < nv.nother; i++) {
        MgrOther *o = &nv.other[i];
        if (!o->has_val || !o->val[0]) continue;
        if (!strcmp(o->key, "fda")) ok = vl_clone_job(&k, dir, o->val, sizeof o->val, DC_FILE, NULL);
        else if (!strcmp(o->key, "bios-vars")) {
            char p[MGR_PATH];
            if (mgr_join(dir, o->val, p, sizeof p) && h->is_file(p)) ok = vl_clone_job(&k, dir, o->val, sizeof o->val, DC_FILE, NULL);
            else ok = vl_clone_name(&k, o->val, NULL, o->val, sizeof o->val);
        } else if (!strcmp(o->key, "snapdir") || !strcmp(o->key, "capture-dir") || !strcmp(o->key, "agent-dir")) continue;
        else if (cfg_find_opt(o->key) && cfg_find_opt(o->key)->kind == CFG_PATH) ok = vl_abs(dir, o->val, sizeof o->val);
    }
    char mcfg[MGR_PATH];
    if (ok && mgr_join(dir, "manager.cfg", mcfg, sizeof mcfg) && h->is_file(mcfg)) {
        char name[32] = "manager.cfg";
        ok = vl_clone_job(&k, dir, name, sizeof name, DC_FILE, NULL);
        if (ok) snprintf(k.dst[k.n - 1], MGR_PATH, "manager.cfg");
    }
    if (ok && mgr_join(dir, MGR_LABELS_FILE, mcfg, sizeof mcfg) && h->is_file(mcfg)) {   /* the group and tags go along */
        char name[32] = MGR_LABELS_FILE;
        ok = vl_clone_job(&k, dir, name, sizeof name, DC_FILE, NULL);
        if (ok) snprintf(k.dst[k.n - 1], MGR_PATH, MGR_LABELS_FILE);
    }
    if (!ok) { fprintf(stderr, "vslop clone: \"%s\": more than %d files to copy, or a path too long\n", vl_name(v), DC_JOBS_MAX); return 1; }
    /* a new machine to the guest: a new SMBIOS UUID */
    uint8_t r[16];
    char u[40];
    if (!h->random(r, sizeof r)) { fprintf(stderr, "vslop clone: no random numbers from the host\n"); return 1; }
    mgr_uuid_from(r, u, sizeof u);
    if (!mgr_other_set(&nv, "uuid", u)) { fprintf(stderr, "vslop clone: vm.cfg has too many keys\n"); return 1; }
    /* and new MAC addresses (two VMs on one network must not share one), unless --keep-mac */
    for (int i = -1; i < nv.nnic && !c->keep_mac; i++) {
        char *net = i < 0 ? nv.net : nv.nic[i], mac[24];
        size_t netn = i < 0 ? sizeof nv.net : sizeof nv.nic[i];
        if (!net[0] || !strcmp(net, "none")) continue;
        uint8_t m[3];
        if (!h->random(m, sizeof m)) { fprintf(stderr, "vslop clone: no random numbers from the host\n"); return 1; }
        snprintf(mac, sizeof mac, "52:54:00:%02x:%02x:%02x", m[0], m[1], m[2]);
        if (!mgr_net_mac(net, netn, mac)) { fprintf(stderr, "vslop clone: a net line is too long for a mac= (%s)\n", net); return 1; }
    }
    static char out[CFG_MAX_FILE + 1], back[CFG_MAX_FILE + 1];
    static MgrVm chk;
    if (!mgr_vm_write(&nv, out, sizeof out, why, sizeof why)) { fprintf(stderr, "vslop clone: %s\n", why); return 1; }
    size_t len = strlen(out);
    memcpy(back, out, len + 1);
    if (!mgr_vm_parse(back, len, &chk, why, sizeof why)) { fprintf(stderr, "vslop clone: the new vm.cfg does not read back: %s\n", why); return 1; }
    DcPlan plan;
    memset(&plan, 0, sizeof plan);
    plan.src_dir = v->dir; plan.tmp_dir = tmp; plan.dst_dir = dst;
    plan.job = k.job; plan.njob = k.n;
    plan.cfg = out; plan.ncfg = len;
    plan.linked = c->linked;
    plan.dst_name = newname;
    if (!h->clone(&plan, why, sizeof why)) {
        fprintf(stderr, "vslop clone: ");
        vl_say(stderr, why);
        fprintf(stderr, "; nothing was made\n");
        return 1;
    }
    printf("Cloned \"");
    vl_say(stdout, vl_name(v));
    printf("\" as \"");
    vl_say(stdout, newname);
    printf("\" in ");
    vl_say(stdout, dst);
    if (c->linked) {
        printf(" (linked to snapshot \"");
        vl_say(stdout, c->linked);
        printf("\")");
    }
    printf("\n");
    /* a new SMBIOS UUID and a TPM of its own: the source's TPM state - and
     * with tpm-protect = user, sealed with the source's UUID, it could not
     * open in the clone anyway - is not copied */
    int ts = vl_tpm_state(h, v);
    if (ts != MGR_TPMS_NONE)
        printf("Note: the TPM's state is not copied%s: the clone starts with a new, empty TPM. A Windows guest that\n"
               "  uses BitLocker asks for its recovery key at the clone's first start; Windows Hello PINs are set up again.\n",
               ts == MGR_TPMS_SEALED ? " (it is encrypted for this Windows user and bound to the source's UUID)" : "");
    return 0;
}

/* ------------------------------------------------------------ import */
/* vslop import FILE.ova|FILE.ovf: plan here (the VM's name, its files'
 * names, vm.cfg from the descriptor - disk/ovf.h says what is read),
 * files in h->ova_import (disk/ova.h). The descriptor and every name in
 * it are the package's (untrusted): printed through vl_say(), file names
 * made from them only of letters, digits, '-', '_', '.' and spaces. */
#define VL_IMP_FILES (OVF_DISKS + 4)
typedef struct { char used[VL_IMP_FILES][MGR_PATH]; int n; char out[OVF_DISKS][MGR_PATH]; } VlImp;

/* text as a file name's stem: at most keep bytes, the other characters '_' */
static void vl_imp_stem(const char *in, char *out, size_t outn, size_t keep)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 1 < outn && o < keep; p++)
        out[o++] = isalnum(*p) || *p == '-' || *p == '_' || *p == '.' || *p == ' ' ? (char)*p : '_';
    out[o] = 0;
    while (o && (out[o - 1] == '.' || out[o - 1] == ' ')) out[--o] = 0;
    size_t lead = strspn(out, ". ");
    memmove(out, out + lead, strlen(out + lead) + 1);
}
/* stem + ext, unique in the new folder (case ignored), not one of the VM's own files */
static int vl_imp_name(VlImp *k, const char *stem, const char *ext, char *out, size_t outn)
{
    static const char *const own[] = { "vm.cfg", "manager.cfg", "snapshots.cfg", MGR_LABELS_FILE, "OVMF_VARS.fd", "tpm.state",
                                       "console.log", "console.old.log", "running.pid", "linked-clones.cfg" };
    for (int i = 1; i < 100; i++) {
        char suf[16] = "";
        if (i > 1) snprintf(suf, sizeof suf, "-%d", i);
        int w = snprintf(out, outn, "%s%s%s", stem, suf, ext);
        if (w < 0 || (size_t)w >= outn) return 0;
        int taken = 0;
        for (size_t j = 0; j < sizeof own / sizeof own[0]; j++) taken |= !vl_casecmp(out, own[j]);
        for (int j = 0; j < k->n; j++) taken |= !vl_casecmp(out, k->used[j]);
        if (taken) continue;
        /* out may be k->out[i]: copied with memcpy, as snprintf() from one
         * member of *k into another trips newer GCCs' -Wrestrict */
        if (k->n < VL_IMP_FILES && (size_t)w < MGR_PATH) memcpy(k->used[k->n++], out, (size_t)w + 1);
        return 1;
    }
    return 0;
}
/* the copy's name for disk i of the appliance */
static int vl_imp_disk_name(VlImp *k, const OvfDisk *d, int i)
{
    char stem[80], ext[16] = ".vdi";
    vl_imp_stem(d->href, stem, sizeof stem, 64);
    char *dot;
    if (d->gzip && vl_ends(stem, ".gz")) stem[strlen(stem) - 3] = 0;
    if (d->cdrom) {
        dot = strrchr(stem, '.');
        snprintf(ext, sizeof ext, "%s", dot && strlen(dot) <= 5 && dot[1] ? dot : ".iso");
        if (dot) *dot = 0;
    } else if ((dot = strrchr(stem, '.'))) *dot = 0;
    if (!stem[0]) snprintf(stem, sizeof stem, "%s%d", d->cdrom ? "cd" : "disk", i + 1);
    return vl_imp_name(k, stem, ext, k->out[i], MGR_PATH);
}
/* the appliance's name as a VM name: what mgr_name_ok() refuses replaced */
static void vl_imp_vm_name(const char *in, const char *file, char *out, size_t outn)
{
    char t[MGR_NAME];
    size_t o = 0;
    const char *src = in[0] ? in : vl_base(file);
    for (const unsigned char *p = (const unsigned char *)src; *p && o + 4 < sizeof t; p++) {
        if (*p >= 0x80) {   /* keep whole UTF-8 characters (the reader checked them), not invisible ones */
            size_t l = *p >= 0xF0 ? 4 : *p >= 0xE0 ? 3 : 2, q = 0;
            while (q < l && p[q]) q++;
            if (q < l || o + l + 1 >= sizeof t) break;
            unsigned cp = *p & (0x7Fu >> l);
            for (size_t j = 1; j < l; j++) cp = cp << 6 | (p[j] & 0x3Fu);
            if (mgr_lbl_hidden_cp(cp)) t[o++] = '_';   /* U+202E and friends would disguise the name */
            else { memcpy(t + o, p, l); o += l; }
            p += l - 1;
            continue;
        }
        t[o++] = *p < 0x20 || *p == 0x7F || strchr("\\/:*?\"<>|", *p) ? '_' : (char)*p;
    }
    t[o] = 0;
    if (!in[0]) { char *dot = strrchr(t, '.'); if (dot && dot != t) *dot = 0; }   /* the file's name without .ova */
    while (o && (t[o - 1] == '.' || t[o - 1] == ' ')) t[--o] = 0;
    size_t lead = strspn(t, " ");
    char why[200];
    snprintf(out, outn, "%s", t + lead);
    if (!mgr_name_ok(out, why, sizeof why)) {
        size_t l = strlen(out);
        if (l && l + 4 < outn) snprintf(out + l, outn - l, " VM");   /* "CON" and friends */
        if (!mgr_name_ok(out, why, sizeof why)) snprintf(out, outn, "Imported appliance");
    }
}
/* 1 = the firmware file name (core/fw_bundled.h) is where vslop looks for
 * bundled:NAME - next to it, or in its firmware/ folder (core/options.c) */
static int vl_imp_bundled(const VmlibHost *h, const char *name)
{
    char dir[MGR_PATH], sub[MGR_PATH], f[MGR_PATH];
    mgr_dirname(h->exe, dir, sizeof dir);
    if (!dir[0] || !fw_bundled_name(name)) return 0;
    if (mgr_join(dir, name, f, sizeof f) && h->is_file(f)) return 1;
    return mgr_join(dir, "firmware", sub, sizeof sub) && mgr_join(sub, name, f, sizeof f) && h->is_file(f);
}
/* UEFI firmware for the new VM: bios, and the variables' template (""
 * none: a single legacy file). The firmware that comes with vslop is
 * written as bundled:NAME, so the VM keeps working when vslop moves (a
 * new version unpacked elsewhere); --firmware's files as given. */
static int vl_imp_fw(VlCtx *c, int sb, char *bios, char *tpl, char *why, size_t whyn)
{
    const VmlibHost *h = c->h;
    const char *vars = sb ? "OVMF_VARS_4M.ms.fd" : "OVMF_VARS.fd";
    bios[0] = tpl[0] = 0;
    if (c->firmware) {
        if (!h->full_path(c->firmware, bios, MGR_PATH) || !h->is_file(bios)) { snprintf(why, whyn, "--firmware %s: no such file", c->firmware); return 0; }
        if (c->vars_tpl && (!h->full_path(c->vars_tpl, tpl, MGR_PATH) || !h->is_file(tpl))) { snprintf(why, whyn, "--vars-template %s: no such file", c->vars_tpl); return 0; }
    } else {
        if (vl_imp_bundled(h, "OVMF_CODE.fd") && vl_imp_bundled(h, vars)) {
            snprintf(bios, MGR_PATH, FW_BUNDLED_PREFIX "OVMF_CODE.fd");
            snprintf(tpl, MGR_PATH, FW_BUNDLED_PREFIX "%s", vars);
        } else if (c->ovmf[0] && h->is_file(c->ovmf)) snprintf(bios, MGR_PATH, "%s", c->ovmf);
        else {
            snprintf(why, whyn, "the appliance boots with UEFI, and no UEFI firmware was found (OVMF_CODE.fd and OVMF_VARS.fd next to vslop or in its firmware folder, "
                                "or vslop-manager's firmware setting): give --firmware OVMF_CODE.fd [--vars-template OVMF_VARS.fd]");
            return 0;
        }
    }
    if (sb && !tpl[0]) {
        snprintf(why, whyn, "the appliance asks for Secure Boot, which needs a variables template with Microsoft's keys (OVMF_VARS_4M.ms.fd next to vslop, "
                            "or --vars-template FILE); --no-secure-boot imports it without");
        return 0;
    }
    return 1;
}
static void vl_imp_print(FILE *f, const char *label, const char *text)
{
    fprintf(f, "  %-10s", label);
    vl_say(f, text);
    fprintf(f, "\n");
}
/* vm and k into nv (the new vm.cfg); 0 = why */
static int vl_imp_vm(VlCtx *c, const OvfVm *vm, VlImp *k, const char *name, const char *file, MgrVm *nv, char *why, size_t whyn)
{
    memset(nv, 0, sizeof *nv);
    int win = vm->os == OVF_OS_WINDOWS, lin = vm->os == OVF_OS_LINUX;
    int sb = vm->secure_boot && !c->no_sb;
    snprintf(nv->name, sizeof nv->name, "%s", name);
    snprintf(nv->os, sizeof nv->os, "%s", vm->efi ? (win ? "windows11" : "linux") : "other");
    if (win || lin) snprintf(nv->icon, sizeof nv->icon, "%s", win ? "windows" : "linux");
    nv->ram_mb = vm->ram_mb ? (unsigned)vm->ram_mb : win ? 4096u : lin ? 2048u : 512u;
    nv->cpus = vm->cpus ? vm->cpus : 1;
    char tpl[MGR_PATH] = "";
    if (vm->efi && !vl_imp_fw(c, sb, nv->bios, tpl, why, whyn)) return 0;
    int hd = 0, cd = 0;
    const char *hd_bus = NULL;
    for (int i = 0; i < vm->ndisk; i++) {
        const OvfDisk *d = &vm->disk[i];
        if (d->cdrom && !d->href[0]) continue;   /* an empty drive: vslop's CD drive is there without one */
        if (!d->cdrom && !hd) { snprintf(nv->hda, sizeof nv->hda, "%s", k->out[i]); hd_bus = d->bus; hd = 1; continue; }
        if (d->cdrom && !cd) { snprintf(nv->cdrom, sizeof nv->cdrom, "%s", k->out[i]); cd = 1; continue; }
        if (nv->ndisk >= MGR_DISKS) { k->out[i][0] = 0; continue; }   /* said in the notes by the caller */
        MgrDisk *m = &nv->disk[nv->ndisk++];
        snprintf(m->file, sizeof m->file, "%s", k->out[i]);
        snprintf(m->bus, sizeof m->bus, "%s", d->cdrom ? (strcmp(d->bus, "ide") ? "ahci" : "ide") : strcmp(d->bus, "nvme") ? d->bus : "ahci");
        m->cdrom = d->cdrom;
    }
    if (!hd && cd) snprintf(nv->boot, sizeof nv->boot, "d");
    if (hd_bus && strcmp(hd_bus, vm->efi ? "ahci" : "ide") && !mgr_other_set(nv, "hd-bus", hd_bus)) goto full;
    for (int i = 0, e1k = 0; i < vm->nnic && i <= MGR_NICS; i++) {   /* vslop has one e1000e: the others virtio-net */
        char *n = i ? nv->nic[nv->nnic++] : nv->net;
        int e = !strcmp(vm->nic_model[i], "e1000e") && !e1k++;
        snprintf(n, MGR_NET, "user%s", e ? ",model=e1000e" : "");
    }
    nv->usb = vm->usb || win;   /* Windows: the tablet makes the pointer follow the host's */
    if (vm->audio && !mgr_audio_set(nv, 1)) goto full;
    if (vm->tpm || vm->win11) snprintf(nv->tpm, sizeof nv->tpm, "tpm.state");
    if (win && !mgr_other_set(nv, "rtc", "local")) goto full;
    if (tpl[0] && (!mgr_other_set(nv, "bios-vars", "OVMF_VARS.fd") || !mgr_other_set(nv, "bios-vars-from", tpl))) goto full;
    uint8_t r[16];   /* its own SMBIOS UUID, fixed for the VM's life (Windows activation ties to it) */
    char u[40];
    if (!c->h->random || !c->h->random(r, sizeof r)) { snprintf(why, whyn, "no random numbers from the host"); return 0; }
    mgr_uuid_from(r, u, sizeof u);
    if (!mgr_other_set(nv, "uuid", u)) goto full;
    char safe[200];
    vl_imp_stem(vl_base(file), safe, sizeof safe, 150);
    snprintf(nv->note, sizeof nv->note, "# Imported from the appliance %s by vslop import.\n", safe);
    return 1;
full:
    snprintf(why, whyn, "too many options for vm.cfg");
    return 0;
}
static int vl_import(VlCtx *c, const char *file)
{
    const VmlibHost *h = c->h;
    char path[MGR_PATH], why[1200], info[OVA_INFO];
    static OvfVm vm;
    uint8_t hash[32];
    if (!h->ova_read || !h->ova_import) { fprintf(stderr, "vslop import: not built in\n"); return 1; }
    if (!h->full_path(file, path, sizeof path) || !h->is_file(path)) { fprintf(stderr, "vslop import: %s: no such file\n", file); return 1; }
    if (!h->ova_read(path, &vm, hash, info, sizeof info, why, sizeof why)) {
        fprintf(stderr, "vslop import: ");
        vl_say(stderr, path);
        fprintf(stderr, ": ");
        vl_say(stderr, why);
        fprintf(stderr, "\n");
        return 1;
    }
    /* the name, and the folder */
    char name[MGR_NAME], dst[MGR_PATH], tmp[MGR_PATH], tname[MGR_NAME + 16];
    VlVm *all;
    int nall = vl_scan(h, c->lib, &all);
    if (c->imp_name) {
        if (!mgr_name_ok(c->imp_name, why, sizeof why)) { fprintf(stderr, "vslop import: \"%s\": %s\n", c->imp_name, why); free(all); return 1; }
        snprintf(name, sizeof name, "%s", c->imp_name);
    } else vl_imp_vm_name(vm.name, path, name, sizeof name);
    int found = 0;
    for (int t = 1; t < 100 && !found; t++) {
        char cand[MGR_NAME + 8];
        if (t == 1) snprintf(cand, sizeof cand, "%s", name);
        else if (c->imp_name) break;
        else snprintf(cand, sizeof cand, "%.*s %d", MGR_NAME - 8, name, t);
        int clash = 0;
        for (int i = 0; i < nall; i++) clash |= !vl_casecmp(vl_name(&all[i]), cand) || !vl_casecmp(all[i].folder, cand);
        snprintf(tname, sizeof tname, ".%s.import", cand);
        if (clash || !mgr_name_ok(cand, why, sizeof why) || !mgr_join(c->lib, cand, dst, sizeof dst) || h->is_dir(dst) || h->is_file(dst) ||
            !mgr_join(c->lib, tname, tmp, sizeof tmp)) continue;
        snprintf(name, sizeof name, "%.*s", MGR_NAME - 1, cand);   /* mgr_name_ok(): shorter */
        found = 1;
    }
    free(all);
    if (!found) {
        fprintf(stderr, "vslop import: the library has a VM or folder named \"");
        vl_say(stderr, name);
        fprintf(stderr, "\" already%s\n", c->imp_name ? "" : " (and its numbered names): give --name NAME");
        return 1;
    }
    /* the files' names */
    static VlImp k;
    memset(&k, 0, sizeof k);
    char notes[OVF_NOTES + 512];
    snprintf(notes, sizeof notes, "%s", vm.notes);
    int nhd = 0, ncd = 0;
    for (int i = 0; i < vm.ndisk; i++) {
        const OvfDisk *d = &vm.disk[i];
        if (d->cdrom && !d->href[0]) continue;
        int over = d->cdrom ? ncd++ >= 1 + MGR_DISKS : nhd++ >= 1 + MGR_DISKS;
        if (over) continue;
        if (!vl_imp_disk_name(&k, d, i)) { fprintf(stderr, "vslop import: no file name for disk %d\n", i + 1); return 1; }
    }
    static MgrVm nv;
    if (!vl_imp_vm(c, &vm, &k, name, path, &nv, why, sizeof why)) { fprintf(stderr, "vslop import: %s\n", why); return 1; }
    for (int i = 1, e1k = !strcmp(vm.nic_model[0], "e1000e"); i < vm.nnic; i++)
        if (!strcmp(vm.nic_model[i], "e1000e") && e1k++) {
            size_t o = strlen(notes);
            snprintf(notes + o, sizeof notes - o, "Network card %d becomes virtio-net: vslop has one Intel e1000e (the first such card).\n", i + 1);
        }
    for (int i = 0; i < vm.ndisk; i++)
        if ((vm.disk[i].href[0] || !vm.disk[i].cdrom) && !k.out[i][0]) {
            size_t o = strlen(notes);
            snprintf(notes + o, sizeof notes - o, "%s %d (%.80s) is not imported: a VM has at most %d drives besides its first disk and CD.\n",
                     vm.disk[i].cdrom ? "CD drive" : "Disk", i + 1, vm.disk[i].href, MGR_DISKS);
        }
    static char out[CFG_MAX_FILE + 1], back[CFG_MAX_FILE + 1];
    static MgrVm chk;
    if (!mgr_vm_write(&nv, out, sizeof out, why, sizeof why)) { fprintf(stderr, "vslop import: %s\n", why); return 1; }
    size_t len = strlen(out);
    memcpy(back, out, len + 1);
    if (!mgr_vm_parse(back, len, &chk, why, sizeof why)) { fprintf(stderr, "vslop import: the new vm.cfg does not read back: %s\n", why); return 1; }
    /* what will be made */
    static const char *const fam[] = { "other", "Windows", "Linux" };
    char line[MGR_PATH + 200];
    printf("%s \"", c->dry_run ? "Would import" : "Importing");
    vl_say(stdout, name);
    printf("\" into %s:\n", dst);
    snprintf(line, sizeof line, "%s (%s)%s%s%s", vm.os_text[0] ? vm.os_text : "not named", fam[vm.os], vm.efi ? ", UEFI" : ", BIOS",
             vm.efi && vm.secure_boot && !c->no_sb ? ", Secure Boot" : "", nv.tpm[0] ? ", TPM" : "");
    vl_imp_print(stdout, "System:", line);
    snprintf(line, sizeof line, "%d CPU%s, %u MB of memory%s%s", nv.cpus, nv.cpus == 1 ? "" : "s", nv.ram_mb, nv.usb ? ", USB" : "", vm.audio ? ", sound" : "");
    vl_imp_print(stdout, "Hardware:", line);
    for (int i = 0; i < vm.ndisk; i++) {
        const OvfDisk *d = &vm.disk[i];
        if (!k.out[i][0]) continue;
        char cap[32] = "";
        if (d->capacity >= (1ull << 30)) snprintf(cap, sizeof cap, ", %.1f GB", (double)d->capacity / 1073741824.0);
        else if (d->capacity) snprintf(cap, sizeof cap, ", %llu MB", (unsigned long long)(d->capacity >> 20));
        snprintf(line, sizeof line, "%s -> %s (%s%s%s)", d->href[0] ? d->href : "(new, empty)", k.out[i], d->cdrom ? "CD on " : "", d->bus, cap);
        vl_imp_print(stdout, d->cdrom ? "CD:" : "Disk:", line);
    }
    snprintf(line, sizeof line, "%d card%s, NAT%s", vm.nnic, vm.nnic == 1 ? "" : "s", vm.nnic ? (strcmp(vm.nic_model[0], "e1000e") ? " (virtio-net)" : vm.nnic > 1 ? " (the first an Intel e1000e)" : " (Intel e1000e)") : "");
    vl_imp_print(stdout, "Network:", line);
    if (nv.bios[0]) vl_imp_print(stdout, "Firmware:", nv.bios);
    for (const char *nl, *l = info; *l; l = nl + 1) {
        nl = strchr(l, '\n');
        if (!nl) break;
        char t[OVA_INFO];
        snprintf(t, sizeof t, "%.*s", (int)(nl - l), l);
        vl_imp_print(stdout, "Check:", t);
    }
    for (const char *nl, *l = notes; *l; l = nl + 1) {
        nl = strchr(l, '\n');
        if (!nl) break;
        char t[600];
        snprintf(t, sizeof t, "%.*s", (int)(nl - l < 599 ? nl - l : 599), l);
        vl_imp_print(stdout, "Note:", t);
    }
    fflush(stdout);
    if (c->dry_run) return 0;
    OvaPlan plan;
    memset(&plan, 0, sizeof plan);
    plan.path = path;
    plan.hash = hash;
    plan.lib_dir = c->lib;
    plan.tmp_dir = tmp;
    plan.dst_dir = dst;
    for (int i = 0; i < vm.ndisk; i++) plan.out[i] = k.out[i][0] ? k.out[i] : NULL;
    plan.cfg = out;
    plan.ncfg = len;
    if (!h->ova_import(&plan, why, sizeof why)) {
        fprintf(stderr, "vslop import: ");
        vl_say(stderr, why);
        fprintf(stderr, "; nothing was made\n");
        return 1;
    }
    printf("Imported \"");
    vl_say(stdout, name);
    printf("\" in ");
    vl_say(stdout, dst);
    printf("\n");
    return 0;
}

/* ------------------------------------------------------------ export */
/* vslop export NAME FILE.ova: plan here (vm.cfg's settings as an OvfVm,
 * which files are the disks), files in h->ova_export (disk/ova_export.h).
 * The summary also gives the commands that convert the VM's own disk
 * files by hand, and says what does not travel. vm.cfg's text (the name,
 * paths) is printed through vl_say(). */
static const char *vl_exp_bus(const MgrVm *vm, const char *bus)
{
    if (bus && bus[0]) return bus;
    const char *hb = mgr_other_get(vm, "hd-bus");
    return hb && hb[0] ? hb : vm->bios[0] ? "ahci" : "ide";
}
static int vl_exp_add(OvaExport *x, char src[][MGR_PATH], const char *dir, const char *file, const char *bus, int cdrom)
{
    OvfVm *o = &x->vm;
    if (o->ndisk >= OVF_DISKS) return 0;
    OvfDisk *d = &o->disk[o->ndisk];
    memset(d, 0, sizeof *d);
    snprintf(d->bus, sizeof d->bus, "%s", bus);
    d->cdrom = cdrom;
    if (!cdrom) {
        if (!mgr_join(dir, file, src[o->ndisk], MGR_PATH)) return 0;
        x->src[o->ndisk] = src[o->ndisk];
    }
    o->ndisk++;
    return 1;
}
/* the card's model from a net line ("user,model=e1000e"): "" none */
static void vl_exp_nic(OvfVm *o, const char *net)
{
    if (!net[0] || !strcmp(net, "none") || o->nnic >= OVF_NICS) return;
    snprintf(o->nic_model[o->nnic++], 8, "%s", strstr(net, "model=e1000e") ? "e1000e" : "virtio");
}
/* a VM of the HCS engine: always UEFI, Secure Boot unless switched off,
 * and its disk is the VHD made from vm.cfg's image once there is one
 * (hcs_disk_plan()): the image itself is what it was before that */
static int vl_exp_hcs(const VmlibHost *h, const VlVm *v, OvaExport *x, char src[][MGR_PATH], char *note, size_t noten)
{
    const char *eng = mgr_other_get(&v->vm, "engine"), *sb = mgr_other_get(&v->vm, "secure-boot");
    note[0] = 0;
    if (!eng || strcmp(eng, "hcs")) return 0;
    x->vm.efi = 1;
    x->vm.secure_boot = !(sb && !strcmp(sb, "off"));
    for (int i = 0; i < x->vm.ndisk; i++) {
        char vhd[MGR_PATH], e[300];
        if (!strcmp(x->vm.disk[i].bus, "ide")) snprintf(x->vm.disk[i].bus, sizeof x->vm.disk[i].bus, "ahci");   /* no bios line: vl_exp_bus() */
        if (x->vm.disk[i].cdrom || hcs_disk_plan(src[i], v->dir, vhd, sizeof vhd, e, sizeof e) != HCS_DISK_CONVERT || !h->is_file(vhd)) continue;
        snprintf(src[i], MGR_PATH, "%s", vhd);
        snprintf(note, noten, "The VM runs on the HCS engine: its disk is %s, made from vm.cfg's, and that is what is exported.\n", vhd);
    }
    return 1;
}
static int vl_exp_plan(const VmlibHost *h, const VlVm *v, OvaExport *x, char src[][MGR_PATH], char *notes, size_t notesn)
{
    const MgrVm *vm = &v->vm;
    OvfVm *o = &x->vm;
    size_t at = 0;
#define VL_NOTE(...) do { if (at < notesn) { int w_ = snprintf(notes + at, notesn - at, __VA_ARGS__); if (w_ > 0) at += (size_t)w_; } } while (0)
    memset(x, 0, sizeof *x);
    notes[0] = 0;
    snprintf(o->name, sizeof o->name, "%.*s", (int)sizeof o->name - 1, vl_name(v));
    int os = mgr_os_index(vm->os);
    o->os = os == MGR_OS_WIN11 ? OVF_OS_WINDOWS : os == MGR_OS_OTHER ? OVF_OS_OTHER : OVF_OS_LINUX;
    o->win11 = os == MGR_OS_WIN11;
    snprintf(o->os_text, sizeof o->os_text, "%s", os == MGR_OS_WIN11 ? "Windows11_64" : os == MGR_OS_OTHER ? "Other" : "Linux_64");
    o->cpus = vm->cpus > 0 ? vm->cpus : 1;
    o->ram_mb = vm->ram_mb ? vm->ram_mb : 512;
    o->efi = vm->bios[0] != 0;
    const char *vf = mgr_other_get(vm, "bios-vars-from");
    o->secure_boot = o->efi && vf && strstr(vf, ".ms.");   /* a template with Microsoft's keys */
    o->usb = vm->usb;
    const char *au = mgr_other_get(vm, "audio");
    o->audio = au && strcmp(au, "off") && strcmp(au, "none");
    vl_exp_nic(o, vm->net);
    for (int i = 0; i < vm->nnic; i++) vl_exp_nic(o, vm->nic[i]);
    const char *hb = vl_exp_bus(vm, NULL), *cdb = vm->bios[0] ? "ahci" : "ide";
    int ok = 1;
    if (vm->hda[0]) ok = vl_exp_add(x, src, v->dir, vm->hda, hb, 0);
    for (int i = 0; ok && i < vm->ndisk; i++) if (!vm->disk[i].cdrom) ok = vl_exp_add(x, src, v->dir, vm->disk[i].file, vl_exp_bus(vm, vm->disk[i].bus), 0);
    if (ok && vm->cdrom[0]) {
        ok = vl_exp_add(x, src, v->dir, "", cdb, 1);
        VL_NOTE("The CD image %s is not exported: the appliance has an empty CD drive.\n", vm->cdrom);
    }
    for (int i = 0; ok && i < vm->ndisk; i++)
        if (vm->disk[i].cdrom) {
            ok = vl_exp_add(x, src, v->dir, "", vm->disk[i].bus[0] ? vm->disk[i].bus : cdb, 1);
            VL_NOTE("The CD image %s is not exported: the appliance has an empty CD drive.\n", vm->disk[i].file);
        }
    if (!ok) return 0;
    char hn[MGR_PATH + 200];
    if (vl_exp_hcs(h, v, x, src, hn, sizeof hn) && hn[0]) VL_NOTE("%s", hn);
    for (int i = 0; i < o->ndisk; i++) {
        if (!strcmp(o->disk[i].bus, "virtio")) { VL_NOTE("Disk %d is on virtio-blk here; the appliance puts it on SATA (VirtualBox and VMware have no virtio-blk): the guest needs its AHCI driver.\n", i + 1); }
        if (!strcmp(o->disk[i].bus, "nvme") && !o->disk[i].cdrom) { VL_NOTE("Disk %d is on NVMe (VMware's NVMe controller in the appliance; VirtualBox may put it on SATA).\n", i + 1); }
    }
    if (o->nnic) VL_NOTE("The network cards are NAT cards with Intel E1000 in the appliance (the card VirtualBox and VMware both have).\n");
    if (o->efi) VL_NOTE("UEFI firmware is in VMware's terms (vmw:Config firmware = efi): VirtualBox may import it with a BIOS: check EFI in its System settings.\n");
    int tpm = vm->tpm[0] ? strcmp(vm->tpm, "none") != 0 : (o->efi && vm->hda[0]);
    if (tpm) VL_NOTE("The TPM's state does not travel: the VM gets a new, empty TPM there. Suspend BitLocker in the guest first (manage-bde -protectors -disable C:), or have its recovery key at hand.\n");
    VL_NOTE("Snapshots and a saved state (memory) do not travel: each disk goes as it is now; the VM there starts afresh.\n");
    if (vm->nshare) VL_NOTE("Shared folders are not exported.\n");
    if (vm->nusb) VL_NOTE("USB devices are not exported.\n");
    if (mgr_other_get(vm, "fda")) VL_NOTE("The floppy image is not exported.\n");
#undef VL_NOTE
    return 1;
}
/* the commands that convert disk i's file (vm.cfg's) by hand */
static void vl_exp_cmds(const OvaExport *x, const char *stem, int snaps)
{
    for (int i = 0, n = 0; i < x->vm.ndisk; i++) {
        const char *p = x->src[i];
        if (!p) continue;
        n++;
        if (vl_ends(p, ".vbox")) { printf("  %-10sdisk %d is a VirtualBox VM's (.vbox): open that VM in VirtualBox, or use the appliance\n", "Convert:", n); continue; }
        const char *f = vl_ends(p, ".vdi") ? "vdi" : vl_ends(p, ".vmdk") ? "vmdk" : vl_ends(p, ".vhd") ? "vpc" : vl_ends(p, ".vhdx") ? "vhdx" : "raw";
        char line[3 * MGR_PATH];
        snprintf(line, sizeof line, "QEMU:       qemu-img convert -p -f %s -O qcow2 \"%s\" \"%s-disk%d.qcow2\"", f, p, stem, n);
        vl_imp_print(stdout, "Convert:", line);
        if (!strcmp(f, "raw")) snprintf(line, sizeof line, "VirtualBox: VBoxManage convertfromraw \"%s\" \"%s-disk%d.vdi\" --format VDI", p, stem, n);
        else snprintf(line, sizeof line, "VirtualBox: VBoxManage clonemedium disk \"%s\" \"%s-disk%d.vdi\" --format VDI", p, stem, n);
        vl_imp_print(stdout, "", line);
        snprintf(line, sizeof line, "VMware:     qemu-img convert -p -f %s -O vmdk -o subformat=monolithicSparse \"%s\" \"%s-disk%d.vmdk\"", f, p, stem, n);
        vl_imp_print(stdout, "", line);
    }
    if (snaps) vl_imp_print(stdout, "Convert:", "The VM has disk snapshots: these files hold its disks as they were before the first one; the appliance holds them as they are now.");
}
static int vl_export(VlCtx *c, VlVm *v, const char *file)
{
    const VmlibHost *h = c->h;
    char path[MGR_PATH], why[1200], notes[4096];
    if (!v->ok) { fprintf(stderr, "vslop export: \""); vl_say(stderr, vl_name(v)); fprintf(stderr, "\": "); vl_say(stderr, v->err); fprintf(stderr, "\n"); return 1; }
    if (!h->ova_export) { fprintf(stderr, "vslop export: not built in\n"); return 1; }
    long pid;
    int st = vl_state(h, v, &pid);
    if (vl_up(st)) {
        fprintf(stderr, "vslop export: \"");
        vl_say(stderr, vl_name(v));
        fprintf(stderr, "\" is %s: shut it down first (its disks change while it runs)\n", vl_state_names[st]);
        return 1;
    }
    if (!h->full_path(file, path, sizeof path)) { fprintf(stderr, "vslop export: a path too long: "); vl_say(stderr, file); fprintf(stderr, "\n"); return 1; }
    if (!vl_ends(path, ".ova")) { fprintf(stderr, "vslop export: the appliance's name must end in .ova: "); vl_say(stderr, file); fprintf(stderr, "\n"); return 1; }
    if (h->is_dir(path)) { fprintf(stderr, "vslop export: "); vl_say(stderr, path); fprintf(stderr, " is a folder\n"); return 1; }
    if (h->is_file(path) && !c->force && !c->dry_run) {
        fprintf(stderr, "vslop export: ");
        vl_say(stderr, path);
        fprintf(stderr, " exists already (--force replaces it)\n");
        return 1;
    }
    static OvaExport x;
    static char src[OVF_DISKS][MGR_PATH];
    if (!vl_exp_plan(h, v, &x, src, notes, sizeof notes)) { fprintf(stderr, "vslop export: \""); vl_say(stderr, vl_name(v)); fprintf(stderr, "\": more than %d drives, or a path too long\n", OVF_DISKS); return 1; }
    int nhd = 0;
    for (int i = 0; i < x.vm.ndisk; i++) nhd += !x.vm.disk[i].cdrom;
    if (!nhd) { fprintf(stderr, "vslop export: \""); vl_say(stderr, vl_name(v)); fprintf(stderr, "\" has no disk to export\n"); return 1; }
    char stem[OVX_STEM + 1], line[MGR_PATH + 200], snapcfg[MGR_PATH];
    ovx_stem(path, stem, sizeof stem);
    int snaps = mgr_join(v->dir, "snapshots.cfg", snapcfg, sizeof snapcfg) && h->is_file(snapcfg);
    printf("%s \"", c->dry_run ? "Would export" : "Exporting");
    vl_say(stdout, vl_name(v));
    printf("\" to ");
    vl_say(stdout, path);
    printf(":\n");
    const OvfVm *o = &x.vm;
    snprintf(line, sizeof line, "%s%s%s", o->os_text, o->efi ? ", UEFI" : ", BIOS", o->secure_boot ? ", Secure Boot" : "");
    vl_imp_print(stdout, "System:", line);
    snprintf(line, sizeof line, "%d CPU%s, %llu MB of memory%s%s", o->cpus, o->cpus == 1 ? "" : "s", (unsigned long long)o->ram_mb,
             o->usb ? ", USB" : "", o->audio ? ", sound" : "");
    vl_imp_print(stdout, "Hardware:", line);
    for (int i = 0, n = 0; i < o->ndisk; i++) {
        if (o->disk[i].cdrom) { snprintf(line, sizeof line, "an empty CD drive (%s)", o->disk[i].bus); vl_imp_print(stdout, "CD:", line); continue; }
        snprintf(line, sizeof line, "%s (%s) -> %s-disk%d.vmdk (streamOptimized)", x.src[i], o->disk[i].bus, stem, ++n);
        vl_imp_print(stdout, "Disk:", line);
    }
    snprintf(line, sizeof line, "%d card%s, NAT", o->nnic, o->nnic == 1 ? "" : "s");
    vl_imp_print(stdout, "Network:", line);
    for (const char *nl, *l = notes; *l; l = nl + 1) {
        nl = strchr(l, '\n');
        if (!nl) break;
        char t[MGR_PATH + 200];
        snprintf(t, sizeof t, "%.*s", (int)(nl - l < (long)sizeof t - 1 ? nl - l : (long)sizeof t - 1), l);
        vl_imp_print(stdout, "Note:", t);
    }
    vl_exp_cmds(&x, stem, snaps);
    fflush(stdout);
    if (c->dry_run) return 0;
    x.src_dir = v->dir;
    x.out = path;
    x.force = c->force;
    uint8_t r[4];
    if (!h->random || !h->random(r, sizeof r)) { fprintf(stderr, "vslop export: no random numbers from the host\n"); return 1; }
    x.cid_seed = (uint32_t)r[0] | (uint32_t)r[1] << 8 | (uint32_t)r[2] << 16 | (uint32_t)r[3] << 24;
    if (!h->ova_export(&x, why, sizeof why)) {
        fprintf(stderr, "vslop export: ");
        vl_say(stderr, why);
        fprintf(stderr, "; nothing was written\n");
        return 1;
    }
    printf("Exported \"");
    vl_say(stdout, vl_name(v));
    printf("\" to ");
    vl_say(stdout, path);
    printf("\n");
    return 0;
}

static void vl_help(FILE *f, const VmlibHost *h)
{
    fprintf(f,
        "vslop commands: the VMs of vslop-manager's library\n"
        "  vslop list [--json]          every VM: name, type, state, memory, CPUs, folder\n"
        "  vslop show NAME              one VM's settings, and the command start runs\n"
        "  vslop start NAME [--headless] [-- OPTIONS]   start it as vslop-manager does (it shows the\n"
        "                               VM as running); returns at once. --headless: no window%s;\n"
        "                               OPTIONS: more vslop options for this run\n"
        "  vslop stop NAME [--force|--save] [--timeout S]   shut it down with the power button and wait\n"
        "                               (at most %d s; vslop switches off after %d); --force: switch it off\n"
        "                               now; --save: save its running state (the next start resumes it)\n"
        "  vslop open NAME              show the screen of a VM that runs without a window%s\n"
        "  vslop snapshot NAME list|take|restore|delete|combine|repair ...   disk snapshots (vslop\n"
        "                               snapshot NAME alone explains); take and restore also while the\n"
        "                               VM runs (with its running state), the others powered off\n"
        "  vslop set NAME KEY=VALUE ...  change a powered-off VM's vm.cfg, checked as vslop-manager's\n"
        "                               Settings check it; an empty VALUE removes the key; --list shows\n"
        "                               every key with its value\n"
        "  vslop clone NAME NEWNAME     a copy of a powered-off VM: its disks as they are now (no\n"
        "                               snapshots), a new TPM, SMBIOS UUID and MAC addresses\n"
        "                               (--keep-mac: the same MACs); --linked SNAPSHOT: no copies,\n"
        "                               its disks build on that snapshot of NAME, which then keeps it\n"
        "  vslop import FILE.ova|FILE.ovf [--name NAME] [--dry-run]   an OVA/OVF appliance (VirtualBox,\n"
        "                               VMware...) as a new VM: its disks converted into VDI files in\n"
        "                               the VM's folder; --dry-run shows what it would make. UEFI\n"
        "                               appliances: --firmware CODE.fd [--vars-template VARS.fd]\n"
        "                               (default: OVMF_CODE.fd next to vslop); --no-secure-boot\n"
        "  vslop export NAME FILE.ova [--force] [--dry-run]   a powered-off VM as an OVA appliance for\n"
        "                               VirtualBox, VMware...: its disks as they are now (streamOptimized\n"
        "                               VMDK), its settings as OVF; --dry-run shows what goes and how to\n"
        "                               convert the disks by hand; --force replaces FILE.ova\n"
        "  vslop usb NAME [list]        this computer's USB devices (usbipd-win's list on Windows)\n"
        "  vslop usb NAME attach|detach BUSID|VID:PID   plug one into the running VM / take it out\n"
        "                               (share it first in vslop-manager or by hand: usbipd bind -b BUSID)\n"
        "NAME is the VM's name (any case) or its folder. The library: --library DIR, else\n"
        "VSLOP_LIBRARY, else vslop-manager's Preferences, else %s.\n"
        "VM options start with a dash: run vslop alone for them.\n",
        h->has_attach ? " (vslop open shows it)" : "", VL_WAIT_STOP_S, VL_SHUTDOWN_S,
        h->open_screen ? "" : " (Windows only)",
        cfg_win_paths ? "%USERPROFILE%\\vslop VMs" : "~/vslop VMs");
}

/* ------------------------------------------------------------ main */
static int vl_opt(const char *a, const char *name)
{
    if (a[0] == '-' && a[1] == '-') a++;
    return !strcmp(a, name);
}

int vmlib_main(int argc, char **argv, const VmlibHost *h)
{
    const char *cmd = argv[1];
    if (!vmlib_is_command(cmd)) {
        fprintf(stderr, "vslop: unknown command \"%s\". Commands: list, show, start, stop, open, snapshot, set, clone, import, export, usb (vslop help).\n"
                        "VM options start with a dash (run vslop alone for them).\n", cmd);
        if (h->is_file(cmd)) fprintf(stderr, "To boot the image %s: vslop -fda %s (a floppy), -hda (a disk) or -cdrom (a CD).\n", cmd, cmd);
        return 1;
    }
    if (!strcmp(cmd, "help")) { vl_help(stdout, h); return 0; }
    static VlCtx c;
    memset(&c, 0, sizeof c);
    c.h = h;
    c.exe = h->exe;
    c.timeout = -1;
    static char *pass[256];
    c.pass = pass;
    int snap = !strcmp(cmd, "snapshot"), start = !strcmp(cmd, "start"), set = !strcmp(cmd, "set"), usb = !strcmp(cmd, "usb"), imp = !strcmp(cmd, "import"), exp = !strcmp(cmd, "export");
    for (int i = 2; i < argc; i++) {
        char *a = argv[i];
        if (snap && c.npos >= 1) { if (c.npass < 255) c.pass[c.npass++] = a; continue; }   /* snapshot NAME ...: dsnap_main()'s */
        if (set && c.npos >= 1 && (a[0] != '-' || strchr(a, '='))) {   /* set NAME KEY=VALUE... (--key=value too) */
            if (c.npass >= 255) { fprintf(stderr, "vslop set: too many settings at once\n"); return 1; }
            c.pass[c.npass++] = a;
            continue;
        }
        if (start && !strcmp(a, "--")) { for (i++; i < argc; i++) if (c.npass < 255) c.pass[c.npass++] = argv[i]; break; }
        if (a[0] != '-' || !a[1]) { if (c.npos < 8) c.pos[c.npos++] = a; else { fprintf(stderr, "vslop %s: too many words\n", cmd); return 1; } continue; }
        if (vl_opt(a, "-library") && i + 1 < argc) c.lib_arg = argv[++i];
        else if (vl_opt(a, "-vslop") && i + 1 < argc) c.exe = argv[++i];   /* the program start runs (tests) */
        else if (vl_opt(a, "-json") && !strcmp(cmd, "list")) c.json = 1;
        else if (vl_opt(a, "-headless") && start) c.headless = 1;
        else if (vl_opt(a, "-force") && (!strcmp(cmd, "stop") || exp)) c.force = 1;
        else if (vl_opt(a, "-save") && !strcmp(cmd, "stop")) c.save = 1;
        else if (vl_opt(a, "-list") && set) c.list = 1;
        else if (vl_opt(a, "-keep-mac") && !strcmp(cmd, "clone")) c.keep_mac = 1;
        else if (vl_opt(a, "-linked") && !strcmp(cmd, "clone") && i + 1 < argc) c.linked = argv[++i];
        else if (vl_opt(a, "-name") && imp && i + 1 < argc) c.imp_name = argv[++i];
        else if (vl_opt(a, "-firmware") && imp && i + 1 < argc) c.firmware = argv[++i];
        else if (vl_opt(a, "-vars-template") && imp && i + 1 < argc) c.vars_tpl = argv[++i];
        else if (vl_opt(a, "-dry-run") && (imp || exp)) c.dry_run = 1;
        else if (vl_opt(a, "-no-secure-boot") && imp) c.no_sb = 1;
        else if (vl_opt(a, "-share") && usb) { fprintf(stderr, "vslop usb: --share is gone: share the device in vslop-manager (Settings > USB devices) or as administrator: usbipd bind -b BUSID\n"); return 1; }
        else if (vl_opt(a, "-timeout") && !strcmp(cmd, "stop") && i + 1 < argc) {
            char *e;
            long t = strtol(argv[++i], &e, 10);
            if (*e || t < 0 || t > 3600) { fprintf(stderr, "vslop stop: --timeout SECONDS (0 to 3600)\n"); return 1; }
            c.timeout = (int)t;
        }
        else if (vl_opt(a, "-help") || !strcmp(a, "-h")) { vl_help(stdout, h); return 0; }
        else {
            fprintf(stderr, "vslop %s: unknown option %s%s (vslop help)\n", cmd, a,
                    start ? "; vslop's own options for this run go after --" : "");
            return 1;
        }
    }
    char err[2000];
    if (!vl_library(&c, err, sizeof err)) { fprintf(stderr, "vslop: %s\n", err); return 1; }
    if (!strcmp(cmd, "list")) {
        if (c.npos) { fprintf(stderr, "vslop list: no NAME (vslop show NAME shows one VM)\n"); return 1; }
        VlVm *v;
        int n = vl_scan(h, c.lib, &v);
        if (!h->is_dir(c.lib)) fprintf(stderr, "vslop: the library %s does not exist (vslop-manager makes it; or --library DIR)\n", c.lib);
        vl_print_list(stdout, h, v, n, c.json);
        free(v);
        return 0;
    }
    if (imp) {
        if (c.npos != 1) { fprintf(stderr, "usage: vslop import FILE.ova|FILE.ovf [--name NAME] [--dry-run] [--firmware CODE.fd] [--vars-template VARS.fd] [--no-secure-boot] (vslop help)\n"); return 1; }
        if (c.vars_tpl && !c.firmware) { fprintf(stderr, "vslop import: --vars-template goes with --firmware\n"); return 1; }
        return vl_import(&c, c.pos[0]);
    }
    int clone = !strcmp(cmd, "clone");
    if (exp && c.npos != 2) { fprintf(stderr, "usage: vslop export NAME FILE.ova [--force] [--dry-run] (vslop help)\n"); return 1; }
    if (clone && c.npos != 2) { fprintf(stderr, "usage: vslop clone NAME NEWNAME [--keep-mac] [--linked SNAPSHOT] (vslop help)\n"); return 1; }
    if (usb && c.npos >= 1) {
        static VlVm uv;
        if (!vl_find(&c, c.pos[0], &uv, err, sizeof err)) { fprintf(stderr, "vslop: %s\n", err); return 1; }
        return vl_usb(&c, &uv);
    }
    if (c.npos != 1 && !clone && !exp) {
        if (snap && !c.npos) { fprintf(stderr, "usage: vslop snapshot NAME list|take|restore|delete|combine|repair ...\n"); return 1; }
        fprintf(stderr, "usage: vslop %s NAME (vslop help)\n", cmd);
        return 1;
    }
    static VlVm v;
    if (!vl_find(&c, c.pos[0], &v, err, sizeof err)) { fprintf(stderr, "vslop: %s\n", err); return 1; }
    if (!strcmp(cmd, "show")) return vl_show(&c, &v);
    if (start) return vl_start(&c, &v);
    if (set) return vl_set(&c, &v);
    if (clone) return vl_clone(&c, &v, c.pos[1]);
    if (exp) return vl_export(&c, &v, c.pos[1]);
    if (!strcmp(cmd, "stop")) return vl_stop(&c, &v);
    long pid;
    int st = vl_state(h, &v, &pid);
    if (!strcmp(cmd, "open")) {
        char id[MGR_ID_MAX + 1], title[MGR_PATH + 16];
        if (!h->open_screen) {
            fprintf(stderr, "vslop open: the %s build has no screen viewer: start the VM without --headless for its window, or give it a VNC port (vnc = PORT)\n", h->platform);
            return 1;
        }
        if (!vl_up(st)) { fprintf(stderr, "vslop: \"%s\" is not running (vslop start \"%s\")\n", vl_name(&v), vl_name(&v)); return 1; }
        vl_id(&v, id, sizeof id);
        snprintf(title, sizeof title, "%s - vslop", vl_name(&v));
        if (!h->open_screen(id, title, err, sizeof err)) { fprintf(stderr, "vslop: cannot show the screen: %s\n", err); return 1; }
        return 0;
    }
    /* snapshot */
    if (!c.npass) { char *a[2] = { v.dir, NULL }; return h->snapshot(1, a); }   /* its usage */
    if (strcmp(c.pass[0], "list") && vl_up(st)) return vl_snap_live(&c, &v);
    static char *sargv[258];
    sargv[0] = v.dir;
    for (int i = 0; i < c.npass; i++) sargv[1 + i] = c.pass[i];
    sargv[1 + c.npass] = NULL;
    return h->snapshot(1 + c.npass, sargv);
}
