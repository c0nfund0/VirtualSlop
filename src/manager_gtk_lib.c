/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * manager_gtk_lib.c - the Linux manager's library without any window (see
 * manager_gtk.h): the settings and vslop's place, VM folders read, written,
 * made and deleted, snapshots.cfg for showing, the control socket.
 *
 * Safe to call from a worker thread: no GTK, and the only shared state is
 * gm_env, which the UI thread changes only while no scan runs on the
 * changed part (strings copied before a thread starts).
 *
 * Attackers: a VM folder may come from anywhere (an unpacked archive), so
 * its files are read bounded, its names are checked before a delete joins
 * them, and nothing is followed out of the folder: files are unlinked by
 * name inside it, links themselves and not what they point at.
 */
#define _GNU_SOURCE   /* pipe2 */
#include "manager_gtk.h"
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wformat-truncation"   /* paths cut to MGR_PATH, inlined here */
#endif
#define VMLIB_NO_USBIP
#include "vmlib_posix.h"
#include "manager_cmdline.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#include "disk/linked_clones.h"
#include "version.h"
#include <fcntl.h>
#include <glib/gstdio.h>

GmEnv gm_env;

/* ------------------------------------------------------------ text */
char *gm_text(const char *in, int one_line)
{
    char *v = g_utf8_make_valid(in ? in : "", -1);
    GString *s = g_string_new(NULL);
    for (const char *p = v; *p; p = g_utf8_next_char(p)) {
        gunichar c = g_utf8_get_char(p);
        if (c == '\n' || c == '\t') g_string_append_c(s, one_line ? ' ' : (char)c);
        else if (c < 0x20 || (c >= 0x7f && c < 0xa0) || (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069)) continue;
        else g_string_append_unichar(s, c);
    }
    g_free(v);
    return g_string_free(s, FALSE);
}
char *gm_tidy(const char *out)
{
    static const char *const pre[] = { "vslop: snapshot: ", "vslop start: ", "vslop stop: ", "vslop clone: ", "vslop import: ", "vslop export: ", "vslop: " };
    char *t = gm_text(out, 0);
    GString *s = g_string_new(NULL);
    char **ln = g_strsplit(t, "\n", -1);
    for (int i = 0; ln[i]; i++) {
        const char *p = ln[i];
        for (size_t k = 0; k < G_N_ELEMENTS(pre); k++) if (g_str_has_prefix(p, pre[k])) { p += strlen(pre[k]); break; }
        if (!*p || strstr(p, " is a snapshot image: ")) continue;   /* vdi_open's note on each chain it opens */
        if (s->len) g_string_append_c(s, '\n');
        g_string_append(s, p);
    }
    g_strfreev(ln);
    g_free(t);
    return g_string_free(s, FALSE);
}

/* ------------------------------------------------------------ settings */
/* a whole file, replaced or created at once: a temporary one beside it,
 * flushed, renamed over it (so a link there is replaced, never followed) */
