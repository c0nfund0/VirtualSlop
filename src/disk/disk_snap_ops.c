/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * disk_snap_ops.c - vslop -snapshot VM list|take|restore|delete|repair:
 * the operations on a powered-off VM's disk snapshots (disk_snap.h).
 *
 * Every operation first opens the current state's images for writing and
 * keeps them open to the end (host_open(): exclusive), so it is refused
 * while the VM runs, and the VM cannot start while it works. Each one
 * commits by replacing snapshots.cfg atomically; what happens around the
 * commit is ordered so that a crash or power failure at any point leaves a
 * VM that starts, with its disks as before the operation or as after it:
 *
 *  take     1. the new images are listed as "drop" (pending = take) and
 *              written (vdi_create_diff(), flushed); a crash here leaves
 *              files that repair deletes.
 *           2. commit: the snapshot, the new images as the current state.
 *           3. the frozen images get the read-only attribute.
 *  restore  1. as take's 1, children of the snapshot's images.
 *           2. commit: the new images current, the old ones "drop"
 *              (pending = cleanup).
 *           3. the old images' files are deleted; the list without them.
 *  delete   (each disk's image I of the snapshot has one child C - more is
 *           refused, as VirtualBox does - or none)
 *           1. pending = delete N (a raw I's modification time is no longer
 *              checked: it is about to change).
 *           2. C is merged into I (vdi_merge(): C keeps reading as before
 *              at every step, so the VM still starts from the old list).
 *           3. commit: I takes C's place, the snapshot is gone, C is "drop"
 *              (pending = cleanup).
 *           4. C's children are pointed at I (vdi_relink()); they keep
 *              naming C until then, which is still there and still fits.
 *           5. C's file is deleted; the list without it (or no list at all
 *              when no snapshot is left: the disks are vm.cfg's again).
 *  repair   finishes what the list says was interrupted: a "delete N" is
 *           done again from step 2 (merging again gives the same result),
 *           headers are pointed at their listed parents, "drop" files are
 *           deleted.
 * The next operation repairs first; a VM starts in any of these states.
 *
 * Only files in the VM's Snapshots folder named {UUID}.vdi whose header
 * has that UUID are ever deleted, whatever snapshots.cfg lists.
 */
#include "disk/disk_snap.h"
#include "disk/vdi_diff.h"
#include "disk/disk_vdi.h"
#include "disk/disk_guard.h"
#include "core/vslop_config.h"
#include "core/term_filter.h"

typedef struct {
    char *folder;                        /* the VM folder: vm.cfg's, with its separator ("" = here) */
    char *cfg;                           /* vm.cfg */
    int ndisk;
    char *disk[DSNAP_MAX_DISKS];         /* vm.cfg's writable disks, as written (relative to folder when in it) */
    DsTree t;
    int have;                            /* t was loaded (snapshots.cfg exists) */
    HostFile lock[DSNAP_MAX_DISKS];      /* the current images, open for writing, per tree disk */
    int nlock;
} DsVm;

#define SAY(...) fprintf(stderr, "vslop: snapshot: " __VA_ARGS__)

/* cfg-sourced strings printed to the terminal go through the filter
 * (SEC-010, AUD-18); defined in the list section below */
static void ds_say(const char *s);
static void ds_say_n(const char *s, size_t n);