static int gm_write(const char *path, const char *b, char *err, size_t errn)
{
    GError *e = NULL;
    if (g_file_set_contents_full(path, b, -1, G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, &e)) return 1;
    snprintf(err, errn, "%s", e->message);
    g_error_free(e);
    return 0;
}
static void gm_fw_dir_find(void)
{
    char d[MGR_PATH], f[MGR_PATH];
    if (!gm_env.vslop[0]) return;
    mgr_dirname(gm_env.vslop, d, sizeof d);
    if (mgr_join(d, "OVMF_CODE.fd", f, sizeof f) && vlp_is_file(f)) { snprintf(mgr_fw_dir, sizeof mgr_fw_dir, "%s", d); return; }
    char s[MGR_PATH];
    if (mgr_join(d, "firmware", s, sizeof s) && vlp_is_dir(s)) snprintf(mgr_fw_dir, sizeof mgr_fw_dir, "%s", s);
}
void gm_env_init(const char *library)
{
    char sp[MGR_PATH], e[300], self[MGR_PATH], d[MGR_PATH];
    size_t n;
    memset(&gm_env, 0, sizeof gm_env);
    vlp_settings_file(sp, sizeof sp);
    char *b = sp[0] ? vlp_read_file(sp, CFG_MAX_FILE, &n) : NULL;
    if (b && !mgr_settings_parse(b, n, &gm_env.set, e, sizeof e)) { memset(&gm_env.set, 0, sizeof gm_env.set); gm_env.settings_bad = 1; }
    free(b);
    const char *ev = getenv("VSLOP_LIBRARY");
    if (library && *library) { vlp_full_path(library, gm_env.library, sizeof gm_env.library); gm_env.library_why = "--library"; }
    else if (ev && *ev) { vlp_full_path(ev, gm_env.library, sizeof gm_env.library); gm_env.library_why = "$VSLOP_LIBRARY"; }
    else if (gm_env.set.library[0]) snprintf(gm_env.library, sizeof gm_env.library, "%s", gm_env.set.library);
    else vlp_default_library(gm_env.library, sizeof gm_env.library);
    size_t l = strlen(gm_env.library);
    while (l > 1 && gm_env.library[l - 1] == '/') gm_env.library[--l] = 0;
    /* vslop: next to this program, then in PATH */
    vlp_self(self, sizeof self);
    mgr_dirname(self, d, sizeof d);
    if (!d[0] || !mgr_join(d, "vslop", gm_env.vslop, sizeof gm_env.vslop) || access(gm_env.vslop, X_OK) != 0 || !vlp_is_file(gm_env.vslop)) {
        char *p = g_find_program_in_path("vslop");
        gm_env.vslop[0] = 0;
        if (p && p[0] == '/') snprintf(gm_env.vslop, sizeof gm_env.vslop, "%s", p);
        g_free(p);
    }
    gm_fw_dir_find();
}
/* vslop -version: "vslop 0.7.0 (...)" and "features: tpm sdl" */
void gm_env_probe(void)
{
    gm_env.vslop_ok = gm_env.has_sdl = gm_env.has_tpm = 0;
    gm_env.vslop_why[0] = gm_env.vslop_ver[0] = 0;
    if (!gm_env.vslop[0]) {
        snprintf(gm_env.vslop_why, sizeof gm_env.vslop_why, "The vslop program was not found next to vslop-manager nor in PATH: VMs cannot be started. "
                 "Put vslop into the same folder.");
        return;
    }
    const char *argv[] = { gm_env.vslop, "-version", NULL };
    char *out = NULL;
    int st = 0;
    if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL, &st, NULL) || !out) {
        snprintf(gm_env.vslop_why, sizeof gm_env.vslop_why, "%.300s cannot be run: VMs cannot be started.", gm_env.vslop);
        g_free(out);
        return;
    }
    int a = 0, b = 0, wa = 0, wb = 0;
    const char *f = strstr(out, "\nfeatures:");
    sscanf(VSLOP_VERSION, "%d.%d", &wa, &wb);
    if (sscanf(out, "vslop %d.%d", &a, &b) == 2) {
        char *t = gm_text(out, 0);
        snprintf(gm_env.vslop_ver, sizeof gm_env.vslop_ver, "%.*s", (int)strcspn(t + 6, " \n"), t + 6);
        g_free(t);
    }
    if (!gm_env.vslop_ver[0] || !f || a < wa || (a == wa && b < wb)) {
        snprintf(gm_env.vslop_why, sizeof gm_env.vslop_why, "%.200s is %s%s: too old for this manager, which needs %d.%d or newer.", gm_env.vslop,
                 gm_env.vslop_ver[0] ? "version " : "not a vslop this manager knows", gm_env.vslop_ver, wa, wb);
        g_free(out);
        return;
    }
    char line[200];
    snprintf(line, sizeof line, "%.*s ", (int)strcspn(f + 1, "\n"), f + 1);
    gm_env.has_sdl = strstr(line, " sdl ") != NULL;
    gm_env.has_tpm = strstr(line, " tpm ") != NULL;
    gm_env.vslop_ok = 1;
    g_free(out);
}
int gm_settings_save(char *err, size_t errn)
{
    char sp[MGR_PATH], d[MGR_PATH], b[CFG_MAX_FILE / 8];
    vlp_settings_file(sp, sizeof sp);
    if (!sp[0]) { snprintf(err, errn, "there is no home folder to keep the settings in"); return 0; }
    if (gm_env.settings_bad) { snprintf(err, errn, "%s has lines this manager does not understand; it is not written over. Correct or remove it first.", sp); return 0; }
    if (!mgr_settings_write(&gm_env.set, b, sizeof b)) { snprintf(err, errn, "a path holds characters vslop cannot take"); return 0; }
    mgr_dirname(sp, d, sizeof d);
    if (g_mkdir_with_parents(d, 0700) != 0) { snprintf(err, errn, "cannot make the folder %s: %s", d, strerror(errno)); return 0; }
    return gm_write(sp, b, err, errn);
}
/* 1 = this user can use KVM; else why, with what to do */
int gm_kvm_check(char *why, size_t whyn)
{
    if (access("/dev/kvm", R_OK | W_OK) == 0) return 1;
    int e = errno;
    if (e == ENOENT)
        snprintf(why, whyn, "/dev/kvm does not exist: VMs cannot run. Turn on hardware virtualization (Intel VT-x, AMD-V) in this computer's "
                 "firmware settings, or nested virtualization if this is a virtual machine itself; then load kvm_intel or kvm_amd.");
    else if (e == EACCES || e == EPERM)
        snprintf(why, whyn, "You may not use /dev/kvm: VMs cannot run. Join the \"kvm\" group (sudo usermod -aG kvm %s), then log out and in again.",
                 g_get_user_name());
    else snprintf(why, whyn, "/dev/kvm cannot be used (%s): VMs cannot run.", strerror(e));
    return 0;
}

/* ------------------------------------------------------------ VM folders */
const char *gm_vm_name(const GmVm *v) { return v->vm.name[0] ? v->vm.name : v->folder; }
const char *gm_state_text(const GmVm *v)
{
    if (!v->ok) return v->running ? "running" : "error in vm.cfg";
    if (v->running) return v->paused > 0 ? "paused" : "running";
    return v->saved ? "saved" : "stopped";
}
int gm_vm_running(const char *dir) { long pid; return vlp_running(dir, &pid); }
int gm_vm_saved(const char *dir)
{
    char p[MGR_PATH];
    size_t n;
    char *b = mgr_join(dir, "snapshots.cfg", p, sizeof p) ? vlp_read_file(p, 512 * 1024, &n) : NULL;
    int s = b && mgr_snap_saved(b, n);
    free(b);
    return s;
}
/* v->dir's three files, as vslop's vl_load() reads them */
int gm_vm_load(GmVm *v)
{
    char p[MGR_PATH], e[300];
    size_t n;
    v->ok = 0;
    v->err[0] = 0;
    memset(&v->vm, 0, sizeof v->vm);
    snprintf(v->folder, sizeof v->folder, "%.255s", strrchr(v->dir, '/') ? strrchr(v->dir, '/') + 1 : v->dir);
    char *b = mgr_join(v->dir, "manager.cfg", p, sizeof p) ? vlp_read_file(p, CFG_MAX_FILE, &n) : NULL;
    if (b && !mgr_vmside_parse(b, n, &v->vm, e, sizeof e)) v->vm.debug[0] = v->vm.extra[0] = 0;
    free(b);
    b = mgr_join(v->dir, "vm.cfg", p, sizeof p) ? vlp_read_file(p, CFG_MAX_FILE, &n) : NULL;
    if (!b) { snprintf(v->err, sizeof v->err, "vm.cfg cannot be read (or is larger than 64 KB)"); return 0; }
    v->ok = mgr_vm_parse(b, n, &v->vm, e, sizeof e);
    free(b);
    if (!v->ok) snprintf(v->err, sizeof v->err, "vm.cfg: %.280s", e);
    b = mgr_join(v->dir, MGR_LABELS_FILE, p, sizeof p) ? vlp_read_file(p, MGR_LABELS_MAX_FILE + 1, &n) : NULL;
    if (b) { mgr_labels_parse(b, n, &v->vm.lbl); free(b); }
    return v->ok;
}
/* vm.cfg (paths inside the folder relative), manager.cfg and labels.cfg.
 * What is written is read back first: a value the lexer would take
 * differently is refused, not saved. */
int gm_vm_save(const char *dir, const MgrVm *vm, char *err, size_t errn)
{
    char p[MGR_PATH], e[300];
    int ok = 0;
    char *b = (char *)malloc(CFG_MAX_FILE), *t = (char *)malloc(CFG_MAX_FILE);
    MgrVm *rel = (MgrVm *)malloc(sizeof *rel), *chk = (MgrVm *)calloc(1, sizeof *chk);
    if (!b || !t || !rel || !chk) { snprintf(err, errn, "out of memory"); goto out; }
    *rel = *vm;
    mgr_vm_relative(rel, dir);
    if (!mgr_vm_write(rel, b, CFG_MAX_FILE, err, errn)) goto out;
    snprintf(t, CFG_MAX_FILE, "%s", b);
    if (!mgr_vm_parse(t, strlen(t), chk, e, sizeof e)) { snprintf(err, errn, "these settings do not make a valid vm.cfg: %s", e); goto out; }
    if (chmod(dir, 0700) != 0) {}   /* best effort: a file system without modes */
    if (!mgr_join(dir, "vm.cfg", p, sizeof p) || !gm_write(p, b, err, errn)) goto out;
    if (!mgr_vmside_write(vm, b, CFG_MAX_FILE)) { snprintf(err, errn, "manager.cfg: a value is too long"); goto out; }
    if (!mgr_join(dir, "manager.cfg", p, sizeof p) || !gm_write(p, b, err, errn)) goto out;
    if (!vm->lbl.ro && mgr_join(dir, MGR_LABELS_FILE, p, sizeof p)) {
        if (mgr_labels_empty(&vm->lbl)) unlink(p);
        else if (!mgr_labels_write(&vm->lbl, b, MGR_LABELS_MAX_FILE)) { snprintf(err, errn, MGR_LABELS_FILE ": a group or tag breaks the rules"); goto out; }
        else if (!gm_write(p, b, err, errn)) goto out;
    }
    ok = 1;
out:
    free(b); free(t); free(rel); free(chk);
    return ok;
}