static char *ds_dup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (!p) die("out of memory");
    memcpy(p, s, n);
    return p;
}
static char *ds_path(const DsVm *vm, const char *p)
{
    char *r = dsnap_resolve(vm->folder, p);
    if (!r) die("out of memory");
    return r;
}
static int ds_ends_ci(const char *s, const char *suf)
{
    size_t n = strlen(s), m = strlen(suf);
    if (n < m) return 0;
    for (size_t i = 0; i < m; i++) {
        char a = s[n - m + i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (a != suf[i]) return 0;
    }
    return 1;
}
static void ds_need_host(void)
{
    if (!dsnap_host || !dsnap_host->mkdir || !dsnap_host->remove || !dsnap_host->set_readonly)
        die("snapshots: this build has no file operations for them");
}

/* ------------------------------------------------------------ the VM */
static void ds_vm_load(DsVm *vm, const char *arg)
{
    memset(vm, 0, sizeof *vm);
    size_t al = strlen(arg);
    if (ds_ends_ci(arg, ".cfg")) {
        vm->cfg = ds_dup(arg);
    } else {
        vm->cfg = (char *)malloc(al + 8);
        if (!vm->cfg) die("out of memory");
        snprintf(vm->cfg, al + 8, "%s%svm.cfg", arg, al && (arg[al - 1] == '/' || arg[al - 1] == '\\') ? "" : "/");
    }
    size_t dl = 0;
    for (const char *s = vm->cfg; *s; s++)
        if (*s == '/' || (cfg_win_paths && (*s == '\\' || (s == vm->cfg + 1 && *s == ':')))) dl = (size_t)(s - vm->cfg) + 1;
    vm->folder = (char *)malloc(dl + 1);
    if (!vm->folder) die("out of memory");
    memcpy(vm->folder, vm->cfg, dl);
    vm->folder[dl] = 0;
    /* vm.cfg's disks, read the way -config reads them */
    FILE *f = fopen(vm->cfg, "rb");
    if (!f) die("snapshot: cannot open %s (give the VM's folder or its vm.cfg)", vm->cfg);
    char *buf = (char *)malloc(CFG_MAX_FILE + 2), err[400];
    size_t n = buf ? fread(buf, 1, CFG_MAX_FILE + 1, f) : 0;
    fclose(f);
    if (!buf) die("out of memory");
    int cnt = 0;
    char **o = cfg_parse(vm->cfg, buf, n, &cnt, err, sizeof err);
    free(buf);
    if (!o) die("snapshot: %s: %s", vm->cfg, err);
    for (int i = 0; i + 1 < cnt; i++) {
        const char *file = NULL;
        if (!strcmp(o[i], "-hda")) file = o[++i];
        else if (!strcmp(o[i], "-drive")) {
            const char *v = o[++i], *fe = strstr(v, "file=");
            int skip = 0;
            for (const char *p = v; fe && p < fe; ) {
                size_t k = strcspn(p, ",");
                if ((k == 2 && !strncmp(p, "ro", 2)) || (k == 11 && !strncmp(p, "media=cdrom", 11))) skip = 1;
                p += k + (p[k] == ',');
            }
            if (fe && !skip) file = fe + 5;
        }
        if (!file) continue;
        if (ds_ends_ci(file, ".vbox"))
            die("snapshot: the disk %s is a VirtualBox VM (.vbox); take its snapshots in VirtualBox, or import a copy of it", file);
        if (vm->ndisk >= DSNAP_MAX_DISKS) die("snapshot: more than %d disks", DSNAP_MAX_DISKS);
        vm->disk[vm->ndisk++] = ds_dup(dl && !strncmp(file, vm->folder, dl) ? file + dl : file);
    }
    for (int i = 0; i < cnt; i++) free(o[i]);
    free(o);
    for (int d = 0; d < vm->ndisk; d++) {   /* vm.cfg names them: they may be anywhere (AUD-03) */
        char *p = ds_path(vm, vm->disk[d]);
        dsnap_trust_disk(p);
        free(p);
    }
    int got = dsnap_load(vm->folder, &vm->t, err, sizeof err);
    if (got < 0) die("snapshot: %s", err);
    vm->have = got;
}
/* AUD-03: every file the list names is in the VM folder, or a base image
 * vm.cfg names - before any of them is opened, locked, merged into or has
 * its attributes changed */
static void ds_vm_confine(const DsVm *vm)
{
    for (int i = 0; vm->have && i < vm->t.nimg; i++)
        if (!dsnap_image_allowed(vm->folder, &vm->t.img[i]))
            die("snapshot: %s names %s, outside the VM's folder and not one of vm.cfg's disks;\n"
                "  vslop does not open or change it (SECURITY.md AUD-03)", DSNAP_FILE, vm->t.img[i].path);
}
static void ds_vm_free(DsVm *vm)
{
    for (int i = 0; i < vm->nlock; i++) host_close(vm->lock[i]);
    vm->nlock = 0;
    for (int i = 0; i < vm->ndisk; i++) free(vm->disk[i]);
    if (vm->have) dsnap_free(&vm->t);
    free(vm->folder); free(vm->cfg);
}
static void ds_unlock(DsVm *vm)
{
    for (int i = 0; i < vm->nlock; i++) host_close(vm->lock[i]);
    vm->nlock = 0;
}
/* Open the current state's images for writing and keep them open: the VM
 * must not run (now, or while this works). */
static void ds_lock(DsVm *vm)
{
    ds_unlock(vm);
    int n = vm->have ? vm->t.ndisk : vm->ndisk;
    for (int d = 0; d < n; d++) {
        char *p = ds_path(vm, vm->have ? dsnap_image(&vm->t, vm->t.top[d])->path : vm->disk[d]);
        int ro = 0;
        if (!host_open(&vm->lock[d], p, 1, &ro)) {
            if (ro == HOST_OPEN_BUSY) die("snapshot: %s is in use: the VM is running (or another program has the disk open). Power it off first", p);
            die("snapshot: cannot open %s", p);
        }
        vm->nlock = d + 1;
        if (ro) die("snapshot: %s cannot be written (a read-only file?); the VM could not use it either", p);
        free(p);
    }
}
/* the lock handle of image id, if it is a current image */
static int ds_locked(const DsVm *vm, int id, HostFile *h)
{
    for (int d = 0; d < vm->nlock && d < vm->t.ndisk; d++)
        if (vm->t.top[d] == id) { *h = vm->lock[d]; return 1; }
    return 0;
}

static void ds_save(DsVm *vm)
{
    size_t n = 0;
    char *txt = dsnap_format(&vm->t, &n), *p = ds_path(vm, DSNAP_FILE);
    if (!txt) die("out of memory");
    /* what is written must read back: never commit a list vslop would refuse */
    char *chk = ds_dup(txt), err[300];
    DsTree back;
    if (!dsnap_parse(chk, n, &back, err, sizeof err)) die("snapshot: internal error, the new list does not check: %s", err);
    dsnap_free(&back);
    free(chk);
    if (!host_save_file(p, txt, (uint32_t)n))
        die("snapshot: cannot write %s%s; nothing has changed", p, host_io_error() == HOST_IO_FULL ? " (the drive is full)" : "");
    free(txt); free(p);
    vm->have = 1;
}

static int ds_next_img(const DsTree *t) { int m = 0; for (int i = 0; i < t->nimg; i++) if (t->img[i].id > m) m = t->img[i].id; return m + 1; }
static int ds_next_snap(const DsTree *t) { int m = 0; for (int i = 0; i < t->nsnap; i++) if (t->snap[i].id > m) m = t->snap[i].id; return m + 1; }
static int ds_children(const DsTree *t, int id, int *one)
{
    int n = 0;
    for (int i = 0; i < t->nimg; i++) if (t->img[i].parent == id && !t->img[i].drop) { n++; if (one) *one = t->img[i].id; }
    return n;
}
static int ds_depth(const DsTree *t, int id)
{
    int d = 0;
    for (const DsImage *im = dsnap_image(t, id); im && d <= DSNAP_MAX_DEPTH; im = dsnap_image(t, im->parent)) d++;
    return d;
}
static void ds_drop_image(DsTree *t, int id)
{
    for (int i = 0; i < t->nimg; i++)
        if (t->img[i].id == id) { free(t->img[i].path); t->img[i] = t->img[--t->nimg]; return; }
}
static void ds_set_pending(DsTree *t, const char *p) { free(t->pending); t->pending = p ? ds_dup(p) : NULL; }

/* What a child records of image im: its UUID and modification UUID. */
static void ds_ids_of(const DsVm *vm, const DsImage *im, uint8_t uuid[16], uint8_t modify[16])
{
    if (im->raw) { memcpy(uuid, im->uuid, 16); memcpy(modify, im->uuid, 16); return; }
    HostFile h;
    int own = ds_locked(vm, im->id, &h), ro = 0;
    char *p = ds_path(vm, im->path), err[300];
    if (!own && !host_open(&h, p, 0, &ro)) die("snapshot: cannot open %s%s", p, host_open_why(ro));
    if (!vdi_ids(h, uuid, modify, NULL, err, sizeof err)) die("snapshot: %s: %s", p, err);
    if (memcmp(uuid, im->uuid, 16)) die("snapshot: %s is not the image %s lists (its UUID differs)", p, DSNAP_FILE);
    if (!own) host_close(h);
    free(p);
}

/* "Snapshots/{UUID}.vdi" for uuid */
static char *ds_new_name(const uint8_t uuid[16])
{
    char u[40], *p = (char *)malloc(64);
    if (!p) die("out of memory");
    dsnap_uuid_text(uuid, u);
    snprintf(p, 64, "%s/%s.vdi", DSNAP_DIR, u);
    return p;
}
/* Delete an image's file: only one of vslop's own (ds_new_name()'s name,
 * a differencing VDI with that UUID). 1 = gone (or was not there). */
static int ds_delete_file(const DsVm *vm, const DsImage *im)
{
    char *p = ds_path(vm, im->path);
    int ours = dsnap_own_name(im) && dsnap_path_inside(vm->folder, im->path), ok = 0;
    if (!ours) { SAY("note: %s is not one of vslop's snapshot images; left in place\n", p); free(p); return 1; }
    if (!host_path_exists(p)) { free(p); return 1; }
    HostFile h;
    int ro = 0;
    if (host_open(&h, p, 0, &ro)) {
        VdiHdr hd;
        const char *why;
        ours = vdi_header(h, &hd, &why) && !why && hd.type == 4 && !memcmp(hd.uuid, im->uuid, 16);
        host_close(h);
        if (ours) ok = dsnap_host->remove(p);
        else SAY("note: %s does not hold the image %s lists; left in place\n", p, DSNAP_FILE);
        if (ours && !ok) SAY("note: could not delete %s (no longer used; delete it by hand)\n", p);
    } else {
        SAY("note: cannot open %s%s to delete it (no longer used)\n", p, host_open_why(ro));
    }
    free(p);
    return ok || !ours;
}

static void ds_now(char *out, size_t n)
{
    HostTime tm;
    int utc = g_rtc_utc;
    g_rtc_utc = 0;   /* the owner's clock, as the manager shows it */
    host_time(&tm);
    g_rtc_utc = utc;
    snprintf(out, n, "%04d-%02d-%02d %02d:%02d:%02d", tm.year, tm.month, tm.day, tm.hour, tm.min, tm.sec);
}

/* Room for `need` more bytes on the drive of path, -disk-reserve's floor
 * kept (disk_guard.h). Dies with what is missing. */
static void ds_space(const char *path, uint64_t need, const char *what)
{
    char vol[300];
    uint64_t fr = host_free_space(path, vol, sizeof vol);
    if (fr == UINT64_MAX) return;
    if (fr < need || fr - need < g_disk_reserve)
        die("snapshot: %s needs up to %llu MB on %s, which has %llu MB free; vslop keeps %llu MB free there\n"
            "  (-disk-reserve). Free some space first", what, (unsigned long long)(need >> 20), vol,
            (unsigned long long)(fr >> 20), (unsigned long long)(g_disk_reserve >> 20));
}

/* A new differencing image on top of image `parent` for disk d, listed as
 * "drop" until the caller commits. Returns its id. */
static int ds_add_overlay(DsVm *vm, int parent)
{
    DsTree *t = &vm->t;
    if (t->nimg >= DSNAP_MAX_IMAGES) die("snapshot: more than %d images", DSNAP_MAX_IMAGES);
    DsImage *im = &t->img[t->nimg];
    memset(im, 0, sizeof *im);
    im->id = ds_next_img(t);
    im->parent = parent;
    im->drop = 1;
    if (!vdi_uuid_new(im->uuid)) die("snapshot: no random numbers from the host");
    im->path = ds_new_name(im->uuid);
    t->nimg++;
    return im->id;
}
/* Write the file of overlay id (listed by ds_add_overlay(), saved). */
static void ds_write_overlay(DsVm *vm, int id)
{
    DsImage *im = dsnap_image(&vm->t, id), *par = dsnap_image(&vm->t, im->parent);
    uint8_t pu[16], pm[16];
    ds_ids_of(vm, par, pu, pm);
    uint64_t size = par->size;
    if (!par->raw) {
        HostFile h;
        int own = ds_locked(vm, par->id, &h), ro = 0;
        char *p = ds_path(vm, par->path), err[300];
        if (!own && !host_open(&h, p, 0, &ro)) die("snapshot: cannot open %s%s", p, host_open_why(ro));
        if (!vdi_ids(h, pu, pm, &size, err, sizeof err)) die("snapshot: %s: %s", p, err);
        if (!own) host_close(h);
        free(p);
    }
    char *dir = ds_path(vm, DSNAP_DIR), *p = ds_path(vm, im->path), err[400];
    if (!dsnap_host->mkdir(dir)) die("snapshot: cannot create the folder %s", dir);
    if (!vdi_create_diff(p, size, pu, pm, im->uuid, err, sizeof err)) die("snapshot: %s", err);
    free(dir); free(p);
}

/* ------------------------------------------------------------ repair */
static void ds_finish(DsVm *vm);
static void ds_delete_run(DsVm *vm, DsSnap *s, int resume);

/* Point every differencing image's header at the parent the list gives
 * (after a delete, C's children still name C until this). */
static void ds_relink_all(DsVm *vm)
{
    DsTree *t = &vm->t;
    for (int i = 0; i < t->nimg; i++) {
        DsImage *im = &t->img[i];
        if (im->drop || !im->parent || im->raw) continue;
        DsImage *par = dsnap_image(t, im->parent);
        uint8_t pu[16], pm[16];
        ds_ids_of(vm, par, pu, pm);
        HostFile h;
        int own = ds_locked(vm, im->id, &h), ro = 0, top = 0;
        for (int d = 0; d < t->ndisk; d++) top |= t->top[d] == im->id;
        char *p = ds_path(vm, im->path), err[300];
        VdiHdr hd;
        const char *why = NULL;
        if (!own && !host_open(&h, p, 0, &ro)) die("snapshot: cannot open %s%s", p, host_open_why(ro));
        if (!vdi_header(h, &hd, &why) || why) die("snapshot: %s: %s", p, why ? why : "not a VDI image");
        int fix = memcmp(hd.link, pu, 16) || memcmp(hd.pmodify, pm, 16);
        if (fix && !own) {
            host_close(h);
            dsnap_host->set_readonly(p, 0);
            if (!host_open(&h, p, 1, &ro) || ro) die("snapshot: cannot open %s for writing%s", p, host_open_why(ro));
        }
        if (fix && !vdi_relink(h, pu, pm, err, sizeof err)) die("snapshot: %s: %s", p, err);
        if (fix) SAY("%s now builds on %s\n", im->path, par->path);
        if (!own) host_close(h);
        if (fix && !own && !top) dsnap_host->set_readonly(p, 1);
        free(p);
    }
}
/* Delete the "drop" images, clear pending, save (or remove the list when no
 * snapshot is left). */
static void ds_finish(DsVm *vm)
{
    DsTree *t = &vm->t;
    ds_relink_all(vm);
    for (int i = 0; i < t->nimg; ) {
        if (t->img[i].drop && ds_delete_file(vm, &t->img[i])) { ds_drop_image(t, t->img[i].id); continue; }
        if (t->img[i].drop) { i++; continue; }   /* kept listed: the next repair tries again */
        i++;
    }
    int left = 0;
    for (int i = 0; i < t->nimg; i++) left |= t->img[i].drop;
    ds_set_pending(t, left ? "cleanup" : NULL);
    for (int d = 0; d < t->ndisk; d++) {   /* the current images are never read-only */
        char *p = ds_path(vm, dsnap_image(t, t->top[d])->path);
        dsnap_host->set_readonly(p, 0);
        free(p);
    }
    if (!t->nsnap && !left) {   /* no snapshot left: the disks vm.cfg names are the VM's again */
        char *p = ds_path(vm, DSNAP_FILE);
        if (!dsnap_host->remove(p)) die("snapshot: cannot delete %s", p);
        free(p);
        dsnap_free(t);
        vm->have = 0;
        return;
    }
    ds_save(vm);
}
static void ds_repair(DsVm *vm, int say)
{
    if (!vm->have || !vm->t.pending) { if (say) printf("nothing to repair\n"); return; }
    SAY("finishing an interrupted operation (%s)\n", vm->t.pending);
    int id = 0;
    if (sscanf(vm->t.pending, "delete %d", &id) == 1 && dsnap_snap(&vm->t, id)) {
        ds_delete_run(vm, dsnap_snap(&vm->t, id), 1);
        return;
    }
    ds_finish(vm);
}

/* ------------------------------------------------------------ take */
static int ds_name_ok(const char *name, char *err, size_t errn)
{
    size_t n = strlen(name);
    if (!n || n > DSNAP_NAME_MAX) { snprintf(err, errn, "a snapshot's name is 1 to %d bytes", DSNAP_NAME_MAX); return 0; }
    for (size_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7F) { snprintf(err, errn, "the name has a control character"); return 0; }
        size_t l = cfg_utf8_len((const unsigned char *)name + i, n - i);
        if (!l) { snprintf(err, errn, "the name is not valid UTF-8"); return 0; }
        i += l;
    }
    if (name[0] == '#') { snprintf(err, errn, "a name cannot start with '#' (that is how numbers are given)"); return 0; }
    return 1;
}
/* the disks of vm.cfg and of the list are the same ones */
static void ds_disks_match(const DsVm *vm)
{
    int ok = vm->t.ndisk == vm->ndisk;
    for (int d = 0; ok && d < vm->ndisk; d++) ok = dsnap_same_path(vm->disk[d], vm->t.disk[d]);
    if (ok) return;
    fprintf(stderr, "vslop: snapshot: vm.cfg's disks are not the ones the snapshots hold:\n  vm.cfg:");
    for (int d = 0; d < vm->ndisk; d++) fprintf(stderr, " %s", vm->disk[d]);
    fprintf(stderr, "\n  %s:", DSNAP_FILE);
    for (int d = 0; d < vm->t.ndisk; d++) fprintf(stderr, " %s", vm->t.disk[d]);
    die("\n  Put the disks back in vm.cfg, or delete every snapshot first");
}
static void ds_take(DsVm *vm, const char *name, const char *note)
{
    char err[400];
    if (!ds_name_ok(name, err, sizeof err)) die("snapshot: %s", err);
    if (note && strlen(note) > DSNAP_NOTE_MAX) die("snapshot: the note is longer than %d bytes", DSNAP_NOTE_MAX);
    for (const char *p = note; p && *p; p++)
        if ((unsigned char)*p < 0x20 && *p != '\n' && *p != '\t') die("snapshot: the note has a control character");
    if (!vm->ndisk) die("snapshot: the VM has no disk that it writes (CDs and read-only disks are not in snapshots)");
    if (vm->have) {
        ds_disks_match(vm);
        if (dsnap_find(&vm->t, name)) die("snapshot: there is a snapshot named \"%s\" already", name);
        if (vm->t.nsnap >= DSNAP_MAX_SNAPS) die("snapshot: the VM has %d snapshots, the most it can have; delete one first", vm->t.nsnap);
        for (int d = 0; d < vm->t.ndisk; d++)
            if (ds_depth(&vm->t, vm->t.top[d]) >= DSNAP_MAX_DEPTH - 1)
                die("snapshot: disk %s has %d snapshots in a row, the most a chain can have; delete one of them first", vm->t.disk[d], DSNAP_MAX_DEPTH - 1);
    }
    /* each current image must open as the VM opens it (not as a read-only
     * image of VirtualBox's own snapshots), before anything is changed */
    for (int d = 0; d < vm->ndisk; d++) {
        char *p = ds_path(vm, vm->have ? dsnap_image(&vm->t, vm->t.top[d])->path : vm->disk[d]);
        Disk dk;
        memset(&dk, 0, sizeof dk);
        dk.ssz = 512;
        if (vdi_open(&dk, p, 1) && (dk.vdi->mem || dk.ro))
            die("snapshot: %s is opened read-only when the VM runs (see above); a snapshot of it would not hold the VM's writes", p);
        vdi_release_all();
        free(p);
    }
    ds_lock(vm);
    DsTree *t = &vm->t;
    if (!vm->have) {   /* the first snapshot: the list starts with vm.cfg's disks as they are */
        memset(t, 0, sizeof *t);
        t->img = (DsImage *)calloc(DSNAP_MAX_IMAGES, sizeof *t->img);
        t->snap = (DsSnap *)calloc(DSNAP_MAX_SNAPS, sizeof *t->snap);
        if (!t->img || !t->snap) die("out of memory");
        t->ndisk = t->ntop = vm->ndisk;
        for (int d = 0; d < vm->ndisk; d++) {
            DsImage *im = &t->img[t->nimg++];
            t->disk[d] = ds_dup(vm->disk[d]);
            im->id = d + 1;
            im->path = ds_dup(vm->disk[d]);
            t->top[d] = im->id;
            VdiHdr hd;
            const char *why;
            if (vdi_header(vm->lock[d], &hd, &why)) {
                if (why) die("snapshot: %s: %s", im->path, why);
                memcpy(im->uuid, hd.uuid, 16);
                int z = 1;
                for (int k = 0; k < 16; k++) z &= !hd.uuid[k];
                if (z) die("snapshot: %s is a VDI image without a UUID (a very old format); convert it first", im->path);
            } else {
                im->raw = 1;
                if (!vdi_uuid_new(im->uuid)) die("snapshot: no random numbers from the host");
            }
        }
    }
    /* 1: the new images, listed as "drop", then written */
    int newid[DSNAP_MAX_DISKS];
    for (int d = 0; d < t->ndisk; d++) newid[d] = ds_add_overlay(vm, t->top[d]);
    ds_set_pending(t, "take");
    ds_save(vm);
    for (int d = 0; d < t->ndisk; d++) {
        DsImage *top = dsnap_image(t, t->top[d]);
        if (top->raw) {   /* what the start checks: the file as it is frozen */
            char *p = ds_path(vm, top->path);
            top->size = host_size(vm->lock[d]);
            top->mtime = 0;
            if (dsnap_host->stamp) dsnap_host->stamp(p, &top->mtime);
            free(p);
        }
        ds_write_overlay(vm, newid[d]);
    }
    /* 2: commit */
    DsSnap *s = &t->snap[t->nsnap++];
    memset(s, 0, sizeof *s);
    s->id = ds_next_snap(t);
    s->parent = t->current;
    s->name = ds_dup(name);
    char now[64];
    ds_now(now, sizeof now);
    s->time = ds_dup(now);
    s->note = note && *note ? ds_dup(note) : NULL;
    int frozen[DSNAP_MAX_DISKS];
    for (int d = 0; d < t->ndisk; d++) {
        frozen[d] = s->img[d] = t->top[d];
        t->top[d] = newid[d];
        dsnap_image(t, newid[d])->drop = 0;
    }
    t->current = s->id;
    ds_set_pending(t, NULL);
    ds_save(vm);
    /* 3: the frozen images read-only on the host too */
    ds_unlock(vm);
    for (int d = 0; d < t->ndisk; d++) {
        char *p = ds_path(vm, dsnap_image(t, frozen[d])->path);
        if (!dsnap_host->set_readonly(p, 1)) SAY("note: could not make %s read-only (vslop keeps it unchanged all the same)\n", p);
        free(p);
    }
    printf("took snapshot \"%s\" (#%d) of %d disk%s\n", name, s->id, t->ndisk, t->ndisk > 1 ? "s" : "");
}

/* ------------------------------------------------------------ restore */
static void ds_restore(DsVm *vm, const char *name)
{
    if (!vm->have) die("snapshot: the VM has no snapshots");
    DsTree *t = &vm->t;
    DsSnap *s = dsnap_find(t, name);
    if (!s) die("snapshot: no snapshot named \"%s\" (vslop -snapshot VM list shows them)", name);
    ds_lock(vm);
    int sid = s->id, newid[DSNAP_MAX_DISKS], old[DSNAP_MAX_DISKS];
    for (int d = 0; d < t->ndisk; d++) newid[d] = ds_add_overlay(vm, dsnap_snap(t, sid)->img[d]);
    ds_set_pending(t, "restore");
    ds_save(vm);
    for (int d = 0; d < t->ndisk; d++) ds_write_overlay(vm, newid[d]);
    for (int d = 0; d < t->ndisk; d++) {
        old[d] = t->top[d];
        t->top[d] = newid[d];
        dsnap_image(t, newid[d])->drop = 0;
        dsnap_image(t, old[d])->drop = 1;
    }
    t->current = sid;
    ds_set_pending(t, "cleanup");
    ds_save(vm);
    ds_unlock(vm);
    ds_finish(vm);
    printf("restored snapshot \"%s\": the disks are as they were when it was taken\n", name);
}