/* ------------------------------------------------------------ control socket */
int gm_ctl(const GmVm *v, const char *cmd, int wait_s, char *reply, size_t replyn, char *err, size_t errn)
{
    char id[MGR_ID_MAX + 1], line[1400] = "", c[1400];
    struct sockaddr_un a;
    if (replyn) reply[0] = 0;
    mgr_attach_id(gm_vm_name(v), id, sizeof id);
    if (!vlp_ctl_path(id, &a)) { snprintf(err, errn, "the control socket's path is too long"); return 0; }
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) { snprintf(err, errn, "no socket: %s", strerror(errno)); return 0; }
    struct timeval tv = { wait_s < 5 ? wait_s : 5, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        int e = errno;
        close(s);
        snprintf(err, errn, "the VM has no control socket (started by an older vslop, or by hand): restart it");
        if (e == ENOENT || e == ECONNREFUSED) return -1;
        snprintf(err, errn, "cannot connect to the VM: %s", strerror(e));
        return 0;
    }
    int ok = vlp_line(s, line, sizeof line) && !strncmp(line, "OK", 2);
    if (!ok) snprintf(err, errn, "the VM's control socket did not answer");
    int cl = snprintf(c, sizeof c, "%s\n", cmd);
    if (cl < 0 || (size_t)cl >= sizeof c) { ok = 0; snprintf(err, errn, "the command is too long"); }
    tv.tv_sec = wait_s;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (ok) {
        unsigned long dn = 0, used = 0;
        ok = send(s, c, (size_t)cl, MSG_NOSIGNAL) == cl && vlp_line(s, line, sizeof line);
        if (!ok) snprintf(err, errn, "the VM did not answer in %d s", wait_s);
        else if (!strncmp(line, "OK", 2)) snprintf(reply, replyn, "%s", line + (line[2] ? 3 : 2));
        else if (!strncmp(line, "DATA ", 5)) {   /* N bytes of lines follow */
            size_t o = 0;
            dn = strtoul(line + 5, NULL, 10);
            while (used < dn && dn <= 65536 && vlp_line(s, line, sizeof line)) {
                used += strlen(line) + 1;
                if (o < replyn) o += (size_t)snprintf(reply + o, replyn - o, "%s\n", line);
            }
        } else { ok = 0; snprintf(err, errn, "%s", !strncmp(line, "ERR", 3) ? line + (line[3] ? 4 : 3) : line); }
        if (ok && send(s, "quit\n", 5, MSG_NOSIGNAL) < 0) {}
    }
    close(s);
    return ok;
}
/* what a running VM says about itself; the agent's part for the selected one */
static void gm_poll(GmVm *v, int agent)
{
    char r[4096], e[300];
    int k = gm_ctl(v, "stat", 1, r, sizeof r, e, sizeof e);
    v->paused = k > 0 ? !strncmp(r, "crashed:", 8) || !strncmp(r, "paused 1", 8) : k < 0 ? 0 : -1;   /* -1: not known now */
    if (!agent || k <= 0) return;
    if (gm_ctl(v, "agent ip", 1, r, sizeof r, e, sizeof e) <= 0 || !mgr_agent_ips(r, v->ip, sizeof v->ip)) v->ip[0] = 0;
    if (gm_ctl(v, "agent", 1, r, sizeof r, e, sizeof e) <= 0) return;
    if (!mgr_agent_clock(r, v->clock, sizeof v->clock)) v->clock[0] = 0;
    if (!mgr_agent_state(r, v->agent, sizeof v->agent)) v->agent[0] = 0;
}

typedef struct { GmList *l; int cap; } GmScan;
static void gm_scan_one(void *ctx, const char *name)
{
    GmScan *s = (GmScan *)ctx;
    char d[MGR_PATH], c[MGR_PATH];
    if (name[0] == '.' || !mgr_join(s->l->lib, name, d, sizeof d) || !mgr_join(d, "vm.cfg", c, sizeof c) || !vlp_is_file(c)) return;
    if (s->l->n == s->cap) {
        int cap = s->cap ? s->cap * 2 : 8;
        GmVm *nv = (GmVm *)realloc(s->l->v, (size_t)cap * sizeof *nv);
        if (!nv) return;
        s->l->v = nv; s->cap = cap;
    }
    GmVm *v = &s->l->v[s->l->n++];
    memset(v, 0, sizeof *v);
    snprintf(v->dir, sizeof v->dir, "%s", d);
}
static int gm_cmp(const void *a, const void *b) { return g_ascii_strcasecmp(((const GmVm *)a)->folder, ((const GmVm *)b)->folder); }
/* every VM folder of lib, by folder name, with its state */
void gm_list_scan(GmList *l, const char *lib, const char *selected, int poll)
{
    memset(l, 0, sizeof *l);
    snprintf(l->lib, sizeof l->lib, "%s", lib);
    GmScan s = { l, 0 };
    l->lib_ok = vlp_list_dirs(l->lib, gm_scan_one, &s);
    for (int i = 0; i < l->n; i++) {
        GmVm *v = &l->v[i];
        gm_vm_load(v);
        v->running = vlp_running(v->dir, &v->pid);
        v->paused = v->running ? -1 : 0;
        if (v->running && poll) { gm_poll(v, selected && !strcmp(selected, v->dir)); v->polled = 1; }
        if (!v->running) v->saved = v->ok && gm_vm_saved(v->dir);
    }
    if (l->n) qsort(l->v, (size_t)l->n, sizeof *l->v, gm_cmp);
}
void gm_list_free(GmList *l) { free(l->v); memset(l, 0, sizeof *l); }