/* ------------------------------------------------------------ delete */
static void ds_delete_run(DsVm *vm, DsSnap *s, int resume)
{
    DsTree *t = &vm->t;
    int sid = s->id, child[DSNAP_MAX_DISKS], img[DSNAP_MAX_DISKS], nch = -1;
    char pend[32];
    for (int d = 0; d < t->ndisk; d++) {
        img[d] = s->img[d];
        child[d] = 0;
        int n = ds_children(t, img[d], &child[d]);
        if (n > 1) {
            int later = 0;
            for (int i = 0; i < t->nsnap; i++) later += t->snap[i].parent == sid;
            die("snapshot: \"%s\" has %d states built on it (%d later snapshot%s%s); vslop can delete a snapshot with one at most.\n"
                "  Delete the snapshots of all but one of those branches first", s->name, n, later, later == 1 ? "" : "s",
                t->current == sid ? " and the current state" : "");
        }
        if (nch >= 0 && (n > 0) != nch) die("snapshot: the disks' images of \"%s\" do not agree; run repair", s->name);
        nch = n > 0;
    }
    ds_lock(vm);
    if (nch) {
        /* room first: each merge may grow its parent */
        for (int d = 0; d < t->ndisk; d++) {
            DsImage *I = dsnap_image(t, img[d]), *C = dsnap_image(t, child[d]);
            HostFile hc, hi;
            int ownc = ds_locked(vm, C->id, &hc), ro = 0;
            char *pc = ds_path(vm, C->path), *pi = ds_path(vm, I->path), err[400];
            if (!ownc && !host_open(&hc, pc, 0, &ro)) die("snapshot: cannot open %s%s", pc, host_open_why(ro));
            if (!host_open(&hi, pi, 0, &ro)) die("snapshot: cannot open %s%s", pi, host_open_why(ro));
            uint64_t need = 0;
            if (!vdi_merge_need(hc, hi, I->raw, &need, err, sizeof err)) die("snapshot: %s into %s: %s", pc, pi, err);
            host_close(hi);
            if (!ownc) host_close(hc);
            ds_space(pi, need, "merging the snapshot's changes");
            free(pc); free(pi);
        }
        /* 1 */
        snprintf(pend, sizeof pend, "delete %d", sid);
        ds_set_pending(t, pend);
        for (int d = 0; d < t->ndisk; d++) dsnap_image(t, img[d])->mtime = 0;
        ds_save(vm);
        /* 2: merge each C into its I */
        for (int d = 0; d < t->ndisk; d++) {
            DsImage *I = dsnap_image(t, img[d]), *C = dsnap_image(t, child[d]);
            HostFile hc, hi;
            int ownc = ds_locked(vm, C->id, &hc), ro = 0;
            char *pc = ds_path(vm, C->path), *pi = ds_path(vm, I->path), err[400];
            if (!ownc && !host_open(&hc, pc, 0, &ro)) die("snapshot: cannot open %s%s", pc, host_open_why(ro));
            dsnap_host->set_readonly(pi, 0);
            if (!host_open(&hi, pi, 1, &ro) || ro) die("snapshot: cannot open %s for writing%s", pi, host_open_why(ro));
            if (!vdi_merge(hc, hi, I->raw, err, sizeof err))
                die("snapshot: merging %s into %s: %s\n  Nothing is lost: the VM still starts as before; repair tries again", pc, pi, err);
            if (I->raw) I->size = host_size(hi);
            host_close(hi);
            if (!ownc) host_close(hc);
            if (I->raw && dsnap_host->stamp) dsnap_host->stamp(pi, &I->mtime);
            free(pc); free(pi);
        }
        /* 3: commit - I takes C's place */
        for (int d = 0; d < t->ndisk; d++) {
            int c = child[d], i = img[d];
            for (int e = 0; e < t->ndisk; e++) if (t->top[e] == c) t->top[e] = i;
            for (int k = 0; k < t->nsnap; k++) for (int e = 0; e < t->ndisk; e++) if (t->snap[k].img[e] == c) t->snap[k].img[e] = i;
            for (int k = 0; k < t->nimg; k++) if (t->img[k].parent == c) t->img[k].parent = i;
            dsnap_image(t, c)->drop = 1;
            dsnap_image(t, c)->parent = 0;   /* no longer part of any chain */
        }
    } else {
        for (int d = 0; d < t->ndisk; d++) {
            DsImage *I = dsnap_image(t, img[d]);
            if (!I->parent) die("snapshot: \"%s\" holds the base disk %s and nothing builds on it; run repair", s->name, I->path);
            I->drop = 1;
        }
    }
    for (int k = 0; k < t->nsnap; k++) if (t->snap[k].parent == sid) t->snap[k].parent = s->parent;
    if (t->current == sid) t->current = s->parent;
    char *gone = ds_dup(s->name);
    free(s->name); free(s->time); free(s->note); free(s->state);
    *s = t->snap[--t->nsnap];
    ds_set_pending(t, "cleanup");
    /* a deleted root with a branch left: the list must still check */
    ds_save(vm);
    /* 4, 5 */
    for (int d = 0; d < t->ndisk; d++) {   /* frozen images stay read-only; a new current one is writable */
        DsImage *I = dsnap_image(t, img[d]);
        if (!I || I->drop) continue;
        int top = 0;
        for (int e = 0; e < t->ndisk; e++) top |= t->top[e] == I->id;
        char *p = ds_path(vm, I->path);
        if (!top) dsnap_host->set_readonly(p, 1);
        free(p);
    }
    ds_unlock(vm);
    ds_finish(vm);
    printf("%s snapshot \"", resume ? "finished deleting" : "deleted");
    ds_say(gone);   /* from snapshots.cfg: through the terminal filter (AUD-18) */
    printf("\"%s\n", nch ? " (its changes merged into the next state)" : "");
    free(gone);
}