/* ------------------------------------------------------------ delete */
/* file (as vm.cfg names it) directly inside dir: its name there, else NULL */
static const char *gm_inside(const char *dir, const char *file, char *full, size_t n)
{
    size_t dl = strlen(dir);
    if (!file || !file[0] || !mgr_join(dir, file, full, n)) return NULL;
    if (strncmp(full, dir, dl) || full[dl] != '/') return NULL;
    const char *b = full + dl + 1;
    while (b[0] == '.' && b[1] == '/') b += 2;
    return *b && !strchr(b, '/') && strcmp(b, "..") && strcmp(b, ".") ? b : NULL;
}
/* does another VM of this library use the file? (its folder's name) */
static int gm_used_elsewhere(const GmList *l, const char *dir, const char *full, char *who, size_t whon)
{
    char f[MGR_PATH];
    for (int i = 0; i < l->n; i++) {
        const GmVm *o = &l->v[i];
        if (!strcmp(o->dir, dir) || !o->ok) continue;
        for (int k = -1; k < o->vm.ndisk; k++) {
            const char *d = k < 0 ? o->vm.hda : o->vm.disk[k].file;
            if (d[0] && mgr_join(o->dir, d, f, sizeof f) && mgr_same_path(f, full)) { snprintf(who, whon, "%s", o->folder); return 1; }
        }
    }
    return 0;
}
typedef struct { char name[8 + MGR_DISKS][256]; int n; char kept[2000]; int snapdir; } GmDel;
/* the disk, TPM and variables files a delete with its disks removes */
static void gm_del_plan(const GmVm *v, GmDel *d)
{
    char tb[MGR_PATH], full[MGR_PATH], who[256], sn[MGR_PATH];
    const char *f[4 + MGR_DISKS];
    int nf = 0;
    GmList l;
    memset(d, 0, sizeof *d);
    memset(&l, 0, sizeof l);
    char lib[MGR_PATH];
    mgr_dirname(v->dir, lib, sizeof lib);
    snprintf(l.lib, sizeof l.lib, "%s", lib);
    GmScan s = { &l, 0 };
    vlp_list_dirs(lib, gm_scan_one, &s);
    for (int i = 0; i < l.n; i++) gm_vm_load(&l.v[i]);
    f[nf++] = v->vm.hda;
    for (int i = 0; i < v->vm.ndisk; i++) if (!v->vm.disk[i].cdrom) f[nf++] = v->vm.disk[i].file;
    f[nf++] = mgr_tpm_file(&v->vm, tb, sizeof tb);
    f[nf++] = mgr_other_get(&v->vm, "bios-vars");
    for (int i = 0; i < nf; i++) {
        struct stat st;
        size_t o = strlen(d->kept);
        if (!f[i] || !f[i][0]) continue;
        const char *b = gm_inside(v->dir, f[i], full, sizeof full);
        if (!b) { snprintf(d->kept + o, sizeof d->kept - o, "Kept %s: it is outside the VM's folder.\n", f[i]); continue; }
        if (gm_used_elsewhere(&l, v->dir, full, who, sizeof who)) { snprintf(d->kept + o, sizeof d->kept - o, "Kept %s: \"%s\" uses it too.\n", b, who); continue; }
        if (lstat(full, &st) == 0 && !S_ISDIR(st.st_mode)) snprintf(d->name[d->n++], sizeof d->name[0], "%s", b);
    }
    struct stat st;
    d->snapdir = mgr_join(v->dir, "Snapshots", sn, sizeof sn) && lstat(sn, &st) == 0 && S_ISDIR(st.st_mode);
    gm_list_free(&l);
}
int gm_vm_delete_list(const GmVm *v, char *out, size_t outn)
{
    GmDel d;
    size_t o = 0;
    gm_del_plan(v, &d);
    out[0] = 0;
    for (int i = 0; i < d.n && o < outn; i++) o += (size_t)snprintf(out + o, outn - o, "%s%s", o ? "\n" : "", d.name[i]);
    if (d.snapdir && o < outn) snprintf(out + o, outn - o, "%sSnapshots (every snapshot)", o ? "\n" : "");
    return d.n + d.snapdir;
}
/* 1 = no linked clone builds on the VM in dir (vm_links_ok() of the
 * Windows manager: a record counts while the folder it names has a vm.cfg,
 * a file that does not read refuses) */
static int gm_links_ok(const char *dir, char *msg, size_t msgn)
{
    char f[MGR_PATH], up[MGR_PATH], err[300], c[MGR_PATH], cf[MGR_PATH];
    struct stat st;
    size_t n = 0, o = 0;
    if (!mgr_join(dir, DSNAP_LINKS, f, sizeof f)) return 0;
    if (lstat(f, &st) != 0 && errno == ENOENT) return 1;
    char *b = vlp_read_file(f, DSNAP_LINKS_FILE, &n);
    DsLink *L = (DsLink *)calloc(DSNAP_LINKS_MAX, sizeof *L);
    int recs = b && L ? dsnap_links_parse(b, n, L, err, sizeof err) : -1, live = 0;
    if (!b) snprintf(err, sizeof err, "%s cannot be read", DSNAP_LINKS);
    free(b);
    if (recs < 0) {
        snprintf(msg, msgn, "%s holds linked clones' disks, but %s; fix or remove that file before deleting the VM.", dir, err);
        free(L);
        return 0;
    }
    char names[1000] = "";
    mgr_dirname(dir, up, sizeof up);
    for (int i = 0; i < recs; i++) {
        if (!mgr_join(up, L[i].name, c, sizeof c) || !mgr_join(c, "vm.cfg", cf, sizeof cf) || !vlp_is_file(cf)) continue;
        live++;
        if (o < sizeof names) o += (size_t)snprintf(names + o, sizeof names - o, "%s\"%s\"", live > 1 ? ", " : "", L[i].name);
    }
    free(L);
    if (!live) return 1;
    snprintf(msg, msgn, "The linked clone%s %s build%s on this VM's snapshots, so it cannot be deleted. Delete %s first, or "
             "make %s full copies (Clone... of a linked clone copies its disks as they are now) and delete the linked ones.",
             live > 1 ? "s" : "", names, live > 1 ? "" : "s", live > 1 ? "them" : "it", live > 1 ? "them" : "it");
    return 0;
}
/* the plain files of dir (links themselves, not their targets), one
 * Snapshots folder too, then dir */
static void rm_plain_at(int at, const char *name, int snapshots)
{
    /* by descriptors: a folder swapped for a link meanwhile is not followed */
    int fd = openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    DIR *d = fd >= 0 ? fdopendir(fd) : NULL;
    if (!d) { if (fd >= 0) close(fd); return; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (unlinkat(fd, e->d_name, 0) != 0 && snapshots && !strcmp(e->d_name, "Snapshots")) rm_plain_at(fd, e->d_name, 0);   /* unlinkat() leaves folders */
    }
    closedir(d);
    unlinkat(at, name, AT_REMOVEDIR);
}
void gm_rm_plain(const char *dir, int snapshots) { rm_plain_at(AT_FDCWD, dir, snapshots); }
int gm_vm_delete(const GmVm *v, int disks, char *msg, size_t msgn)
{
    static const char *const mine[] = { "vm.cfg", "vm.cfg.bak", "manager.cfg", "console.log", "console.old.log", "running.pid", MGR_LABELS_FILE };
    char p[MGR_PATH];
    msg[0] = 0;
    if (gm_vm_running(v->dir)) { snprintf(msg, msgn, "Stop the VM first."); return 0; }
    if (!gm_links_ok(v->dir, msg, msgn)) return 0;
    GmDel d;
    gm_del_plan(v, &d);   /* while vm.cfg is still there */
    for (size_t i = 0; i < G_N_ELEMENTS(mine); i++) if (mgr_join(v->dir, mine[i], p, sizeof p)) unlink(p);
    if (disks) {
        for (int i = 0; i < d.n; i++) if (mgr_join(v->dir, d.name[i], p, sizeof p)) unlink(p);
        if (mgr_join(v->dir, "Snapshots", p, sizeof p)) gm_rm_plain(p, 0);
        if (mgr_join(v->dir, "snapshots.cfg", p, sizeof p)) unlink(p);
        if (mgr_join(v->dir, DSNAP_LINKS, p, sizeof p)) unlink(p);
        snprintf(msg, msgn, "%s", d.kept);
    }
    if (rmdir(v->dir) != 0) {
        size_t o = strlen(msg);
        snprintf(msg + o, msgn - o, "The folder %s still holds files (%s) and was kept.", v->dir, disks ? "not made by the manager" : "the VM's own");
    }
    return 1;
}

/* ------------------------------------------------------------ firmware */
int gm_fw_one_image(const char *path)
{
    unsigned char h[64];
    struct stat st;
    int f = open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0) return 0;
    int ok = fstat(f, &st) == 0 && S_ISREG(st.st_mode) && read(f, h, sizeof h) == (ssize_t)sizeof h;
    close(f);
    uint32_t n = ok ? fw_store_len(h, sizeof h, (unsigned long long)st.st_size) : 0;
    return n && (off_t)n < st.st_size;
}
/* The variables' template that belongs to a code-only image: the same
 * name with VARS for CODE beside it (Ubuntu's OVMF_CODE_4M.fd and
 * OVMF_VARS_4M.fd, vslop's own pair). secure_boot: with Microsoft's keys,
 * only for vslop's own pair - a distribution's Secure Boot build needs SMM,
 * which vslop does not have. */
int gm_fw_vars_for(const char *code, int secure_boot, char *out, size_t n)
{
    char d[MGR_PATH], b[256];
    mgr_dirname(code, d, sizeof d);
    const char *base = strrchr(code, '/') ? strrchr(code, '/') + 1 : code, *c = strstr(base, "CODE");
    if (!c) return 0;
    if (secure_boot) return mgr_fw_dir[0] && mgr_same_path(d, mgr_fw_dir) && !strcmp(base, "OVMF_CODE.fd") &&
                            mgr_join(d, "OVMF_VARS_4M.ms.fd", out, n) && vlp_is_file(out);
    int w = snprintf(b, sizeof b, "%.*sVARS%s", (int)(c - base), base, c + 4);
    return w > 0 && (size_t)w < sizeof b && mgr_join(d, b, out, n) && vlp_is_file(out);
}
void gm_fw_default(char *out, size_t n)
{
    static const char *const place[] = {
        "/usr/share/ovmf/OVMF.fd", "/usr/share/OVMF/OVMF_CODE_4M.fd", "/usr/share/OVMF/OVMF_CODE.fd",
        "/usr/share/edk2/ovmf/OVMF_CODE.fd", "/usr/share/edk2/x64/OVMF_CODE.4m.fd", "/usr/share/qemu/ovmf-x86_64-code.bin" };
    char f[MGR_PATH], t[MGR_PATH];
    out[0] = 0;
    if (gm_env.set.ovmf[0]) { snprintf(out, n, "%s", gm_env.set.ovmf); return; }
    if (mgr_fw_dir[0] && mgr_join(mgr_fw_dir, "OVMF_CODE.fd", f, sizeof f) && vlp_is_file(f) && gm_fw_vars_for(f, 0, t, sizeof t)) { snprintf(out, n, "%s", f); return; }
    for (size_t i = 0; i < G_N_ELEMENTS(place); i++) if (vlp_is_file(place[i])) { snprintf(out, n, "%s", place[i]); return; }
}