/* ------------------------------------------------------------ list */
/* Names, notes and times come from snapshots.cfg - untrusted like guest
 * output: print them through the terminal filter (SEC-010, AUD-18). */
static void ds_say_n(const char *s, size_t n)
{
    TermFilter tf;
    memset(&tf, 0, sizeof tf);
    uint8_t ob[TF_SEQ_MAX + 2];
    for (size_t i = 0; i < n; i++) {
        size_t k = term_filter(&tf, (uint8_t)s[i], ob);
        if (k) fwrite(ob, 1, k, stdout);
    }
}
static void ds_say(const char *s) { ds_say_n(s, strlen(s)); }
static void ds_list_one(const DsTree *t, int parent, int depth)
{
    for (int i = 0; i < t->nsnap; i++) {
        const DsSnap *s = &t->snap[i];
        if (s->parent != parent) continue;
        printf("%*s#%d  ", 2 + depth * 2, "", s->id);
        ds_say(s->name);
        printf("%s  (", s->id == t->current ? "  <- current state" : "");
        ds_say(s->time ? s->time : "?");
        printf(")\n");
        for (const char *p = s->note; p && *p; ) {
            size_t l = strcspn(p, "\n");
            printf("%*s  ", 2 + depth * 2, "");
            ds_say_n(p, l);
            putchar('\n');
            p += l + (p[l] == '\n');
        }
        ds_list_one(t, s->id, depth + 1);
    }
}
static void ds_list(DsVm *vm, int files)
{
    if (!vm->have) { printf("no snapshots (vm.cfg's disks:"); for (int d = 0; d < vm->ndisk; d++) printf(" %s", vm->disk[d]); printf(")\n"); return; }
    const DsTree *t = &vm->t;
    printf("%d snapshot%s of %d disk%s:\n", t->nsnap, t->nsnap == 1 ? "" : "s", t->ndisk, t->ndisk == 1 ? "" : "s");
    ds_list_one(t, 0, 0);
    if (t->pending) printf("interrupted operation: %s (vslop -snapshot VM repair finishes it)\n", t->pending);
    if (!files) return;
    printf("files:\n");
    for (int d = 0; d < t->ndisk; d++) {
        printf("  disk %s: current %s\n", t->disk[d], dsnap_image(t, t->top[d])->path);
        for (int i = 0; i < t->nsnap; i++) printf("    #%d %s\n", t->snap[i].id, dsnap_image(t, t->snap[i].img[d])->path);
    }
}

/* ------------------------------------------------------------ main */
int dsnap_main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr,
                "usage: vslop -snapshot VM list [-files]\n"
                "       vslop -snapshot VM take NAME [-note TEXT]     (\\n in TEXT: a new line)\n"
                "       vslop -snapshot VM restore NAME [-keep NAME2] (-keep: take NAME2 of the current state first)\n"
                "       vslop -snapshot VM delete NAME\n"
                "       vslop -snapshot VM repair\n"
                "  VM is the VM's folder or its vm.cfg; NAME may also be #NUMBER. The VM must be powered off.\n");
        return 1;
    }
    const char *cmd = argv[1];
    DsVm vm;
    ds_vm_load(&vm, argv[0]);
    if (!strcmp(cmd, "list")) {
        ds_list(&vm, argc > 2 && !strcmp(argv[2], "-files"));
        ds_vm_free(&vm);
        return 0;
    }
    ds_need_host();
    ds_vm_confine(&vm);
    if (strcmp(cmd, "repair") && strcmp(cmd, "take") && strcmp(cmd, "restore") && strcmp(cmd, "delete")) die("snapshot: unknown command \"%s\"", cmd);
    if (strcmp(cmd, "repair") && argc < 3) die("snapshot: %s needs a snapshot's name", cmd);
    if (vm.have && vm.t.pending) {   /* an interrupted operation first */
        ds_lock(&vm);
        ds_repair(&vm, 0);
        ds_unlock(&vm);
    }
    if (!strcmp(cmd, "repair")) {
        if (vm.have && vm.t.pending) die("snapshot: the interrupted operation could not be finished; see above");
        printf("the snapshots are in order\n");
    } else if (!strcmp(cmd, "take")) {
        char *note = NULL;
        if (argc > 4 && !strcmp(argv[3], "-note")) {
            note = ds_dup(argv[4]);
            for (char *p = note, *q = note; ; ) {   /* "\n": a new line */
                if (p[0] == '\\' && p[1] == 'n') { *q++ = '\n'; p += 2; continue; }
                if (!(*q++ = *p++)) break;
            }
        }
        ds_take(&vm, argv[2], note);
        free(note);
    } else if (!strcmp(cmd, "restore")) {
        if (argc > 4 && !strcmp(argv[3], "-keep")) {
            if (!vm.have || !dsnap_find(&vm.t, argv[2])) die("snapshot: no snapshot named \"%s\"", argv[2]);
            ds_take(&vm, argv[4], NULL);
        }
        ds_restore(&vm, argv[2]);
    } else {
        if (!vm.have) die("snapshot: the VM has no snapshots");
        DsSnap *s = dsnap_find(&vm.t, argv[2]);
        if (!s) die("snapshot: no snapshot named \"%s\"", argv[2]);
        ds_delete_run(&vm, s, 0);
    }
    ds_vm_free(&vm);
    return 0;
}