/* ------------------------------------------------------------ New VM */
int gm_new_check(const GmNew *nv, char *err, size_t errn)
{
    char d[MGR_PATH];
    struct stat st;
    if (!mgr_name_ok(nv->name, err, errn)) return 0;
    if (nv->ram_mb && (nv->ram_mb < MGR_RAM_MIN || nv->ram_mb > MGR_RAM_MAX)) { snprintf(err, errn, "Memory must be %d to %d MB.", MGR_RAM_MIN, MGR_RAM_MAX); return 0; }
    if (nv->cpus < 0 || nv->cpus > MGR_CPUS_MAX) { snprintf(err, errn, "CPUs must be 1 to %d.", MGR_CPUS_MAX); return 0; }
    if (nv->disk == 0 && (nv->disk_gb < 1 || nv->disk_gb > 65536)) { snprintf(err, errn, "The disk size must be 1 to 65536 GB."); return 0; }
    if (nv->disk == 1 && !nv->disk_path[0]) { snprintf(err, errn, "Choose the disk file."); return 0; }
    if (!mgr_value_ok(nv->disk_path) || !mgr_value_ok(nv->iso) || !mgr_value_ok(nv->fw)) { snprintf(err, errn, "A path holds characters vslop cannot take."); return 0; }
    if (nv->disk == 1 && !(nv->disk_path[0] == '/' && vlp_is_file(nv->disk_path))) { snprintf(err, errn, "The disk file %s does not exist (give its full path).", nv->disk_path); return 0; }
    if (nv->iso[0] && !(nv->iso[0] == '/' && vlp_is_file(nv->iso))) { snprintf(err, errn, "The ISO file %s does not exist (give its full path).", nv->iso); return 0; }
    if (nv->fw[0] && !(nv->fw[0] == '/' && vlp_is_file(nv->fw))) { snprintf(err, errn, "The firmware file %s does not exist (give its full path).", nv->fw); return 0; }
    if (mgr_join(gm_env.library, nv->name, d, sizeof d) && lstat(d, &st) == 0) { snprintf(err, errn, "A VM or file named \"%s\" exists already in the library.", nv->name); return 0; }
    return 1;
}
/* the folder; diskp: where vslop -create makes the new disk ("" = none) */
int gm_new_begin(const GmNew *nv, char *dir, size_t dirn, char *diskp, size_t diskpn, char *err, size_t errn)
{
    static const char *const names[] = { "disk.img", "disk.vdi", "disk.vhdx" };
    diskp[0] = 0;
    if (!gm_new_check(nv, err, errn)) return 0;
    if (g_mkdir_with_parents(gm_env.library, 0700) != 0) { snprintf(err, errn, "Cannot create the library folder %s: %s.", gm_env.library, strerror(errno)); return 0; }
    if (!mgr_join(gm_env.library, nv->name, dir, dirn)) { snprintf(err, errn, "The library's path is too long."); return 0; }
    if (mkdir(dir, 0700) != 0) { snprintf(err, errn, "Cannot create the folder: %s.", strerror(errno)); return 0; }
    if (nv->disk == 0 && !mgr_join(dir, names[nv->format < 0 || nv->format > 2 ? 0 : nv->format], diskp, diskpn)) { rmdir(dir); snprintf(err, errn, "The library's path is too long."); return 0; }
    return 1;
}
int gm_new_finish(const GmNew *nv, const char *dir, const char *diskname, char *err, size_t errn)
{
    char tpl[MGR_PATH];
    MgrVm *vm = (MgrVm *)calloc(1, sizeof *vm);
    if (!vm) { snprintf(err, errn, "out of memory"); return 0; }
    snprintf(vm->name, sizeof vm->name, "%s", nv->name);
    mgr_preset(vm, nv->os, nv->fw);
    if (nv->os != MGR_OS_OTHER && !nv->fw[0]) vm->bios[0] = 0;
    if (nv->ram_mb) vm->ram_mb = nv->ram_mb;
    if (nv->cpus) vm->cpus = nv->cpus;
    snprintf(vm->cdrom, sizeof vm->cdrom, "%s", nv->iso);
    if (nv->iso[0]) snprintf(vm->boot, sizeof vm->boot, "dc");
    snprintf(vm->hda, sizeof vm->hda, "%s", nv->disk == 0 ? diskname : nv->disk == 1 ? nv->disk_path : "");
    int ok = 1;
    if (vm->bios[0]) {   /* the VM's own variables: from the pair's template, or from the one image's own store */
        int split = gm_fw_vars_for(vm->bios, nv->secure_boot, tpl, sizeof tpl);
        if (nv->secure_boot && !split) { snprintf(err, errn, "Secure Boot needs vslop's own OVMF_CODE.fd and OVMF_VARS_4M.ms.fd, which are not there."); free(vm); return 0; }
        if (split) ok = mgr_other_set(vm, "bios-vars", MGR_VARS_FILE) && mgr_other_set(vm, "bios-vars-from", tpl);
        else if (gm_fw_one_image(vm->bios)) ok = mgr_other_set(vm, "bios-vars", MGR_VARS_FILE);
    }
    if (!ok) snprintf(err, errn, "Too many options for vm.cfg.");
    ok = ok && gm_vm_save(dir, vm, err, errn);
    free(vm);
    return ok;
}
void gm_new_undo(const char *dir, const char *diskp)
{
    static const char *const mine[] = { "vm.cfg", "manager.cfg", MGR_LABELS_FILE };
    char p[MGR_PATH];
    if (diskp[0]) unlink(diskp);
    for (size_t i = 0; i < G_N_ELEMENTS(mine); i++) if (mgr_join(dir, mine[i], p, sizeof p)) unlink(p);
    rmdir(dir);
}

/* ------------------------------------------------------------ command line */
/* What Start runs, for showing: vslop -config ... as `vslop start` builds
 * it (no -attach: Linux has none), quoted for sh, credentials hidden. */
int gm_cmdline(const GmVm *v, char *out, size_t outn, unsigned *flags, char *err, size_t errn)
{
    char cfg[MGR_PATH], why[300], h[MGR_PATH + 64];
    const char *args[MGR_RUN_ARGS];
    size_t o = 0;
    int ok = 0, n = -1;
    *flags = 0;
    if (!v->ok) { snprintf(err, errn, "%s", v->err); return 0; }
    if (v->vm.extra[0] && !mgr_extra_ok(v->vm.extra, why, sizeof why)) { snprintf(err, errn, "%s", why); return 0; }
    char (*store)[MGR_PATH] = (char (*)[MGR_PATH])calloc(MGR_RUN_ARGS, MGR_PATH);
    MgrVm *vm = (MgrVm *)malloc(sizeof *vm);
    if (store && vm && mgr_join(v->dir, "vm.cfg", cfg, sizeof cfg)) {
        *vm = v->vm;
        for (int i = 0; i < vm->nusb && i < MGR_USB; i++) { if (vm->usbd[i].vid[0]) *flags |= GM_CL_USB; vm->usbd[i].at[0] = 0; }
        n = mgr_run_args(vm, v->folder, gm_env.vslop[0] ? gm_env.vslop : "vslop", cfg, args, store, MGR_RUN_ARGS);
    }
    ok = n > 0;
    for (int i = 0; ok && i < n; i++) {
        if (!strcmp(args[i], "-attach")) { i++; continue; }
        int hid = mgr_secret_hide(args[i], h, sizeof h);
        if (hid < 0) { ok = 0; break; }
        if (hid > 0) *flags |= GM_CL_HIDDEN;
        char *t = gm_text(h, 1);
        char *q = strpbrk(t, " \t'\"\\$`&|;<>()*?[]{}#~!") || !*t ? g_shell_quote(t) : g_strdup(t);
        int w = snprintf(out + o, outn - o, "%s%s", o ? " " : "", q);
        g_free(q);
        g_free(t);
        if (w < 0 || (size_t)w >= outn - o) ok = 0;
        else o += (size_t)w;
    }
    if (!ok) snprintf(err, errn, "The command line is too long, or its extra options do not split.");
    free(store);
    free(vm);
    return ok;
}

/* ------------------------------------------------------------ snapshots.cfg */
typedef struct { GmSnaps *l; GmSnap *cur; } GmSnParse;
static int gm_sn_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    GmSnParse *p = (GmSnParse *)ctx;
    (void)line; (void)err; (void)errn;
    if (!val) return 1;
    if (!strcmp(key, "current")) p->l->current = atoi(val);
    else if (!strcmp(key, "pending")) p->l->pending = 1;
    else if (!strcmp(key, "snapshot")) {
        if (p->l->n >= GM_SNAPS) { p->cur = NULL; return 1; }
        p->cur = &p->l->s[p->l->n++];
        memset(p->cur, 0, sizeof *p->cur);
        p->cur->id = atoi(val);
    } else if (!p->cur) return 1;
    else if (!strcmp(key, "parent")) p->cur->parent = atoi(val);
    else if (!strcmp(key, "name")) snprintf(p->cur->name, sizeof p->cur->name, "%s", val);
    else if (!strcmp(key, "state")) p->cur->state = 1;
    else if (!strcmp(key, "time")) snprintf(p->cur->time, sizeof p->cur->time, "%s", val);
    else if (!strcmp(key, "note")) {
        size_t k = strlen(p->cur->note);
        snprintf(p->cur->note + k, sizeof p->cur->note - k, "%s%s", k ? "\n" : "", strcmp(val, " ") ? val : "");
    }
    return 1;
}
void gm_snaps_load(const char *dir, GmSnaps *l)
{
    char p[MGR_PATH];
    size_t n = 0;
    memset(l, 0, sizeof *l);
    char *b = mgr_join(dir, "snapshots.cfg", p, sizeof p) ? vlp_read_file(p, 512 * 1024, &n) : NULL;
    if (!b) return;
    GmSnParse ps = { l, NULL };
    l->have = cfg_lex_lim(b, n, 512 * 1024, 8192, gm_sn_item, &ps, l->err, sizeof l->err);
    free(b);
}
const GmSnap *gm_snap_find(const GmSnaps *l, int id)
{
    for (int i = 0; i < l->n; i++) if (l->s[i].id == id) return &l->s[i];
    return NULL;
}
