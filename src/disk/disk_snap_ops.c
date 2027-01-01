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
 *           1. pending = delete N (a raw I's modification time and content
 *              hash are no longer checked: it is about to change).
 *           2. C is merged into I (vdi_merge(): C keeps reading as before
 *              at every step, so the VM still starts from the old list).
 *           3. commit: I takes C's place, the snapshot is gone, C is "drop"
 *              (pending = cleanup).
 *           4. C's children are pointed at I (vdi_relink()); they keep
 *              naming C until then, which is still there and still fits.
 *           5. C's file is deleted; the list without it (or no list at all
 *              when no snapshot is left: the disks are vm.cfg's again).
 *  detach-disk DISK keep (0.7: the disk leaves vm.cfg, its snapshots are
 *           kept): one commit - the disk moves from the disk lines to an
 *           "aside" line, its images stay listed as they are (none written,
 *           opened or deleted), each snapshot keeps its image of it in
 *           "aside-images"; the other disks go on as before.
 *  detach-disk DISK merge (0.7: the disk's snapshots go, its current state
 *           is merged into its base - the file vm.cfg named)
 *           1. commit: the disk set aside as for keep, no snapshot keeps an
 *              image of it, the images off its current chain "drop", its
 *              base's time and hash no longer checked, pending =
 *              merge-disk B (B: the base's image number). The disk's last
 *              snapshot gone, every snapshot goes (they hold no disk).
 *           2. the image C right above B is merged into B (vdi_merge(): C
 *              and everything above it read as before at every step);
 *              commit: B takes C's place, C "drop". Repeated until B is the
 *              disk's top; a crash: repair merges C again (the same result).
 *           3. commit: the disk and B leave the list (B is the disk's own
 *              file again, writable), pending = cleanup; then as restore's 3.
 *  combine  (0.7: every snapshot goes, each disk becomes one image holding
 *           its current state, at the path vm.cfg names; raw and VDI bases
 *           only: refused while a disk's snapshots are VHDs or VHDXs)
 *           1. pending = combine 1; for each disk a new image next to its
 *              base (BASE.vslop-combine: one drive, so the switch is a
 *              rename) gets what the chain reads as now (vdi_combine()),
 *              flushed. A refusal or a crash here: the new files are
 *              deleted, nothing else has changed (repair: the same).
 *           2. pending = combine 2 (a raw base's time and hash are no longer
 *              checked); each new image is renamed over its base
 *              (DsnapHost.replace). A VDI base's replacement keeps its UUID
 *              and modification UUID, a raw one is the same size, so the
 *              images above it still fit it - and read as before, since
 *              the new base holds what showed through them. From here
 *              repair goes forward: the new images left are renamed.
 *           3. commit: no snapshots, each disk's base current, every other
 *              image "drop" (pending = cleanup); then as restore's 3 (the
 *              state files go too, and the list itself).
 *  repair   finishes what the list says was interrupted: a "delete N" is
 *           done again from step 2 (merging again gives the same result),
 *           a "merge-disk B" from its step 2, a "combine 1" undone, a
 *           "combine 2" finished, headers are pointed at their listed
 *           parents, "drop" files are deleted.
 * The next operation repairs first; a VM starts in any of these states.
 *
 * Only files in the VM's Snapshots folder named {UUID}.vdi whose header
 * has that UUID are ever deleted, whatever snapshots.cfg lists.
 *
 * A VHD or VHDX disk (0.7.0) gets snapshot images of its own format,
 * Snapshots/{UUID}.vhd or .vhdx (disk_chain.h): the same steps, with
 * vxc_create_diff(), vxc_merge() and vxc_relink() in place of the VDI
 * ones, and the same deletion rule (the name, and a differencing image of
 * that identity). A raw disk's snapshot images stay VDIs.
 */
#include "disk/disk_snap.h"
#include "disk/vdi_diff.h"
#include "disk/disk_vdi.h"
#include "disk/disk_vhd.h"
#include "disk/disk_chain.h"
#include "disk/disk_guard.h"
#include "core/vslop_config.h"
#include "core/term_filter.h"

typedef struct {
    char *folder;                        /* the VM folder: vm.cfg's, with its separator ("" = here) */
    char *cfg;                           /* vm.cfg */
    int vbox;                            /* imported in place: cold start only */
    int ndisk;
    char *disk[DSNAP_MAX_DISKS];         /* vm.cfg's writable disks, as written (relative to folder when in it) */
    DsTree t;
    int have;                            /* t was loaded (snapshots.cfg exists) */
    HostFile lock[DSNAP_MAX_DISKS];      /* the current images, open for writing, per tree disk */
    int nlock;
    const DsLiveOps *live;               /* dsnap_live(): the VM runs; lock[] are its own handles */
    Disk *run[DSNAP_MAX_DISKS];          /* live: the running disk of each tree disk */
} DsVm;

#define SAY(...) fprintf(stderr, "vslop: snapshot: " __VA_ARGS__)

/* An operation that cannot go on says why in ds_err and returns 0 (NULL
 * for a pointer); dsnap_main() prints it and returns the command's exit
 * status 1. Files are left as the crash-safe
 * order above allows: the next operation repairs. */
static char ds_err[1024];
#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 1, 2)))   /* %llu, as die()'s vsnprintf() takes it there */
#elif defined(__GNUC__)
__attribute__((format(printf, 1, 2)))
#endif
static int ds_fail(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(ds_err, sizeof ds_err, fmt, a);
    va_end(a);
    return 0;
}

/* cfg-sourced strings printed to the terminal go through the filter
 * (SEC-010, AUD-18); defined in the list section below */
static void ds_say(const char *s);
static void ds_say_n(const char *s, size_t n);
static void ds_put(FILE *to, const char *s, size_t n);

static char *ds_dup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (!p) { ds_fail("out of memory"); return NULL; }
    memcpy(p, s, n);
    return p;
}
/* -note's text: "\n" is a new line */
static char *ds_note(const char *s)
{
    char *note = ds_dup(s);
    if (note)
        for (char *p = note, *q = note; ; ) {
            if (p[0] == '\\' && p[1] == 'n') { *q++ = '\n'; p += 2; continue; }
            if (!(*q++ = *p++)) break;
        }
    return note;
}
static char *ds_path(const DsVm *vm, const char *p)
{
    char *r = dsnap_resolve(vm->folder, p);
    if (!r) ds_fail("out of memory");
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
static int ds_need_host(void)
{
    if (!dsnap_host || !dsnap_host->mkdir || !dsnap_host->remove || !dsnap_host->set_readonly)
        return ds_fail("snapshots: this build has no file operations for them");
    return 1;
}

/* ------------------------------------------------------------ the VM */
static int ds_vm_read(DsVm *vm, const char *arg, int resume_probe)
{
    memset(vm, 0, sizeof *vm);
    size_t al = strlen(arg);
    if (ds_ends_ci(arg, ".cfg")) {
        if (!(vm->cfg = ds_dup(arg))) return 0;
    } else {
        vm->cfg = (char *)malloc(al + 8);
        if (!vm->cfg) return ds_fail("out of memory");
        snprintf(vm->cfg, al + 8, "%s%svm.cfg", arg, al && (arg[al - 1] == '/' || arg[al - 1] == '\\') ? "" : "/");
    }
    size_t dl = 0;
    for (const char *s = vm->cfg; *s; s++)
        if (*s == '/' || (cfg_win_paths && (*s == '\\' || (s == vm->cfg + 1 && *s == ':')))) dl = (size_t)(s - vm->cfg) + 1;
    vm->folder = (char *)malloc(dl + 1);
    if (!vm->folder) return ds_fail("out of memory");
    memcpy(vm->folder, vm->cfg, dl);
    vm->folder[dl] = 0;
    /* vm.cfg's disks, read the way -config reads them */
    FILE *f = fopen(vm->cfg, "rb");
    if (!f) return ds_fail("snapshot: cannot open %s (give the VM's folder or its vm.cfg)", vm->cfg);
    char *buf = (char *)malloc(CFG_MAX_FILE + 2), err[400];
    size_t n = buf ? fread(buf, 1, CFG_MAX_FILE + 1, f) : 0;
    fclose(f);
    if (!buf) return ds_fail("out of memory");
    int cnt = 0;
    char **o = cfg_parse(vm->cfg, buf, n, &cnt, err, sizeof err);
    free(buf);
    if (!o) return ds_fail("snapshot: %s: %s", vm->cfg, err);
    int ok = 1;
    for (int i = 0; ok && i + 1 < cnt; i++) {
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
        if (ds_ends_ci(file, ".vbox")) {
            if (resume_probe) { vm->vbox = 1; continue; }
            ok = ds_fail("snapshot: the disk %s is a VirtualBox VM (.vbox); take its snapshots in VirtualBox, or import a copy of it", file);
        } else if (vm->ndisk >= DSNAP_MAX_DISKS) ok = ds_fail("snapshot: more than %d disks", DSNAP_MAX_DISKS);
        else if (!(vm->disk[vm->ndisk] = ds_dup(dl && !strncmp(file, vm->folder, dl) ? file + dl : file))) ok = 0;
        else vm->ndisk++;
    }
    for (int i = 0; i < cnt; i++) free(o[i]);
    free(o);
    if (!ok) return 0;
    for (int d = 0; d < vm->ndisk; d++) {   /* vm.cfg names them: they may be anywhere (AUD-03) */
        char *p = ds_path(vm, vm->disk[d]);
        if (!p) return 0;
        dsnap_trust_disk(p);
        free(p);
    }
    int got = dsnap_load(vm->folder, &vm->t, err, sizeof err);
    if (got < 0) return ds_fail("snapshot: %s", err);
    vm->have = got;
    return 1;
}
static int ds_vm_load(DsVm *vm, const char *arg)
{
    return ds_vm_read(vm, arg, 0);
}
/* AUD-03: every file the list names is in the VM folder, or a base image
 * vm.cfg names - before any of them is opened, locked, merged into or has
 * its attributes changed */
static int ds_vm_confine(const DsVm *vm)
{
    for (int i = 0; vm->have && i < vm->t.nimg; i++)
        if (!dsnap_image_allowed(vm->folder, &vm->t.img[i]) && dsnap_aside_of(&vm->t, vm->t.img[i].id) < 0)   /* a disk set aside: never opened but by its merge (ds_merge_aside()) */
            return ds_fail("snapshot: %s names %s, outside the VM's folder and not one of vm.cfg's disks;\n"
                           "  vslop does not open or change it (SECURITY.md AUD-03)", DSNAP_FILE, vm->t.img[i].path);
    if (!dsnap_path_inside(vm->folder, DSNAP_DIR))   /* new images and states go there (SEC-015) */
        return ds_fail("snapshot: the VM's folder %s is a link that leads out of the VM's folder; vslop does not write there", DSNAP_DIR);
    return 1;
}
static void ds_unlock(DsVm *vm);
static void ds_vm_free(DsVm *vm)
{
    ds_unlock(vm);
    for (int i = 0; i < vm->ndisk; i++) free(vm->disk[i]);
    if (vm->have) dsnap_free(&vm->t);
    free(vm->folder); free(vm->cfg);
}
static void ds_unlock(DsVm *vm)
{
    for (int i = 0; i < vm->nlock && !vm->live; i++) host_close(vm->lock[i]);   /* live: the VM's own */
    vm->nlock = 0;
}
/* Open the current state's images for writing and keep them open: the VM
 * must not run (now, or while this works). Live: the running VM's disks
 * are the lock; each current image must be one of them, written to its
 * file (not the in-memory overlay). */
static int ds_lock(DsVm *vm)
{
    ds_unlock(vm);
    int n = vm->have ? vm->t.ndisk : vm->ndisk;
    for (int d = 0; d < n; d++) {
        char *p = ds_path(vm, vm->have ? dsnap_image(&vm->t, vm->t.top[d])->path : vm->disk[d]);
        int ro = 0, ok = 1;
        if (!p) return 0;
        if (vm->live) {
            Disk *r = NULL;
            for (int k = 0; k < vm->live->nrun && !r; k++)
                if (vm->live->run[k]->path && dsnap_same_path(vm->live->run[k]->path, p)) r = vm->live->run[k];
            if (!r) ok = ds_fail("snapshot: the VM does not run on %s (started without -config, or the disk was changed since)", p);
            else if (r->ro || (r->vdi && (r->vdi->mem || r->vdi->ro)))
                ok = ds_fail("snapshot: the VM's writes to %s do not go to the file; a snapshot would not hold them", p);
            else if (vm->have && r->vdi && memcmp(r->vdi->uuid, dsnap_image(&vm->t, vm->t.top[d])->uuid, 16))
                ok = ds_fail("snapshot: %s is not the image %s lists", p, DSNAP_FILE);
            else if (vm->have && (r->vhd || r->vhdx)) {
                uint8_t u[16];
                if (!vxc_disk_uuid(r, u) || memcmp(u, dsnap_image(&vm->t, vm->t.top[d])->uuid, 16))
                    ok = ds_fail("snapshot: %s is not the image %s lists", p, DSNAP_FILE);
            }
            if (ok) { vm->run[d] = r; vm->lock[d] = r->h; vm->nlock = d + 1; }
            free(p);
            if (!ok) return 0;
            continue;
        }
        if (!host_open(&vm->lock[d], p, 1, &ro)) {
            if (ro == HOST_OPEN_BUSY) ok = ds_fail("snapshot: %s is in use: the VM is running (or another program has the disk open). Power it off first", p);
            else ok = ds_fail("snapshot: cannot open %s", p);
        } else {
            vm->nlock = d + 1;
            if (ro) ok = ds_fail("snapshot: %s cannot be written (a read-only file?); the VM could not use it either", p);
        }
        free(p);
        if (!ok) return 0;
    }
    return 1;
}
/* the lock handle of image id, if it is a current image */
static int ds_locked(const DsVm *vm, int id, HostFile *h)
{
    for (int d = 0; d < vm->nlock && d < vm->t.ndisk; d++)
        if (vm->t.top[d] == id) { *h = vm->lock[d]; return 1; }
    /* live: an image the running VM has open below its top - read
     * through its handle (a second open could be refused: Windows, flock) */
    const DsImage *im = vm->live ? dsnap_image(&vm->t, id) : NULL;
    for (int d = 0; im && d < DSNAP_MAX_DISKS; d++)
    {
        for (const Vdi *v = vm->run[d] ? vm->run[d]->vdi : NULL; v; v = v->parent)
            if (v->has_h && !v->mem && !v->raw == !im->raw && !memcmp(v->uuid, im->uuid, 16)) { *h = v->h; return 1; }
        if (vm->run[d] && !im->raw && vxc_disk_handle(vm->run[d], im->uuid, h)) return 1;
    }
    return 0;
}

static int ds_save(DsVm *vm)
{
    size_t n = 0;
    char *txt = dsnap_format(&vm->t, &n), *p = ds_path(vm, DSNAP_FILE), err[300];
    /* what is written must read back: never commit a list vslop would refuse */
    char *chk = txt ? ds_dup(txt) : NULL;
    DsTree back;
    int ok = 1;
    if (!txt || !p || !chk) ok = txt ? 0 : ds_fail("out of memory");
    else if (!dsnap_parse(chk, n, &back, err, sizeof err)) ok = ds_fail("snapshot: internal error, the new list does not check: %s", err);
    else dsnap_free(&back);
    free(chk);
    if (ok && !host_save_file(p, txt, (uint32_t)n))
        ok = ds_fail("snapshot: cannot write %s%s; nothing has changed", p, host_io_error() == HOST_IO_FULL ? " (the drive is full)" : "");
    free(txt); free(p);
    if (ok) vm->have = 1;
    return ok;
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
static int ds_set_pending(DsTree *t, const char *p)
{
    char *n = NULL;
    if (p && !(n = ds_dup(p))) return 0;
    free(t->pending);
    t->pending = n;
    return 1;
}

/* What a child records of image im: its UUID and modification UUID. */
static int ds_ids_of(const DsVm *vm, const DsImage *im, uint8_t uuid[16], uint8_t modify[16])
{
    if (im->raw) { memcpy(uuid, im->uuid, 16); memcpy(modify, im->uuid, 16); return 1; }
    HostFile h;
    int own = ds_locked(vm, im->id, &h), ro = 0, ok = 1;
    char *p = ds_path(vm, im->path), err[600];
    if (!p) return 0;
    if (!own && !host_open(&h, p, 0, &ro)) { ok = ds_fail("snapshot: cannot open %s%s", p, host_open_why(ro)); own = 1; }
    else if (vxc_kind_file(h) ? !vxc_ids(h, uuid, modify, NULL, err, sizeof err) : !vdi_ids(h, uuid, modify, NULL, err, sizeof err))
        ok = ds_fail("snapshot: %s: %s", p, err);
    else if (memcmp(uuid, im->uuid, 16)) ok = ds_fail("snapshot: %s is not the image %s lists (its UUID differs)", p, DSNAP_FILE);
    if (!own) host_close(h);
    free(p);
    return ok;
}

/* "Snapshots/{UUID}.vdi" (.vhd, .vhdx: kind DSNAP_KIND_*) for uuid */
static char *ds_new_name(const uint8_t uuid[16], int kind)
{
    char u[40], *p = (char *)malloc(64);
    if (!p) { ds_fail("out of memory"); return NULL; }
    dsnap_uuid_text(uuid, u);
    snprintf(p, 64, "%s/%s.%s", DSNAP_DIR, u, kind == DSNAP_KIND_VHD ? "vhd" : kind == DSNAP_KIND_VHDX ? "vhdx" : "vdi");
    return p;
}
/* The format of a new image on image par: a raw disk's are VDIs, a
 * snapshot image's children its own format, a base's by its bytes. 0 =
 * refused (ds_err). */
static int ds_kind_on(const DsVm *vm, const DsImage *par)
{
    if (par->raw) return DSNAP_KIND_VDI;
    int k = dsnap_own_kind(par);
    if (k) return k;
    HostFile h;
    int own = ds_locked(vm, par->id, &h), ro = 0;
    char *p = ds_path(vm, par->path);
    if (!p) return 0;
    if (!own && !host_open(&h, p, 0, &ro)) { ds_fail("snapshot: cannot open %s%s", p, host_open_why(ro)); free(p); return 0; }
    int x = vxc_kind_file(h);
    if (!own) host_close(h);
    free(p);
    return x == VXC_VHD ? DSNAP_KIND_VHD : x == VXC_VHDX ? DSNAP_KIND_VHDX : DSNAP_KIND_VDI;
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
        if (dsnap_own_kind(im) == DSNAP_KIND_VDI) ours = vdi_header(h, &hd, &why) && !why && hd.type == 4 && !memcmp(hd.uuid, im->uuid, 16);
        else ours = vxc_is_diff(h, im->uuid);   /* .vhd, .vhdx: a differencing image of that identity */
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
 * kept (disk_guard.h). 0: refused, ds_err says what is missing. */
static int ds_space(const char *path, uint64_t need, const char *what)
{
    char vol[300];
    uint64_t fr = host_free_space(path, vol, sizeof vol);
    if (fr == UINT64_MAX) return 1;
    if (fr < need || fr - need < g_disk_reserve)
        return ds_fail("snapshot: %s needs up to %llu MB on %s, which has %llu MB free; vslop keeps %llu MB free there\n"
                       "  (-disk-reserve). Free some space first", what, (unsigned long long)(need >> 20), vol,
                       (unsigned long long)(fr >> 20), (unsigned long long)(g_disk_reserve >> 20));
    return 1;
}

/* Progress of a merge or a combine (0.7): "\rMerging: 1.2 GB of 3.4 GB
 * (35%)" on stderr, in -compact's style, a line only when its text changes,
 * a new line at the end; nothing when there is nothing to read. The bytes
 * are the source images' data blocks read so far (VdiProg), so it ends at
 * 100%. The manager reads the text between the carriage returns for its
 * progress bar (manager_snap_win.h). */
typedef struct { VdiProg p; char last[96]; int shown; } DsProg;
static void ds_size_text(char *o, size_t n, uint64_t v, int gb)
{
    if (gb) snprintf(o, n, "%llu.%llu GB", (unsigned long long)(v >> 30), (unsigned long long)(((v & ((1ull << 30) - 1)) * 10) >> 30));
    else snprintf(o, n, "%llu MB", (unsigned long long)(v >> 20));
}
static void ds_prog_show(VdiProg *p)
{
    DsProg *g = (DsProg *)p;   /* p is its first member */
    if (!p->total) return;
    uint64_t done = p->done < p->total ? p->done : p->total;
    char a[32], b[32], t[96];
    int gb = p->total >= (1ull << 30);
    ds_size_text(a, sizeof a, done, gb);
    ds_size_text(b, sizeof b, p->total, gb);
    snprintf(t, sizeof t, "Merging: %s of %s (%d%%)", a, b, (int)(done * 100 / p->total));
    if (!strcmp(t, g->last)) return;
    memcpy(g->last, t, sizeof t);
    fprintf(stderr, "\r%s", t);
    fflush(stderr);
    g->shown = 1;
}
static void ds_prog_start(DsProg *g, uint64_t total)
{
    memset(g, 0, sizeof *g);
    g->p.total = total;
    g->p.show = ds_prog_show;
    ds_prog_show(&g->p);
}
static void ds_prog_end(DsProg *g)
{
    if (g->shown) { fputc('\n', stderr); fflush(stderr); }
    g->shown = 0;
}

/* A new differencing image on top of image `parent` for disk d, listed as
 * "drop" until the caller commits. Returns its id (0: refused). */
static int ds_add_overlay(DsVm *vm, int parent)
{
    DsTree *t = &vm->t;
    if (t->nimg >= DSNAP_MAX_IMAGES) return ds_fail("snapshot: more than %d images", DSNAP_MAX_IMAGES);
    DsImage *im = &t->img[t->nimg];
    memset(im, 0, sizeof *im);
    im->id = ds_next_img(t);
    im->parent = parent;
    im->drop = 1;
    int kind = ds_kind_on(vm, dsnap_image(t, parent));
    if (!kind) return 0;
    if (!vdi_uuid_new(im->uuid)) return ds_fail("snapshot: no random numbers from the host");
    if (!(im->path = ds_new_name(im->uuid, kind))) return 0;
    t->nimg++;
    return im->id;
}
/* Write the file of overlay id (listed by ds_add_overlay(), saved). */
static int ds_write_overlay(DsVm *vm, int id)
{
    DsImage *im = dsnap_image(&vm->t, id), *par = dsnap_image(&vm->t, im->parent);
    uint8_t pu[16], pm[16];
    if (!ds_ids_of(vm, par, pu, pm)) return 0;
    if (dsnap_own_kind(im) != DSNAP_KIND_VDI) {   /* a VHD or VHDX on its parent of that format */
        HostFile h;
        int own = ds_locked(vm, par->id, &h), ro = 0, ok = 1;
        char *pp = ds_path(vm, par->path), *dir = pp ? ds_path(vm, DSNAP_DIR) : NULL, *p = dir ? ds_path(vm, im->path) : NULL, err[600];
        if (!p) ok = 0, own = 1;
        else if (!own && !host_open(&h, pp, 0, &ro)) ok = ds_fail("snapshot: cannot open %s%s", pp, host_open_why(ro)), own = 1;
        else if (!dsnap_host->mkdir(dir)) ok = ds_fail("snapshot: cannot create the folder %s", dir);
        else if (!vxc_create_diff(p, h, pp, im->uuid, err, sizeof err)) ok = ds_fail("snapshot: %s", err);
        if (!own) host_close(h);
        free(pp); free(dir); free(p);
        return ok;
    }
    uint64_t size = par->size;
    if (!par->raw) {
        HostFile h;
        int own = ds_locked(vm, par->id, &h), ro = 0, ok = 1;
        char *p = ds_path(vm, par->path), err[300];
        if (!p) return 0;
        if (!own && !host_open(&h, p, 0, &ro)) { ok = ds_fail("snapshot: cannot open %s%s", p, host_open_why(ro)); own = 1; }
        else if (!vdi_ids(h, pu, pm, &size, err, sizeof err)) ok = ds_fail("snapshot: %s: %s", p, err);
        if (!own) host_close(h);
        free(p);
        if (!ok) return 0;
    }
    char *dir = ds_path(vm, DSNAP_DIR), *p = dir ? ds_path(vm, im->path) : NULL, err[400];
    int ok = p != NULL;
    if (ok && !dsnap_host->mkdir(dir)) ok = ds_fail("snapshot: cannot create the folder %s", dir);
    else if (ok && !vdi_create_diff(p, size, pu, pm, im->uuid, err, sizeof err)) ok = ds_fail("snapshot: %s", err);
    free(dir); free(p);
    return ok;
}

/* ------------------------------------------------------------ repair */
static int ds_finish(DsVm *vm);
static int ds_delete_run(DsVm *vm, DsSnap *s, int resume);
static int ds_merge_aside(DsVm *vm, int a, int resume);

/* disk a set aside: its chain, top first (*n; 0 = broken), and whether
 * vslop may open every image of it (AUD-03: inside the folder, or a base
 * the user named - vm.cfg, or detach-disk's PATH) */
static int ds_aside_chain(const DsTree *t, int a, int *ids)
{
    int n = 0;
    for (const DsImage *im = dsnap_image(t, t->aside_top[a]); im && n <= DSNAP_MAX_DEPTH; im = im->parent ? dsnap_image(t, im->parent) : NULL) {
        ids[n++] = im->id;
        if (!im->parent) return n;
    }
    return 0;
}
static int ds_aside_allowed(const DsVm *vm, int a)
{
    int ids[DSNAP_MAX_DEPTH + 2], n = ds_aside_chain(&vm->t, a, ids);
    for (int k = 0; k < n; k++) if (!dsnap_image_allowed(vm->folder, dsnap_image(&vm->t, ids[k]))) return 0;
    return n > 0;
}
static void ds_combine_drop_tmp(DsVm *vm);
static int ds_combine_switch(DsVm *vm);
static int ds_combine_commit(DsVm *vm);

/* Point every differencing image's header at the parent the list gives
 * (after a delete, C's children still name C until this). */
static int ds_relink_all(DsVm *vm)
{
    DsTree *t = &vm->t;
    for (int i = 0; i < t->nimg; i++) {
        DsImage *im = &t->img[i];
        if (im->drop || !im->parent || im->raw) continue;
        if (dsnap_aside_of(t, im->id) >= 0 && !ds_aside_allowed(vm, dsnap_aside_of(t, im->id))) continue;   /* not opened (ds_vm_confine()) */
        DsImage *par = dsnap_image(t, im->parent);
        uint8_t pu[16], pm[16];
        if (!ds_ids_of(vm, par, pu, pm)) return 0;
        HostFile h;
        int own = ds_locked(vm, im->id, &h), ro = 0, top = 0, ok = 1, fix = 0;
        for (int d = 0; d < t->ndisk; d++) top |= t->top[d] == im->id;
        char *p = ds_path(vm, im->path), err[600];
        VdiHdr hd;
        const char *why = NULL;
        if (!p) return 0;
        int vx = dsnap_own_kind(im) != DSNAP_KIND_VDI;   /* .vhd, .vhdx: disk_chain.h */
        HostFile hp;
        memset(&hp, 0, sizeof hp);   /* set by ds_locked() or host_open() before use; MSVC cannot tell (C4703) */
        char *pp = vx ? ds_path(vm, par->path) : NULL;
        int ownp = vx && ds_locked(vm, par->id, &hp), openp = 0;
        if (vx && (!pp || (!ownp && !(openp = host_open(&hp, pp, 0, &ro))))) {
            if (pp) ds_fail("snapshot: cannot open %s%s", pp, host_open_why(ro));
            free(pp); free(p);
            return 0;
        }
        int opened = !own && host_open(&h, p, 0, &ro);   /* h is ours to close */
        if (!own && !opened) ok = ds_fail("snapshot: cannot open %s%s", p, host_open_why(ro));
        else if (vx) { if (!vxc_relink(h, p, hp, pp, 1, &fix, err, sizeof err)) ok = ds_fail("snapshot: %s: %s", p, err); }
        else if (!vdi_header(h, &hd, &why) || why) ok = ds_fail("snapshot: %s: %s", p, why ? why : "not a VDI image");
        else fix = memcmp(hd.link, pu, 16) || memcmp(hd.pmodify, pm, 16);
        if (ok && fix && !own) {
            host_close(h);
            dsnap_host->set_readonly(p, 0);
            opened = host_open(&h, p, 1, &ro);
            if (!opened || ro) ok = ds_fail("snapshot: cannot open %s for writing%s", p, host_open_why(ro));
        }
        int ch = 0;
        if (ok && fix && (vx ? !vxc_relink(h, p, hp, pp, 0, &ch, err, sizeof err) : !vdi_relink(h, pu, pm, err, sizeof err)))
            ok = ds_fail("snapshot: %s: %s", p, err);
        if (ok && fix) SAY("%s now builds on %s\n", im->path, par->path);
        if (opened) host_close(h);
        if (openp) host_close(hp);
        free(pp);
        if (ok && fix && !own && !top) dsnap_host->set_readonly(p, 1);
        free(p);
        if (!ok) return 0;
    }
    return 1;
}
/* A new state file's name: Snapshots/{UUID}.state (rel, as listed) and
 * its path (abs). */
static int ds_state_new(DsVm *vm, char **rel, char **abs)
{
    uint8_t u[16];
    char us[40];
    if (!vdi_uuid_new(u)) return ds_fail("snapshot: no random numbers from the host");
    dsnap_uuid_text(u, us);
    *rel = (char *)malloc(64);
    if (!*rel) return ds_fail("out of memory");
    snprintf(*rel, 64, "%s/%s.state", DSNAP_DIR, us);
    if (!(*abs = ds_path(vm, *rel))) { free(*rel); *rel = NULL; return 0; }
    return 1;
}
/* State files in the Snapshots folder that no snapshot names (a take
 * interrupted before its commit, a deleted snapshot's) are deleted: only
 * vslop's own names (dsnap_state_ok()) holding a vslop snapshot. */
typedef struct { DsVm *vm; int n; char name[DSNAP_MAX_SNAPS + 8][48]; } DsStateScan;
static int ds_state_seen(void *ctx, const char *name)
{
    DsStateScan *sc = (DsStateScan *)ctx;
    char rel[80];
    if (strlen(name) >= sizeof sc->name[0]) return 1;
    snprintf(rel, sizeof rel, "%s/%s", DSNAP_DIR, name);
    if (!dsnap_state_ok(sc->vm->folder, rel)) return 1;
    for (int i = 0; sc->vm->have && i < sc->vm->t.nsnap; i++)
        if (sc->vm->t.snap[i].state && dsnap_same_path(sc->vm->t.snap[i].state, rel)) return 1;
    if (sc->n < (int)(sizeof sc->name / sizeof sc->name[0])) snprintf(sc->name[sc->n++], sizeof sc->name[0], "%s", name);
    return 1;
}
static void ds_drop_states(DsVm *vm)
{
    DsStateScan *sc = (DsStateScan *)calloc(1, sizeof *sc);
    char *dir = sc ? ds_path(vm, DSNAP_DIR) : NULL;
    if (!dir) { free(sc); return; }
    sc->vm = vm;
    host_list_dir(dir, ds_state_seen, sc);
    for (int i = 0; i < sc->n; i++) {
        char rel[80];
        snprintf(rel, sizeof rel, "%s/%s", DSNAP_DIR, sc->name[i]);
        char *p = ds_path(vm, rel);
        HostFile h;
        int ro = 0, ours = 0;
        uint8_t m[4];
        if (p && host_open(&h, p, 0, &ro)) {
            ours = host_pread(h, 0, m, 4) && !memcmp(m, "VSNP", 4);
            host_close(h);
        }
        if (ours && !dsnap_host->remove(p)) SAY("note: could not delete %s (no snapshot uses it; delete it by hand)\n", p);
        free(p);
    }
    free(dir);
    free(sc);
}

/* Delete the "drop" images, clear pending, save (or remove the list when no
 * snapshot is left). */
static int ds_finish(DsVm *vm)
{
    DsTree *t = &vm->t;
    if (!ds_relink_all(vm)) return 0;
    for (int i = 0; i < t->nimg; ) {
        if (t->img[i].drop && ds_delete_file(vm, &t->img[i])) { ds_drop_image(t, t->img[i].id); continue; }
        if (t->img[i].drop) { i++; continue; }   /* kept listed: the next repair tries again */
        i++;
    }
    int left = 0;
    for (int i = 0; i < t->nimg; i++) left |= t->img[i].drop;
    if (!ds_set_pending(t, left ? "cleanup" : NULL)) return 0;
    ds_drop_states(vm);
    for (int d = 0; d < t->ndisk; d++) {   /* the current images are never read-only */
        char *p = ds_path(vm, dsnap_image(t, t->top[d])->path);
        if (!p) return 0;
        dsnap_host->set_readonly(p, 0);
        free(p);
    }
    if (!t->nsnap && !left && !t->naside) {   /* no snapshot left: the disks vm.cfg names are the VM's again */
        char *p = ds_path(vm, DSNAP_FILE);
        if (!p) return 0;
        if (!dsnap_host->remove(p)) { ds_fail("snapshot: cannot delete %s", p); free(p); return 0; }
        free(p);
        dsnap_free(t);
        vm->have = 0;
        return 1;
    }
    return ds_save(vm);
}
/* What a "pending" value says was cut off. Each form is matched whole -
 * "delete N" and "merge-disk ID" with nothing after the number, "combine 1"
 * and "combine 2" exactly - so no state is read as another; anything else
 * (take, restore, cleanup, a damaged value) only finishes the cleanup. */
enum { DS_PEND_OTHER, DS_PEND_DELETE, DS_PEND_MERGE_DISK, DS_PEND_COMBINE1, DS_PEND_COMBINE2 };
static int ds_pending_kind(const char *p, int *id)
{
    static const struct { const char *pre; int kind; } num[] = { { "delete ", DS_PEND_DELETE }, { "merge-disk ", DS_PEND_MERGE_DISK } };
    if (!strcmp(p, "combine 1")) return DS_PEND_COMBINE1;
    if (!strcmp(p, "combine 2")) return DS_PEND_COMBINE2;
    for (size_t k = 0; k < sizeof num / sizeof num[0]; k++) {
        size_t n = strlen(num[k].pre);
        if (strncmp(p, num[k].pre, n)) continue;
        const char *q = p + n;
        if (*q < '1' || *q > '9' || strspn(q, "0123456789") != strlen(q) || strlen(q) > 6) return DS_PEND_OTHER;
        *id = atoi(q);
        return num[k].kind;
    }
    return DS_PEND_OTHER;
}
static int ds_repair(DsVm *vm, int say)
{
    if (!vm->have || !vm->t.pending) { if (say) printf("nothing to repair\n"); return 1; }
    SAY("finishing an interrupted operation (%s)\n", vm->t.pending);
    int id = 0;
    switch (ds_pending_kind(vm->t.pending, &id)) {
    case DS_PEND_DELETE:
        if (dsnap_snap(&vm->t, id)) return ds_delete_run(vm, dsnap_snap(&vm->t, id), 1);
        break;   /* committed already (step 3): cleanup */
    case DS_PEND_MERGE_DISK:
        for (int a = 0; a < vm->t.naside; a++) {
            int ids[DSNAP_MAX_DEPTH + 2], n = ds_aside_chain(&vm->t, a, ids);
            if (n && ids[n - 1] == id) return ds_merge_aside(vm, a, 1);
        }
        break;   /* the disk left the list already: cleanup */
    case DS_PEND_COMBINE1:   /* before the switch: undone */
        ds_combine_drop_tmp(vm);
        break;
    case DS_PEND_COMBINE2:   /* switching: finished */
        return ds_combine_switch(vm) && ds_combine_commit(vm);
    default:   /* take, restore, cleanup, or one an older vslop does not know: the files the list drops */
        break;
    }
    return ds_finish(vm);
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
static int ds_disks_match(const DsVm *vm)
{
    int ok = vm->t.ndisk == vm->ndisk;
    for (int d = 0; ok && d < vm->ndisk; d++) ok = dsnap_same_path(vm->disk[d], vm->t.disk[d]);
    if (ok) return 1;
    fprintf(stderr, "vslop: snapshot: vm.cfg's disks are not the ones the snapshots hold:\n  vm.cfg:");
    for (int d = 0; d < vm->ndisk; d++) fprintf(stderr, " %s", vm->disk[d]);
    fprintf(stderr, "\n  %s:", DSNAP_FILE);
    for (int d = 0; d < vm->t.ndisk; d++) { fputc(' ', stderr); ds_put(stderr, vm->t.disk[d], strlen(vm->t.disk[d])); }   /* filtered */
    for (int a = 0; a < vm->t.naside; a++) {   /* from the list: filtered (SEC-010) */
        fputs(a ? " " : "\n  set aside (not in use): ", stderr);
        ds_put(stderr, vm->t.aside[a], strlen(vm->t.aside[a]));
    }
    return ds_fail("\n  Put the disks back in vm.cfg; or, for a disk taken out of it, vslop -snapshot VM detach-disk DISK\n"
                   "  merge (its snapshots merged into it) or keep (its snapshots set aside); or delete every snapshot");
}
/* ds_take(), ds_restore(): -1 = failed after the commit (live only) */
static int ds_state_new(DsVm *vm, char **rel, char **abs);
static int ds_take(DsVm *vm, const char *name, const char *note)
{
    char err[400];
    const DsLiveOps *lv = vm->live;
    if (!ds_name_ok(name, err, sizeof err)) return ds_fail("snapshot: %s", err);
    if (note && strlen(note) > DSNAP_NOTE_MAX) return ds_fail("snapshot: the note is longer than %d bytes", DSNAP_NOTE_MAX);
    for (const char *p = note; p && *p; p++)
        if ((unsigned char)*p < 0x20 && *p != '\n' && *p != '\t') return ds_fail("snapshot: the note has a control character");
    if (!vm->ndisk) return ds_fail("snapshot: the VM has no disk that it writes (CDs and read-only disks are not in snapshots)");
    if (vm->have) {
        if (!ds_disks_match(vm)) return 0;
        if (dsnap_find(&vm->t, name)) return ds_fail("snapshot: there is a snapshot named \"%s\" already", name);
        if (vm->t.nsnap >= DSNAP_MAX_SNAPS) return ds_fail("snapshot: the VM has %d snapshots, the most it can have; delete one first", vm->t.nsnap);
        for (int d = 0; d < vm->t.ndisk; d++)
            if (ds_depth(&vm->t, vm->t.top[d]) >= DSNAP_MAX_DEPTH - 1)
                return ds_fail("snapshot: disk %s has %d snapshots in a row, the most a chain can have; delete one of them first",
                               vm->t.disk[d], DSNAP_MAX_DEPTH - 1);
    }
    if (lv && vm->have && vm->t.pending)
        return ds_fail("snapshot: an earlier snapshot operation was interrupted (%s); power the VM off and run\n"
                       "  vslop -snapshot VM repair first", vm->t.pending);
    /* each current image must open as the VM opens it (not as a read-only
     * image of VirtualBox's own snapshots), before anything is changed;
     * live: ds_lock() checks the running disks instead */
    for (int d = 0; d < vm->ndisk && !lv; d++) {
        char *p = ds_path(vm, vm->have ? dsnap_image(&vm->t, vm->t.top[d])->path : vm->disk[d]);
        if (!p) return 0;
        Disk dk;
        memset(&dk, 0, sizeof dk);
        dk.ssz = 512;
        int ok = !(vdi_open(&dk, p, 1) && (dk.vdi->mem || dk.ro)) ||
                 ds_fail("snapshot: %s is opened read-only when the VM runs (see above); a snapshot of it would not hold the VM's writes", p);
        vdi_release_all();
        free(p);
        if (!ok) return 0;
    }
    if (!ds_lock(vm)) return 0;
    DsTree *t = &vm->t;
    if (!vm->have) {   /* the first snapshot: the list starts with vm.cfg's disks as they are */
        memset(t, 0, sizeof *t);
        t->img = (DsImage *)calloc(DSNAP_MAX_IMAGES, sizeof *t->img);
        t->snap = (DsSnap *)calloc(DSNAP_MAX_SNAPS, sizeof *t->snap);
        if (!t->img || !t->snap) return ds_fail("out of memory");
        t->ndisk = t->ntop = vm->ndisk;
        for (int d = 0; d < vm->ndisk; d++) {
            DsImage *im = &t->img[t->nimg++];
            im->id = d + 1;
            t->top[d] = im->id;
            if (!(t->disk[d] = ds_dup(vm->disk[d])) || !(im->path = ds_dup(vm->disk[d]))) return 0;
            VdiHdr hd;
            const char *why;
            if (vxc_kind_file(vm->lock[d])) {   /* a VHD or VHDX: its snapshot images are of its format */
                uint8_t link[16];
                char e[400];
                if (!vxc_ids(vm->lock[d], im->uuid, link, NULL, e, sizeof e)) return ds_fail("snapshot: %s: %s", im->path, e);
                int z = 1;
                for (int k = 0; k < 16; k++) z &= !im->uuid[k] && !link[k];
                if (z) return ds_fail("snapshot: %s has no unique id; vslop cannot tell it from another image", im->path);
            } else if (vdi_header(vm->lock[d], &hd, &why)) {
                if (why) return ds_fail("snapshot: %s: %s", im->path, why);
                memcpy(im->uuid, hd.uuid, 16);
                int z = 1;
                for (int k = 0; k < 16; k++) z &= !hd.uuid[k];
                if (z) return ds_fail("snapshot: %s is a VDI image without a UUID (a very old format); convert it first", im->path);
            } else {
                im->raw = 1;
                if (!vdi_uuid_new(im->uuid)) return ds_fail("snapshot: no random numbers from the host");
            }
        }
    }
    /* A raw top is frozen now - its size, modification time and content
     * hash (format 2), what the start check compares against. Before
     * anything is changed: a file that cannot be read refuses the take at
     * once, with nothing written. */
    for (int d = 0; d < t->ndisk; d++) {
        DsImage *top = dsnap_image(t, t->top[d]);
        if (!top->raw) continue;
        char *p = ds_path(vm, top->path);
        if (!p) return 0;
        top->size = host_size(vm->lock[d]);
        top->mtime = 0;
        if (dsnap_host->stamp) dsnap_host->stamp(p, &top->mtime);
        int hashed = dsnap_hash_file(vm->lock[d], top->size, top->hash);
        free(p);
        if (!hashed)
            return ds_fail("snapshot: %s cannot be read to record its content; the snapshot would not survive a copy of the VM folder. Nothing has changed", top->path);
        top->have_hash = 1;
    }
    /* 1: the new images, listed as "drop", then written */
    int newid[DSNAP_MAX_DISKS];
    for (int d = 0; d < t->ndisk; d++)
        if (!(newid[d] = ds_add_overlay(vm, t->top[d]))) return 0;
    if (!ds_set_pending(t, "take") || !ds_save(vm)) return 0;
    for (int d = 0; d < t->ndisk; d++)
        if (!ds_write_overlay(vm, newid[d])) return 0;
    /* live: the machine's state, after the disks' new images and before
     * the commit; refused, dsnap_live() undoes the take (ds_finish(): the
     * "drop" images and a state file no snapshot names are deleted) */
    char *srel = NULL, *sabs = NULL;
    if (lv) {
        DsStateLink link;
        memset(&link, 0, sizeof link);
        link.snap = ds_next_snap(t);
        int ok = ds_state_new(vm, &srel, &sabs);
        if (ok) memcpy(link.file, srel + sizeof DSNAP_DIR, 38);   /* "{UUID}" */
        if (ok && !lv->save(lv->ctx, sabs, &link, err, sizeof err)) ok = ds_fail("snapshot: %s", err);
        free(sabs);
        if (!ok) { free(srel); return 0; }
    }
    /* 2: commit */
    DsSnap *s = &t->snap[t->nsnap++];
    memset(s, 0, sizeof *s);
    s->id = ds_next_snap(t);
    s->parent = t->current;
    char now[64];
    ds_now(now, sizeof now);
    s->state = srel;
    if (!(s->name = ds_dup(name)) || !(s->time = ds_dup(now)) || (note && *note && !(s->note = ds_dup(note)))) return 0;
    int frozen[DSNAP_MAX_DISKS];
    for (int d = 0; d < t->ndisk; d++) {
        frozen[d] = s->img[d] = t->top[d];
        t->top[d] = newid[d];
        dsnap_image(t, newid[d])->drop = 0;
    }
    t->current = s->id;
    if (!ds_set_pending(t, NULL) || !ds_save(vm)) return 0;
    /* live: the running disks write to their new images from now on */
    for (int d = 0; lv && d < t->ndisk; d++) {
        DsImage *fr = dsnap_image(t, frozen[d]);
        char *p = ds_path(vm, dsnap_image(t, newid[d])->path);
        int ok = p && (vm->run[d]->vhd || vm->run[d]->vhdx ? vxc_push(vm->run[d], p, err, sizeof err)
                                                            : vdi_push(vm->run[d], p, fr->raw ? fr->uuid : NULL, err, sizeof err));
        free(p);
        if (!ok) return ds_fail("snapshot: the snapshot is taken, but the VM's disk %s could not switch to its new image: %s", t->disk[d], err), -1;
    }
    /* 3: the frozen images read-only on the host too */
    ds_unlock(vm);
    for (int d = 0; d < t->ndisk; d++) {
        char *p = ds_path(vm, dsnap_image(t, frozen[d])->path);
        if (!p) return 0;
        if (!dsnap_host->set_readonly(p, 1)) SAY("note: could not make %s read-only (vslop keeps it unchanged all the same)\n", p);
        free(p);
    }
    if (!lv) printf("took snapshot \"%s\" (#%d) of %d disk%s\n", name, s->id, t->ndisk, t->ndisk > 1 ? "s" : "");
    return 1;
}

/* ------------------------------------------------------------ restore */
static int ds_links_guard(DsVm *vm, const DsSnap *s, int restore);
static int ds_restore(DsVm *vm, const char *name)
{
    if (!vm->have) return ds_fail("snapshot: the VM has no snapshots");
    DsTree *t = &vm->t;
    DsSnap *s = dsnap_find(t, name);
    if (!s) return ds_fail("snapshot: no snapshot named \"%s\" (vslop -snapshot VM list shows them)", name);
    if (!ds_links_guard(vm, s, 1)) return 0;
    const DsLiveOps *lv = vm->live;
    char err[400];
    if (lv) {   /* the state file read and checked whole before anything changes */
        if (t->pending)
            return ds_fail("snapshot: an earlier snapshot operation was interrupted (%s); power the VM off and run\n"
                           "  vslop -snapshot VM repair first", t->pending);
        if (!s->state)
            return ds_fail("snapshot: \"%s\" was taken with the VM powered off and holds no running state; power the VM\n"
                           "  off to restore it", name);
        char *sp = dsnap_state_ok(vm->folder, s->state) ? ds_path(vm, s->state) : NULL;
        if (!sp) return ds_fail("snapshot: \"%s\" names its state file as %s, not one of vslop's own in the VM's folder", name, s->state);
        DsStateLink link;
        memset(&link, 0, sizeof link);
        link.snap = s->id;
        memcpy(link.file, s->state + sizeof DSNAP_DIR, 38);   /* dsnap_state_ok(): "Snapshots/{UUID}.state" */
        int ok = lv->check(lv->ctx, sp, &link, err, sizeof err);
        free(sp);
        if (!ok) return ds_fail("snapshot: \"%s\": %s", name, err);
    }
    if (!ds_lock(vm)) return 0;
    int sid = s->id, newid[DSNAP_MAX_DISKS], old[DSNAP_MAX_DISKS];
    for (int d = 0; d < t->ndisk; d++)
        if (!(newid[d] = ds_add_overlay(vm, dsnap_snap(t, sid)->img[d]))) return 0;
    if (!ds_set_pending(t, "restore") || !ds_save(vm)) return 0;
    for (int d = 0; d < t->ndisk; d++)
        if (!ds_write_overlay(vm, newid[d])) return 0;
    for (int d = 0; d < t->ndisk; d++) {
        old[d] = t->top[d];
        t->top[d] = newid[d];
        dsnap_image(t, newid[d])->drop = 0;
        dsnap_image(t, old[d])->drop = 1;
    }
    t->current = sid;
    if (!ds_set_pending(t, "cleanup") || !ds_save(vm)) return 0;
    if (lv) {   /* the running disks onto the new images, then the machine's state */
        for (int d = 0; d < t->ndisk; d++) {
            char *paths[DSNAP_MAX_DEPTH + 1];
            const DsImage *ims[DSNAP_MAX_DEPTH + 1];
            int n = 0, ok = 1;
            for (const DsImage *im = dsnap_image(t, newid[d]); ok && im && n <= DSNAP_MAX_DEPTH; im = dsnap_image(t, im->parent)) {
                ims[n] = im;
                ok = (paths[n++] = ds_path(vm, im->path)) != NULL;
            }
            if (vm->run[d]->vhd || vm->run[d]->vhdx) ok = ok && vxc_switch(vm->run[d], paths[0], err, sizeof err);   /* its parents from the file */
            else ok = ok && vdi_switch(vm->run[d], (const char *const *)paths, ims, n, err, sizeof err);
            while (n) free(paths[--n]);
            if (!ok) return ds_fail("snapshot: the VM's disk %s could not switch to the snapshot's images: %s", t->disk[d], err), -1;
            vm->lock[d] = vm->run[d]->h;   /* the old top is closed */
        }
        if (!lv->apply(lv->ctx, err, sizeof err)) {
            /* The disks are the snapshot's and snapshots.cfg says so: only the
             * old images' removal ("cleanup") is left, which does not depend on
             * the machine's state. Finished here, so the next start is clean;
             * the snapshot itself is untouched. */
            ds_unlock(vm);
            char cerr[300] = "";
            if (!ds_finish(vm)) snprintf(cerr, sizeof cerr, " (cleaning up after it: %.200s; the next snapshot operation tries again)", ds_err);
            return ds_fail("snapshot: the disks are restored, but the machine's state was not: %s%s", err, cerr), -1;
        }
    }
    ds_unlock(vm);
    if (!ds_finish(vm)) {
        if (!lv) return 0;
        SAY("note: restored; cleaning up after it: %s (the next snapshot operation tries again)\n", ds_err);
    }
    if (!lv) printf("restored snapshot \"%s\": the disks are as they were when it was taken\n", name);
    return 1;
}

/* ------------------------------------------------------------ linked clones */
/* disk_snap.h (here, not in disk_snap.c: the readers of snapshots.cfg link no file writer) */
int dsnap_link_add(const char *folder, int snap, const char *name, char *err, size_t errn)
{
    static DsLink L[DSNAP_LINKS_MAX];
    if (!dsnap_link_name_ok(name, strlen(name))) { snprintf(err, errn, "\"%s\" is not a folder name", name); return 0; }
    int n = dsnap_links(folder, L, DSNAP_LINKS_MAX, 0, err, errn);   /* the live ones: stale records go */
    if (n < 0) return 0;
    if (n >= DSNAP_LINKS_MAX) { snprintf(err, errn, "%s: more than %d linked clones", DSNAP_LINKS, DSNAP_LINKS_MAX); return 0; }
    L[n].snap = snap;
    snprintf(L[n].name, sizeof L[n].name, "%s", name);
    n++;
    size_t cap = 200 + (size_t)n * (sizeof L[0].name + 24), o = 0;
    char *b = (char *)malloc(cap);
    if (!b) { snprintf(err, errn, "out of memory"); return 0; }
    o += (size_t)snprintf(b + o, cap - o, "# vslop: the linked clones of this VM (vslop clone --linked); their snapshots are kept\nformat = %d\n", DSNAP_LINKS_FORMAT);
    for (int i = 0; i < n; i++) o += (size_t)snprintf(b + o, cap - o, "clone = %d,%s\n", L[i].snap, L[i].name);
    char *p = dsnap_resolve(folder, DSNAP_LINKS);
    int ok = p && o < cap && host_save_file(p, b, o);
    if (!ok) snprintf(err, errn, "cannot write %s in %s", DSNAP_LINKS, folder);
    free(p); free(b);
    return ok;
}

/* 1 = s may be deleted (restore 0) or restored (restore 1): no live
 * linked clone (dsnap_links()) is built on it, or, for a delete, on an
 * image it would change or drop (its own, or an ancestor of the clone's) */
static int ds_links_guard(DsVm *vm, const DsSnap *s, int restore)
{
    static DsLink L[DSNAP_LINKS_MAX];
    char err[300];
    int n = dsnap_links(vm->folder, L, DSNAP_LINKS_MAX, 0, err, sizeof err);
    if (n < 0) return ds_fail("snapshot: %s; while it cannot be read, vslop changes no snapshot a linked clone may need", err);
    const DsTree *t = &vm->t;
    for (int k = 0; k < n; k++) {
        const DsSnap *S = dsnap_snap(t, L[k].snap);
        if (!S) continue;
        int hit = S == s;
        for (int d = 0; d < t->ndisk && !hit && !restore; d++) {
            int hops = 0;
            for (const DsImage *a = dsnap_image(t, S->img[d]); a && !hit && hops++ <= DSNAP_MAX_DEPTH; a = dsnap_image(t, a->parent))
                hit = a->id == s->img[d];
        }
        if (hit) {
            ds_fail("snapshot: the linked clone \"%s\" is built on snapshot \"%s\"%s; %s \"%s\" is refused while it exists.\n"
                    "  Delete that VM first (or clone it again as a full copy)", L[k].name, S->name, S == s ? "" : " (whose disks build on this one)",
                    restore ? "restoring" : "deleting", s->name);
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------ delete */
static int ds_delete_run(DsVm *vm, DsSnap *s, int resume)
{
    DsTree *t = &vm->t;
    if (!resume && s->linked)
        return ds_fail("snapshot: \"%s\" is this linked clone's base: its images belong to the VM it was cloned from and are\n"
                       "  never changed; it cannot be deleted (vslop clone makes a full copy without it)", s->name);
    if (!resume && !ds_links_guard(vm, s, 0)) return 0;
    int sid = s->id, child[DSNAP_MAX_DISKS], img[DSNAP_MAX_DISKS], nch = -1;
    char pend[32];
    for (int d = 0; d < t->ndisk; d++) {
        img[d] = s->img[d];
        child[d] = 0;
        int n = ds_children(t, img[d], &child[d]);
        if (n > 1) {
            int later = 0;
            for (int i = 0; i < t->nsnap; i++) later += t->snap[i].parent == sid;
            return ds_fail("snapshot: \"%s\" has %d states built on it (%d later snapshot%s%s); vslop can delete a snapshot with one at most.\n"
                           "  Delete the snapshots of all but one of those branches first", s->name, n, later, later == 1 ? "" : "s",
                           t->current == sid ? " and the current state" : "");
        }
        if (nch >= 0 && (n > 0) != nch) return ds_fail("snapshot: the disks' images of \"%s\" do not agree; run repair", s->name);
        nch = n > 0;
    }
    if (!ds_lock(vm)) return 0;
    if (nch) {
        /* room first: each merge may grow its parent; and what the merges read */
        uint64_t total = 0;
        for (int d = 0; d < t->ndisk; d++) {
            DsImage *I = dsnap_image(t, img[d]), *C = dsnap_image(t, child[d]);
            HostFile hc = 0, hi = 0;   /* set before every use; MSVC C4703 cannot see it */
            int ownc = ds_locked(vm, C->id, &hc), ro = 0, ok = 1, openi = 0;
            char *pc = ds_path(vm, C->path), *pi = pc ? ds_path(vm, I->path) : NULL, err[600];
            uint64_t need = 0, data = 0;
            if (!pi) ok = 0, ownc = 1;
            else if (!ownc && !host_open(&hc, pc, 0, &ro)) ok = ds_fail("snapshot: cannot open %s%s", pc, host_open_why(ro)), ownc = 1;
            else if (!(openi = host_open(&hi, pi, 0, &ro))) ok = ds_fail("snapshot: cannot open %s%s", pi, host_open_why(ro));
            else if (dsnap_own_kind(C) != DSNAP_KIND_VDI ? !vxc_merge_need(hc, hi, &need, err, sizeof err)
                                                         : !vdi_merge_need(hc, hi, I->raw, &need, err, sizeof err))
                ok = ds_fail("snapshot: %s into %s: %s", pc, pi, err);
            else if (dsnap_own_kind(C) == DSNAP_KIND_VDI && !vdi_data_bytes(hc, &data, err, sizeof err)) ok = ds_fail("snapshot: %s: %s", pc, err);
            total += data;   /* a VHD or VHDX merge counts nothing: no progress line of its own */
            if (openi) host_close(hi);
            if (!ownc) host_close(hc);
            if (ok) ok = ds_space(pi, need, "merging the snapshot's changes");
            free(pc); free(pi);
            if (!ok) return 0;
        }
        /* 1 */
        snprintf(pend, sizeof pend, "delete %d", sid);
        if (!ds_set_pending(t, pend)) return 0;
        for (int d = 0; d < t->ndisk; d++) {   /* a raw I is about to change: its time and hash are not checked while pending */
            DsImage *I = dsnap_image(t, img[d]);
            I->mtime = 0;
            I->have_hash = 0;
        }
        if (!ds_save(vm)) return 0;
        /* 2: merge each C into its I */
        DsProg pg;
        ds_prog_start(&pg, total);
        for (int d = 0; d < t->ndisk; d++) {
            DsImage *I = dsnap_image(t, img[d]), *C = dsnap_image(t, child[d]);
            HostFile hc = 0, hi = 0;   /* set before every use; MSVC C4703 cannot see it */
            int ownc = ds_locked(vm, C->id, &hc), ro = 0, ok = 1, openi = 0;
            char *pc = ds_path(vm, C->path), *pi = pc ? ds_path(vm, I->path) : NULL, err[600];
            if (!pi) ok = 0, ownc = 1;
            else if (!ownc && !host_open(&hc, pc, 0, &ro)) ok = ds_fail("snapshot: cannot open %s%s", pc, host_open_why(ro)), ownc = 1;
            if (ok) {
                dsnap_host->set_readonly(pi, 0);
                openi = host_open(&hi, pi, 1, &ro);
                if (!openi || ro) ok = ds_fail("snapshot: cannot open %s for writing%s", pi, host_open_why(ro));
            }
            if (ok && (dsnap_own_kind(C) != DSNAP_KIND_VDI ? !vxc_merge(hc, hi, pi, err, sizeof err) : !vdi_merge(hc, hi, I->raw, &pg.p, err, sizeof err)))
                ok = ds_fail("snapshot: merging %s into %s: %s\n  Nothing is lost: the VM still starts as before; repair tries again", pc, pi, err);
            if (ok && I->raw) {   /* the merge changed it: refresh its identity (format 2) before the commit */
                I->size = host_size(hi);
                if (!dsnap_hash_file(hi, I->size, I->hash))
                    ok = ds_fail("snapshot: %s cannot be read after merging into it; nothing is lost - the VM still starts as before, and repair finishes it", pi);
                else I->have_hash = 1;
            }
            if (openi) host_close(hi);
            if (!ownc) host_close(hc);
            if (ok && I->raw && dsnap_host->stamp) dsnap_host->stamp(pi, &I->mtime);
            free(pc); free(pi);
            if (!ok) { ds_prog_end(&pg); return 0; }
        }
        ds_prog_end(&pg);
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
            if (!I->parent) return ds_fail("snapshot: \"%s\" holds the base disk %s and nothing builds on it; run repair", s->name, I->path);
            I->drop = 1;
        }
    }
    for (int k = 0; k < t->nsnap; k++) if (t->snap[k].parent == sid) t->snap[k].parent = s->parent;
    if (t->current == sid) t->current = s->parent;
    char *gone = ds_dup(s->name);
    if (!gone) return 0;
    free(s->name); free(s->time); free(s->note); free(s->state);
    *s = t->snap[--t->nsnap];
    /* a deleted root with a branch left: the list must still check */
    if (!ds_set_pending(t, "cleanup") || !ds_save(vm)) { free(gone); return 0; }
    /* 4, 5 */
    for (int d = 0; d < t->ndisk; d++) {   /* frozen images stay read-only; a new current one is writable */
        DsImage *I = dsnap_image(t, img[d]);
        if (!I || I->drop) continue;
        int top = 0;
        for (int e = 0; e < t->ndisk; e++) top |= t->top[e] == I->id;
        char *p = ds_path(vm, I->path);
        if (!p) { free(gone); return 0; }
        if (!top) dsnap_host->set_readonly(p, 1);
        free(p);
    }
    ds_unlock(vm);
    if (!ds_finish(vm)) { free(gone); return 0; }
    printf("%s snapshot \"", resume ? "finished deleting" : "deleted");
    ds_say(gone);   /* from snapshots.cfg: through the terminal filter (AUD-18) */
    printf("\"%s\n", nch ? " (its changes merged into the next state)" : "");
    free(gone);
    return 1;
}

/* ------------------------------------------------------------ detach-disk (0.7) */
/* The disk the user named: its number in the list's order (as list -files
 * shows them), or its path as vm.cfg names it (relative to the VM's
 * folder). *aside: one set aside already. -1 = no such disk. A path is
 * one the user named: trusted (AUD-03), so a base outside the folder that
 * vm.cfg no longer names can still be merged into. */
static int ds_disk_named(const DsVm *vm, const char *arg, int *aside)
{
    const DsTree *t = &vm->t;
    *aside = 0;
    if (*arg >= '1' && *arg <= '9' && strspn(arg, "0123456789") == strlen(arg) && strlen(arg) < 3) {
        int n = atoi(arg);
        return n <= t->ndisk ? n - 1 : -1;
    }
    char *p = dsnap_resolve(vm->folder, arg);
    int r = -1;
    for (int d = 0; p && d < t->ndisk && r < 0; d++) {
        char *q = dsnap_resolve(vm->folder, t->disk[d]);
        if (q && dsnap_same_path(p, q)) r = d;
        free(q);
    }
    for (int a = 0; p && a < t->naside && r < 0; a++) {
        char *q = dsnap_resolve(vm->folder, t->aside[a]);
        if (q && dsnap_same_path(p, q)) { r = a; *aside = 1; }
        free(q);
    }
    if (r >= 0) dsnap_trust_disk(p);
    free(p);
    return r;
}
/* An image that is a differencing VHD or VHDX (disk_chain.h) in the chain
 * under image top, or in any chain (top 0); NULL = none. detach-disk and
 * combine work on raw and VDI images only and refuse such a disk before
 * anything changes: detach-disk merge folds several layers into the base
 * and combine writes a new base, neither done for these formats yet (and
 * a disk detach-disk keep set aside could then never be merged). */
static const DsImage *ds_vhd_image(const DsTree *t, int top)
{
    for (int i = 0; i < t->nimg; i++) {
        const DsImage *im = &t->img[i];
        int k = im->raw || !im->parent ? 0 : dsnap_own_kind(im), in = !top;
        if (k != DSNAP_KIND_VHD && k != DSNAP_KIND_VHDX) continue;
        int depth = 0;
        for (const DsImage *q = dsnap_image(t, top); q && !in && depth <= DSNAP_MAX_DEPTH; depth++, q = q->parent ? dsnap_image(t, q->parent) : NULL)
            in = q->id == im->id;
        if (in) return im;
    }
    return NULL;
}
/* A merge changes the disk's base and deletes its other images: refused
 * while a linked clone builds on one of them - this VM's own (a clone of
 * it: linked-clones.cfg) or the VM this one is a linked clone of (a
 * "linked" snapshot: its images are that VM's). img(s): the snapshot's
 * image of the disk, 0 = none. */
static int ds_merge_guard(DsVm *vm, int d, int a)
{
    const DsTree *t = &vm->t;
    const char *disk = d >= 0 ? t->disk[d] : t->aside[a];
    for (int i = 0; i < t->nsnap; i++) {
        int im = d >= 0 ? t->snap[i].img[d] : t->snap[i].aimg[a];
        if (t->snap[i].linked && im)
            return ds_fail("snapshot: this VM is a linked clone, and the disk %s builds on the images of another VM's snapshot,\n"
                           "  which vslop never changes; it cannot be merged (keep its snapshots instead)", disk);
    }
    static DsLink L[DSNAP_LINKS_MAX];
    char err[300];
    int n = dsnap_links(vm->folder, L, DSNAP_LINKS_MAX, 0, err, sizeof err);
    if (n < 0) return ds_fail("snapshot: %s; while it cannot be read, vslop changes no snapshot a linked clone may need", err);
    for (int k = 0; k < n; k++) {
        const DsSnap *S = dsnap_snap(t, L[k].snap);
        if (S && (d >= 0 ? S->img[d] : S->aimg[a]))
            return ds_fail("snapshot: the linked clone \"%s\" builds on snapshot \"%s\", which holds the disk %s; merging it is\n"
                           "  refused while that VM exists (keep the snapshots instead, or delete that VM first)", L[k].name, S->name, disk);
    }
    return 1;
}
/* Take disk d out of the disk lines into an aside line (in memory): its
 * snapshot images kept per snapshot (keep), or none (merge). */
static void ds_set_aside(DsVm *vm, int d, int keep)
{
    DsTree *t = &vm->t;
    int a = t->naside++;
    t->aside[a] = t->disk[d];
    t->aside_top[a] = t->top[d];
    for (int i = 0; i < t->nsnap; i++) {
        DsSnap *s = &t->snap[i];
        s->aimg[a] = keep ? s->img[d] : 0;
        for (int e = d; e + 1 < t->ndisk; e++) s->img[e] = s->img[e + 1];
        s->img[t->ndisk - 1] = 0;
    }
    for (int e = d; e + 1 < t->ndisk; e++) { t->disk[e] = t->disk[e + 1]; t->top[e] = t->top[e + 1]; }
    t->ndisk--; t->ntop--;
    t->disk[t->ndisk] = NULL;
}
/* step 1 of the merge, for disk a set aside: no snapshot keeps an image
 * of it, the images off its current chain drop, its base unchecked,
 * pending = merge-disk B, committed */
static int ds_merge_prepare(DsVm *vm, int a)
{
    DsTree *t = &vm->t;
    int ids[DSNAP_MAX_DEPTH + 2], n = ds_aside_chain(t, a, ids);
    if (!n) return ds_fail("snapshot: the disk %s set aside has a broken chain in %s", t->aside[a], DSNAP_FILE);
    for (int i = 0; i < t->nsnap; i++) t->snap[i].aimg[a] = 0;
    for (int i = 0; i < t->nimg; i++) {
        DsImage *im = &t->img[i];
        if (im->drop || dsnap_aside_of(t, im->id) != a) continue;
        int on = 0;
        for (int k = 0; k < n; k++) on |= ids[k] == im->id;
        if (!on) im->drop = 1;
    }
    for (int i = 0; i < t->nimg; i++) if (t->img[i].drop) t->img[i].parent = 0;   /* in no chain any more */
    DsImage *B = dsnap_image(t, ids[n - 1]);
    B->mtime = 0;   /* about to change */
    B->have_hash = 0;
    char pend[40];
    snprintf(pend, sizeof pend, "merge-disk %d", B->id);
    return ds_set_pending(t, pend) && ds_save(vm);
}
/* steps 2 and 3: every image of disk a's chain merged into its base, from
 * the one right above it up, each committed; then the disk leaves the list */
static int ds_merge_aside(DsVm *vm, int a, int resume)
{
    DsTree *t = &vm->t;
    int ids[DSNAP_MAX_DEPTH + 2], n = ds_aside_chain(t, a, ids), steps = 0;
    if (!n) return ds_fail("snapshot: the disk %s set aside has a broken chain in %s", t->aside[a], DSNAP_FILE);
    if (!ds_aside_allowed(vm, a))
        return ds_fail("snapshot: the disk %s is outside the VM's folder and vm.cfg no longer names it; vslop opens it only\n"
                       "  when you name it: vslop -snapshot VM detach-disk PATH merge, with its path (SECURITY.md AUD-03)", t->aside[a]);
    int bid = ids[n - 1];
    char *pb = ds_path(vm, dsnap_image(t, bid)->path);
    if (!pb) return 0;
    /* what the merges read, for the progress line: each image above B is
     * merged once (its data blocks) */
    uint64_t total = 0;
    for (int k = 0; k + 1 < n; k++) {
        char *pc = ds_path(vm, dsnap_image(t, ids[k])->path), err[300];
        HostFile hc = 0;   /* as below: MSVC C4703 */
        int ro = 0, ok = 0;
        uint64_t data = 0;
        if (pc && !host_open(&hc, pc, 0, &ro)) ds_fail("snapshot: cannot open %s%s", pc, host_open_why(ro));
        else if (pc) {
            ok = vdi_data_bytes(hc, &data, err, sizeof err) || ds_fail("snapshot: %s: %s", pc, err);
            host_close(hc);
        }
        free(pc);
        if (!ok) { free(pb); return 0; }
        total += data;
    }
    DsProg pg;
    ds_prog_start(&pg, total);
    for (; n > 1; n = ds_aside_chain(t, a, ids), steps++) {
        DsImage *B = dsnap_image(t, bid), *C = dsnap_image(t, ids[n - 2]);
        HostFile hc = 0, hb = 0;   /* set before every use; MSVC C4703 cannot see it */
        int ro = 0, ok = 1, openc = 0, openb = 0;
        char *pc = ds_path(vm, C->path), err[400];
        uint64_t need = 0;
        if (!pc) ok = 0;
        else if (!(openc = host_open(&hc, pc, 0, &ro))) ok = ds_fail("snapshot: cannot open %s%s", pc, host_open_why(ro));
        else if (!(openb = host_open(&hb, pb, 0, &ro))) ok = ds_fail("snapshot: cannot open %s%s", pb, host_open_why(ro));
        else if (!vdi_merge_need(hc, hb, B->raw, &need, err, sizeof err)) ok = ds_fail("snapshot: %s into %s: %s", pc, pb, err);
        if (openb) host_close(hb);
        openb = 0;
        if (ok) ok = ds_space(pb, need, "merging the disk's snapshots");
        if (ok) {
            dsnap_host->set_readonly(pb, 0);
            openb = host_open(&hb, pb, 1, &ro);
            if (!openb || ro) ok = ds_fail("snapshot: cannot open %s for writing%s", pb, host_open_why(ro));
        }
        if (ok && !vdi_merge(hc, hb, B->raw, &pg.p, err, sizeof err))
            ok = ds_fail("snapshot: merging %s into %s: %s\n  Nothing is lost: vslop -snapshot VM repair goes on with it", pc, pb, err);
        if (openb) host_close(hb);
        if (openc) host_close(hc);
        free(pc);
        if (!ok) { ds_prog_end(&pg); free(pb); return 0; }
        /* commit: B takes C's place */
        for (int i = 0; i < t->nimg; i++) if (t->img[i].parent == C->id) t->img[i].parent = bid;
        if (t->aside_top[a] == C->id) t->aside_top[a] = bid;
        C->drop = 1;
        C->parent = 0;
        if (!ds_save(vm)) { ds_prog_end(&pg); free(pb); return 0; }
    }
    ds_prog_end(&pg);
    /* 3: the disk and its base leave the list; the base is the disk's own file again */
    char *gone = t->aside[a];
    for (int i = 0; i < t->nsnap; i++)
        for (int e = a; e + 1 < t->naside; e++) t->snap[i].aimg[e] = t->snap[i].aimg[e + 1];
    for (int e = a; e + 1 < t->naside; e++) { t->aside[e] = t->aside[e + 1]; t->aside_top[e] = t->aside_top[e + 1]; }
    t->naside--;
    t->aside[t->naside] = NULL;
    for (int i = 0; i < t->nimg; i++) if (t->img[i].parent == bid) t->img[i].parent = 0;
    ds_drop_image(t, bid);
    /* no disk left (the last one merged): ds_finish() deletes the files and
     * the list itself - until then the list on disk is the one before,
     * whose repair comes here again */
    int ok = ds_set_pending(t, "cleanup") && ((!t->ndisk && !t->naside) || ds_save(vm));
    if (ok && !dsnap_host->set_readonly(pb, 0)) SAY("note: could not make %s writable again; clear its read-only attribute\n", pb);
    free(pb);
    ds_unlock(vm);
    if (ok) ok = ds_finish(vm);
    if (ok) {
        printf("%s disk ", resume ? "finished merging the" : "merged the");
        ds_say(gone);   /* from snapshots.cfg: filtered (AUD-18) */
        printf(": its snapshots are gone, the file holds the disk as it was last (%d image%s merged)\n", steps, steps == 1 ? "" : "s");
    }
    free(gone);
    return ok;
}
static int ds_detach(DsVm *vm, const char *arg, const char *mode)
{
    if (!vm->have) return ds_fail("snapshot: the VM has no snapshots; a disk can simply be taken out of vm.cfg");
    DsTree *t = &vm->t;
    int merge = !strcmp(mode, "merge");
    if (!merge && strcmp(mode, "keep")) return ds_fail("snapshot: detach-disk DISK merge|keep, not \"%s\"", mode);
    int aside = 0, d = ds_disk_named(vm, arg, &aside);
    if (d < 0) return ds_fail("snapshot: no disk \"%s\" in the snapshots (vslop -snapshot VM list -files shows them)", arg);
    if (aside && !merge) return ds_fail("snapshot: the disk %s is set aside already", t->aside[d]);
    if (!ds_vm_confine(vm)) return 0;
    if (ds_vhd_image(t, aside ? t->aside_top[d] : t->top[d]))
        return ds_fail("snapshot: the disk %s is a VHD or VHDX, whose snapshots detach-disk does not handle yet. Keep it in\n"
                       "  vm.cfg and delete the snapshots (each delete merges into the next state); then take the disk out",
                       aside ? t->aside[d] : t->disk[d]);
    if (!merge && t->ndisk < 2)
        return ds_fail("snapshot: %s is the only disk the snapshots hold; without it they would hold none.\n"
                       "  Merge it instead (every snapshot goes), or keep the disk in vm.cfg", t->disk[d]);
    if (!merge && t->naside >= DSNAP_MAX_DISKS) return ds_fail("snapshot: %d disks are set aside already; merge one of them first", DSNAP_MAX_DISKS);
    if (merge && !ds_merge_guard(vm, aside ? -1 : d, aside ? d : -1)) return 0;
    if (!ds_lock(vm)) return 0;   /* the VM must not run, now or while this works */
    if (aside) return ds_merge_prepare(vm, d) && ds_merge_aside(vm, d, 0);
    /* the lock of disk d's top goes with it (closed at the end, as the others) */
    HostFile held = vm->lock[d];
    for (int e = d; e + 1 < vm->nlock; e++) vm->lock[e] = vm->lock[e + 1];
    vm->nlock--;
    ds_set_aside(vm, d, !merge);
    int a = t->naside - 1, ok;
    if (!merge) {
        ok = ds_save(vm);
        host_close(held);
        if (ok) {
            char *p = ds_path(vm, dsnap_image(t, t->aside_top[a])->path);
            if (p && !dsnap_host->set_readonly(p, 1)) SAY("note: could not make %s read-only (vslop keeps it unchanged all the same)\n", p);
            free(p);
            printf("set the disk ");
            ds_say(t->aside[a]);
            printf(" aside: its snapshots are kept (the other disks restore as before); vslop -snapshot VM detach-disk\n"
                   "  PATH merge merges them into it later\n");
        }
        return ok;
    }
    if (!t->ndisk) {   /* its last snapshot holds no disk: every snapshot goes */
        for (int i = 0; i < t->nsnap; i++) { DsSnap *s = &t->snap[i]; free(s->name); free(s->time); free(s->note); free(s->state); }
        t->nsnap = 0;
        t->current = 0;
    }
    ok = ds_merge_prepare(vm, a);
    host_close(held);
    return ok && ds_merge_aside(vm, a, 0);
}

/* ------------------------------------------------------------ combine */
#define DS_COMBINE_TMP ".vslop-combine"   /* BASE + this: the new image, next to its base */

/* A combine works on slots: the disks in use (0 .. ndisk-1) and then the
 * disks set aside (ndisk .. ndisk+naside-1, 0.7 detach-disk keep): every
 * snapshot goes, so each disk set aside is merged into its own file too
 * and leaves the list. A disk set aside whose images vslop may not open
 * (AUD-03: outside the folder, vm.cfg no longer naming it) is refused
 * before anything changes, and never touched by a repair. */
static int ds_nslot(const DsTree *t) { return t->ndisk + t->naside; }
static int ds_slot_top(const DsTree *t, int k) { return k < t->ndisk ? t->top[k] : t->aside_top[k - t->ndisk]; }
static const char *ds_slot_name(const DsTree *t, int k) { return k < t->ndisk ? t->disk[k] : t->aside[k - t->ndisk]; }
static int ds_slot_allowed(const DsVm *vm, int k) { return k < vm->t.ndisk || ds_aside_allowed(vm, k - vm->t.ndisk); }

/* slot d's chain, current image first, down to its base: the count (at
 * most VDI_CHAIN_MAX), 0 = not a chain (the list checked it: never) */
static int ds_chain(const DsTree *t, int d, int *ids)
{
    int n = 0;
    for (const DsImage *im = dsnap_image(t, ds_slot_top(t, d)); im; im = im->parent ? dsnap_image(t, im->parent) : NULL) {
        if (n >= VDI_CHAIN_MAX) return 0;
        ids[n++] = im->id;
        if (!im->parent) return n;
    }
    return 0;
}
static const DsImage *ds_base(const DsTree *t, int d)
{
    int ids[VDI_CHAIN_MAX], n = ds_chain(t, d, ids);
    return n ? dsnap_image(t, ids[n - 1]) : NULL;
}
/* the base's path and its new image's (malloc'ed both) */
static int ds_combine_paths(const DsVm *vm, int d, char **base, char **tmp)
{
    const DsImage *b = ds_base(&vm->t, d);
    *tmp = NULL;
    if (!b) { *base = NULL; return ds_fail("snapshot: disk %s has no base image in %s", ds_slot_name(&vm->t, d), DSNAP_FILE); }
    if (!(*base = ds_path(vm, b->path))) return 0;
    size_t n = strlen(*base) + sizeof DS_COMBINE_TMP;
    if (!(*tmp = (char *)malloc(n))) { free(*base); *base = NULL; return ds_fail("out of memory"); }
    snprintf(*tmp, n, "%s%s", *base, DS_COMBINE_TMP);
    return 1;
}
static void ds_combine_drop_tmp(DsVm *vm)
{
    for (int d = 0; d < ds_nslot(&vm->t); d++) {
        char *base, *tmp;
        if (!ds_slot_allowed(vm, d) || !ds_combine_paths(vm, d, &base, &tmp)) continue;   /* never written there */
        if (host_path_exists(tmp) && !dsnap_host->remove(tmp)) SAY("note: could not delete %s (not used; delete it by hand)\n", tmp);
        free(base); free(tmp);
    }
}

/* A raw base is the file the snapshots froze: its size, and its content
 * hash (format 2; the modification time is the fast path) or time (format
 * 1), as a VM start checks it (disk_vdi.c vdi_raw_chk()). */
static int ds_raw_unchanged(const DsVm *vm, const DsImage *im, HostFile h)
{
    char *p = ds_path(vm, im->path);
    if (!p) return 0;
    uint64_t sz = host_size(h), mt = 0;
    int ok = 1, stamped = dsnap_host->stamp && dsnap_host->stamp(p, &mt);
    if (im->size && sz != im->size)
        ok = ds_fail("snapshot: the base image %s has changed size since the snapshots were taken; vslop does not combine it", p);
    else if (im->have_hash && !(im->mtime && stamped && mt == im->mtime)) {
        uint8_t got[DSNAP_HASH_LEN];
        if (!dsnap_hash_file(h, sz, got)) ok = ds_fail("snapshot: the base image %s cannot be read", p);
        else if (memcmp(got, im->hash, DSNAP_HASH_LEN))
            ok = ds_fail("snapshot: the base image %s has been changed since the snapshots were taken; vslop does not combine it", p);
    } else if (!im->have_hash && im->mtime && stamped && mt != im->mtime)
        ok = ds_fail("snapshot: the base image %s has been written since the snapshots were taken; vslop does not combine it", p);
    free(p);
    return ok;
}
/* Open disk d's chain for reading (the current image through its lock),
 * each image checked against the list: its UUID, its parent's UUID and
 * modification UUID in its header, a raw base unchanged. *nl images in l;
 * ds_chain_close() closes what this opened. */
typedef struct { VdiLayer l[VDI_CHAIN_MAX]; int own[VDI_CHAIN_MAX]; int n; } DsChain;
static void ds_chain_close(DsChain *c)
{
    for (int k = 0; k < c->n; k++) if (c->own[k]) host_close(c->l[k].h);
    c->n = 0;
}
static int ds_chain_open(const DsVm *vm, int d, DsChain *c)
{
    int ids[VDI_CHAIN_MAX], n = ds_chain(&vm->t, d, ids), ok = 1;
    uint8_t want[16], wmod[16];   /* what the image above records of its parent */
    memset(c, 0, sizeof *c);
    if (!n) return ds_fail("snapshot: disk %s: its chain in %s is broken", ds_slot_name(&vm->t, d), DSNAP_FILE);
    for (int k = 0; ok && k < n; k++) {
        const DsImage *im = dsnap_image(&vm->t, ids[k]);
        char *p = ds_path(vm, im->path);
        HostFile h;
        int ro = 0, own = !ds_locked(vm, im->id, &h), wz = 1;
        for (int i = 0; i < 16; i++) wz &= !wmod[i];
        if (!p) return ds_chain_close(c), 0;
        if (own && !host_open(&h, p, 0, &ro)) { ok = ds_fail("snapshot: cannot open %s%s", p, host_open_why(ro)); free(p); break; }
        c->l[k].h = h; c->l[k].raw = im->raw; c->own[k] = own; c->n = k + 1;
        if (im->raw) {
            if (k != n - 1) ok = ds_fail("snapshot: %s: a raw image above the base", p);
            else if (k && (memcmp(want, im->uuid, 16) || memcmp(wmod, im->uuid, 16)))
                ok = ds_fail("snapshot: the image above %s does not build on it", p);
            else ok = ds_raw_unchanged(vm, im, h);
        } else {
            VdiHdr hd;
            const char *why = NULL;
            if (!vdi_header(h, &hd, &why) || why) ok = ds_fail("snapshot: %s: %s", p, why ? why : "not a VDI image");
            else if (memcmp(hd.uuid, im->uuid, 16)) ok = ds_fail("snapshot: %s is not the image %s lists (its UUID differs)", p, DSNAP_FILE);
            else if (k && (memcmp(want, hd.uuid, 16) || (!wz && memcmp(wmod, hd.modify, 16))))
                ok = ds_fail("snapshot: the image above %s does not build on it (run repair)", p);
            else if (k < n - 1 && hd.type != 4) ok = ds_fail("snapshot: %s is not a differencing image, but has a parent", p);
            memcpy(want, hd.link, 16); memcpy(wmod, hd.pmodify, 16);
        }
        free(p);
    }
    if (!ok) ds_chain_close(c);
    return ok;
}

/* What a combine deletes, on stdout (names from the list: filtered). */
static void ds_combine_list(const DsVm *vm)
{
    const DsTree *t = &vm->t;
    printf("combine: each disk becomes one image holding its current state; %s %d snapshot%s %s deleted:\n",
           t->nsnap == 1 ? "this" : "these", t->nsnap, t->nsnap == 1 ? "" : "s", t->nsnap == 1 ? "is" : "are");
    for (int i = 0; i < t->nsnap; i++) {
        const DsSnap *s = &t->snap[i];
        printf("  #%d ", s->id);
        ds_say(s->name);
        printf(" (");
        ds_say(s->time ? s->time : "?");
        printf(")%s\n", s->state ? ", with its saved running state" : "");
    }
    for (int d = 0; d < ds_nslot(t); d++) {   /* disk names from the list: filtered */
        const DsImage *b = ds_base(t, d);
        printf("  disk ");
        ds_say(ds_slot_name(t, d));
        if (d < t->ndisk) printf(" becomes one %s image\n", b && !b->raw ? "VDI" : "raw");
        else printf(" (set aside, no longer in vm.cfg) becomes one %s image holding its last state, and leaves the snapshots\n",
                    b && !b->raw ? "VDI" : "raw");
    }
    printf("  the snapshots' images and saved running states in %s/ are deleted\n", DSNAP_DIR);
    if (t->pending) printf("  (an interrupted operation, %s, is finished first)\n", t->pending);
}

/* 1-3 of the combine (the top of the file); yes: the owner said so (-yes),
 * else only the list and a refusal */
static int ds_combine(DsVm *vm, int yes)
{
    DsTree *t = &vm->t;
    if (!vm->have) return ds_fail("snapshot: the VM has no snapshots; each disk is one image already");
    if (!ds_disks_match(vm)) return 0;
    for (int i = 0; i < t->nsnap; i++)
        if (t->snap[i].linked)
            return ds_fail("snapshot: this VM is a linked clone: its disks build on another VM's snapshot \"%s\", which vslop never\n"
                           "  changes; it cannot be combined (vslop clone makes a full copy without it)", t->snap[i].name);
    {
        static DsLink L[DSNAP_LINKS_MAX];
        char err[300];
        int n = dsnap_links(vm->folder, L, DSNAP_LINKS_MAX, 0, err, sizeof err);
        if (n < 0) return ds_fail("snapshot: %s; while it cannot be read, vslop changes no snapshot a linked clone may need", err);
        for (int k = 0; k < n; k++)
            if (dsnap_snap(t, L[k].snap))
                return ds_fail("snapshot: the linked clone \"%s\" is built on snapshot \"%s\"; combining is refused while it exists.\n"
                               "  Delete that VM first (or clone it again as a full copy)", L[k].name, dsnap_snap(t, L[k].snap)->name);
    }
    if (ds_vhd_image(t, 0))
        return ds_fail("snapshot: a disk of this VM is a VHD or VHDX, whose snapshots combine does not handle yet;\n"
                       "  delete the snapshots one by one instead (each delete merges into the next state)");
    for (int a = 0; a < t->naside; a++)
        if (!ds_aside_allowed(vm, a))
            return ds_fail("snapshot: the disk %s set aside is outside the VM's folder and vm.cfg no longer names it; vslop opens\n"
                           "  it only when you name it: vslop -snapshot VM detach-disk PATH merge first, with its path, then combine\n"
                           "  (SECURITY.md AUD-03)", t->aside[a]);
    ds_combine_list(vm);
    if (!yes) return ds_fail("snapshot: nothing has changed; add -yes to combine (vslop -snapshot VM combine -yes)");
    if (!ds_lock(vm)) return 0;
    /* what each disk reads, and the room for its new image on its base's drive */
    uint64_t total = 0, size[2 * DSNAP_MAX_DISKS];
    for (int d = 0; d < ds_nslot(t); d++) {
        DsChain c;
        char *base = NULL, *tmp = NULL, err[400];
        uint64_t bytes = 0;
        int ok = ds_combine_paths(vm, d, &base, &tmp) && ds_chain_open(vm, d, &c);
        if (ok) {
            if (!vdi_chain_need(c.l, c.n, &bytes, &size[d], err, sizeof err)) ok = ds_fail("snapshot: disk %s: %s", ds_slot_name(t, d), err);
            ds_chain_close(&c);
        }
        if (ok) ok = ds_space(base, bytes + (size[d] / VDI_DIFF_BLOCK + 1) * 4 + 4096, "combining the disk");
        total += bytes;
        free(base); free(tmp);
        if (!ok) return 0;
    }
    /* 1: the new images */
    if (!ds_set_pending(t, "combine 1") || !ds_save(vm)) return 0;
    DsProg pg;
    ds_prog_start(&pg, total);
    int ok = 1;
    for (int d = 0; ok && d < ds_nslot(t); d++) {
        const DsImage *b = ds_base(t, d);
        char *base = NULL, *tmp = NULL, err[400];
        DsChain c;
        HostFile o = 0;   /* (MSVC C4703: set by host_open when opened) */
        int ro = 0, opened = 0;
        uint8_t u[16], m[16];
        ok = ds_combine_paths(vm, d, &base, &tmp);
        if (ok && host_path_exists(tmp) && !dsnap_host->remove(tmp)) ok = ds_fail("snapshot: cannot delete %s (left by an earlier combine)", tmp);
        if (ok && b->raw) {
            if (!host_save_file(tmp, "", 0)) ok = ds_fail("snapshot: cannot create %s", tmp);
        } else if (ok) {
            if (!ds_ids_of(vm, b, u, m)) ok = 0;
            else if (!vdi_create_dynamic_ids(tmp, size[d], u, m, err, sizeof err)) ok = ds_fail("snapshot: %s", err);
        }
        if (ok && (!(opened = host_open(&o, tmp, 1, &ro)) || ro)) ok = ds_fail("snapshot: cannot open %s for writing", tmp);
        if (ok && ds_chain_open(vm, d, &c)) {
            if (!vdi_combine(c.l, c.n, o, !b->raw, &pg.p, err, sizeof err)) ok = ds_fail("snapshot: combining disk %s: %s", ds_slot_name(t, d), err);
            ds_chain_close(&c);
        } else ok = 0;
        if (opened) host_close(o);
        free(base); free(tmp);
    }
    ds_prog_end(&pg);
    if (!ok) {   /* undone: the new files go, the list as before */
        char why[sizeof ds_err];
        snprintf(why, sizeof why, "%s", ds_err);
        ds_combine_drop_tmp(vm);
        if (!ds_set_pending(t, NULL) || !ds_save(vm)) SAY("note: undoing it: %s (vslop -snapshot VM repair finishes it)\n", ds_err);
        return ds_fail("%s\n  Nothing has changed: the VM and its snapshots are as before", why);
    }
    /* 2: the switch */
    for (int d = 0; d < ds_nslot(t); d++) {
        DsImage *b = dsnap_image(t, ds_base(t, d)->id);
        if (b->raw) { b->mtime = 0; b->size = 0; b->have_hash = 0; }   /* about to change */
    }
    if (!ds_set_pending(t, "combine 2") || !ds_save(vm)) {
        char why[sizeof ds_err];
        snprintf(why, sizeof why, "%s", ds_err);
        ds_combine_drop_tmp(vm);
        return ds_fail("%s", why);
    }
    if (!ds_combine_switch(vm) || !ds_combine_commit(vm)) return 0;
    printf("combined: each disk is one image with its current state; the snapshots are deleted\n");
    return 1;
}
/* 2: each new image left renamed over its base (none left: switched) */
static int ds_combine_switch(DsVm *vm)
{
    if (!dsnap_host->replace) return ds_fail("snapshot: this build cannot replace files; the combine is not finished");
    for (int d = 0; d < ds_nslot(&vm->t); d++) {
        char *base, *tmp;
        if (!ds_slot_allowed(vm, d))   /* allowed when the combine began (it refuses otherwise): vm.cfg changed since */
            return ds_fail("snapshot: the disk %s set aside is outside the VM's folder and vm.cfg no longer names it;\n"
                           "  put it back in vm.cfg and run vslop -snapshot VM repair to finish the combine", vm->t.aside[d - vm->t.ndisk]);
        if (!ds_combine_paths(vm, d, &base, &tmp)) return 0;
        int ok = !host_path_exists(tmp) || dsnap_host->replace(tmp, base) ||
                 ds_fail("snapshot: cannot put %s in the place of %s; the VM still starts with its current state,\n"
                         "  and vslop -snapshot VM repair finishes the combine", tmp, base);
        free(base); free(tmp);
        if (!ok) return 0;
    }
    return 1;
}
/* 3: the commit, and the files the list no longer needs */
static int ds_combine_commit(DsVm *vm)
{
    DsTree *t = &vm->t;
    int base[2 * DSNAP_MAX_DISKS], ns = ds_nslot(t), na = t->naside;
    char *apath[DSNAP_MAX_DISKS] = { 0 };   /* the bases of the disks set aside: writable again after the commit */
    for (int d = 0; d < ns; d++) {
        const DsImage *b = ds_base(t, d);
        if (!b) return ds_fail("snapshot: disk %s has no base image in %s", ds_slot_name(t, d), DSNAP_FILE);
        base[d] = b->id;
    }
    for (int a = 0; a < na; a++)
        if (!(apath[a] = ds_path(vm, dsnap_image(t, base[t->ndisk + a])->path))) {
            for (int e = 0; e < a; e++) free(apath[e]);
            return 0;
        }
    for (int i = 0; i < t->nimg; i++) {
        int keep = 0;
        for (int d = 0; d < ns; d++) keep |= t->img[i].id == base[d];
        if (!keep) { t->img[i].drop = 1; t->img[i].parent = 0; }
    }
    for (int d = 0; d < t->ndisk; d++) t->top[d] = base[d];
    /* the disks set aside leave the list: their bases are their own files
     * again (not "drop": vslop never deletes a base) */
    for (int a = 0; a < na; a++) { ds_drop_image(t, base[t->ndisk + a]); free(t->aside[a]); t->aside[a] = NULL; }
    t->naside = 0;
    for (int i = 0; i < t->nsnap; i++) { free(t->snap[i].name); free(t->snap[i].time); free(t->snap[i].note); free(t->snap[i].state); }
    t->nsnap = 0;
    t->current = 0;
    int ok = ds_set_pending(t, "cleanup") && ds_save(vm);
    for (int a = 0; a < na; a++) {
        if (ok && !dsnap_host->set_readonly(apath[a], 0)) SAY("note: could not make %s writable again; clear its read-only attribute\n", apath[a]);
        free(apath[a]);
    }
    if (!ok) return 0;
    ds_unlock(vm);
    return ds_finish(vm);
}

/* ------------------------------------------------------------ list */
/* Names, notes and times come from snapshots.cfg - untrusted like guest
 * output: print them through the terminal filter (SEC-010, AUD-18). */
static void ds_put(FILE *to, const char *s, size_t n)
{
    TermFilter tf;
    memset(&tf, 0, sizeof tf);
    uint8_t ob[TF_SEQ_MAX + 2];
    for (size_t i = 0; i < n; i++) {
        size_t k = term_filter(&tf, (uint8_t)s[i], ob);
        if (k) fwrite(ob, 1, k, to);
    }
}
static void ds_say_n(const char *s, size_t n) { ds_put(stdout, s, n); }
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
    if (t->naside) printf("(and %d disk%s set aside, no longer in vm.cfg: list -files shows them)\n", t->naside, t->naside == 1 ? "" : "s");
    ds_list_one(t, 0, 0);
    if (t->pending) printf("interrupted operation: %s (vslop -snapshot VM repair finishes it)\n", t->pending);
    if (!files) return;
    printf("files:\n");
    for (int d = 0; d < t->ndisk; d++) {
        printf("  disk %s: current %s\n", t->disk[d], dsnap_image(t, t->top[d])->path);
        for (int i = 0; i < t->nsnap; i++) printf("    #%d %s\n", t->snap[i].id, dsnap_image(t, t->snap[i].img[d])->path);
    }
    for (int a = 0; a < t->naside; a++) {   /* 0.7: the disks set aside */
        printf("  set aside: disk ");
        ds_say(t->aside[a]);
        printf(": last %s\n", dsnap_image(t, t->aside_top[a])->path);
        for (int i = 0; i < t->nsnap; i++)
            if (t->snap[i].aimg[a]) printf("    #%d %s\n", t->snap[i].id, dsnap_image(t, t->snap[i].aimg[a])->path);
    }
}

/* ------------------------------------------------------------ main */
/* The command on vm (loaded here); 0 = refused, ds_err says why. */
static int ds_command(DsVm *vm, int argc, char **argv)
{
    const char *cmd = argv[1];
    if (!ds_vm_load(vm, argv[0])) return 0;
    if (!strcmp(cmd, "list")) {
        ds_list(vm, argc > 2 && !strcmp(argv[2], "-files"));
        return 1;
    }
    int detach = !strcmp(cmd, "detach-disk");
    if (detach && argc < 4) return ds_fail("snapshot: detach-disk DISK merge|keep (DISK: its number in list -files, or its path)");
    if (detach && vm->have && !vm->t.pending) {   /* its own confinement: a PATH the user names is trusted */
        if (!ds_need_host()) return 0;
        return ds_detach(vm, argv[2], argv[3]);
    }
    if (!ds_need_host() || !ds_vm_confine(vm)) return 0;
    int combine = !strcmp(cmd, "combine"), yes = combine && argc > 2 && !strcmp(argv[2], "-yes");
    if (strcmp(cmd, "repair") && strcmp(cmd, "take") && strcmp(cmd, "restore") && strcmp(cmd, "delete") && !combine && !detach)
        return ds_fail("snapshot: unknown command \"%s\"", cmd);
    if (combine && argc > 2 + yes) return ds_fail("snapshot: combine takes only -yes, not \"%s\"", argv[2 + yes]);
    if (combine && !yes) return ds_combine(vm, 0);   /* the list and a refusal: nothing is changed, not even repaired */
    if (strcmp(cmd, "repair") && !combine && argc < 3) return ds_fail("snapshot: %s needs a snapshot's name", cmd);
    if (vm->have && vm->t.pending) {   /* an interrupted operation first */
        if (!ds_lock(vm) || !ds_repair(vm, 0)) return 0;
        ds_unlock(vm);
    }
    if (!strcmp(cmd, "repair")) {
        if (vm->have && vm->t.pending) return ds_fail("snapshot: the interrupted operation could not be finished; see above");
        printf("the snapshots are in order\n");
        return 1;
    }
    if (detach) return ds_detach(vm, argv[2], argv[3]);
    if (combine) return ds_combine(vm, 1);
    if (!strcmp(cmd, "take")) {
        char *note = NULL;
        if (argc > 4 && !strcmp(argv[3], "-note") && !(note = ds_note(argv[4]))) return 0;
        int ok = ds_take(vm, argv[2], note);
        free(note);
        return ok;
    }
    if (!strcmp(cmd, "restore")) {
        if (argc > 4 && !strcmp(argv[3], "-keep")) {
            if (!vm->have || !dsnap_find(&vm->t, argv[2])) return ds_fail("snapshot: no snapshot named \"%s\"", argv[2]);
            if (!ds_take(vm, argv[4], NULL)) return 0;
        }
        return ds_restore(vm, argv[2]);
    }
    if (!vm->have) return ds_fail("snapshot: the VM has no snapshots");
    DsSnap *s = dsnap_find(&vm->t, argv[2]);
    if (!s) return ds_fail("snapshot: no snapshot named \"%s\"", argv[2]);
    return ds_delete_run(vm, s, 0);
}

/* ------------------------------------------------------------ save state */
typedef struct { char name[64]; int found; } DsResumeScan;
/* "resume-ID-{UUID}.state": 1 with id and "{UUID}" */
static int ds_resume_name(const char *name, uint32_t *id, char file[40])
{
    if (strncmp(name, "resume-", 7)) return 0;
    const char *p = name + 7;
    uint32_t v = 0;
    int digits = 0;
    for (; *p >= '0' && *p <= '9' && digits < 9; p++, digits++) v = v * 10 + (uint32_t)(*p - '0');
    if (!digits || !v || *p++ != '-' || strlen(p) != 38 + 6 || strcmp(p + 38, ".state")) return 0;
    char rel[80];
    snprintf(rel, sizeof rel, "%s/%.38s.state", DSNAP_DIR, p);
    if (!dsnap_state_ok("", rel)) return 0;   /* the {UUID} part as a state file's */
    *id = v;
    memcpy(file, p, 38);
    file[38] = 0;
    return 1;
}
static int ds_resume_seen(void *ctx, const char *name)
{
    DsResumeScan *sc = (DsResumeScan *)ctx;
    uint32_t id;
    char f[40];
    if (strlen(name) < sizeof sc->name && ds_resume_name(name, &id, f)) { snprintf(sc->name, sizeof sc->name, "%s", name); sc->found++; }
    return 1;
}
/* the snapshot can be resumed: current, newest, its children empty */
static int ds_resumable(DsVm *vm, const DsSnap *s, const char **why)
{
    DsTree *t = &vm->t;
    *why = NULL;
    if (!s->state || !dsnap_state_ok(vm->folder, s->state)) *why = "it has no running state";
    else if (t->current != s->id) *why = "another snapshot was restored since";
    else if (t->pending) *why = "a snapshot operation was interrupted";
    for (int i = 0; !*why && i < t->nsnap; i++) if (t->snap[i].parent == s->id) *why = "a later snapshot builds on it";
    for (int d = 0; !*why && d < t->ndisk; d++) {
        const DsImage *top = dsnap_image(t, t->top[d]);
        if (!top || top->parent != s->img[d] || top->raw) { *why = "its disks are not the current state's"; break; }
        char *p = ds_path(vm, top->path);
        HostFile h;
        int ro = 0;
        VdiHdr hd;
        const char *bad = NULL;
        if (!p || !host_open(&h, p, 0, &ro)) *why = "a disk image cannot be read";
        else if (dsnap_own_kind(top) != DSNAP_KIND_VDI) {   /* .vhd, .vhdx */
            int w = vxc_is_diff(h, top->uuid) ? vxc_written(h) : -1;
            if (w < 0) *why = "a disk image is damaged";
            else if (w) *why = "its disks were written since";
            host_close(h);
        } else {
            if (!vdi_header(h, &hd, &bad) || bad || hd.type != 4) *why = "a disk image is damaged";
            else if (hd.nalloc) *why = "its disks were written since";
            host_close(h);
        }
        free(p);
    }
    return !*why;
}
DsResume dsnap_resume;
int dsnap_resume_prepare(const char *cfg, char **path, uint32_t *snap, char file[40], char *msg, size_t msgn)
{
    DsVm vm;
    *path = NULL;
    msg[0] = 0;
    if (!ds_vm_read(&vm, cfg, 1)) { snprintf(msg, msgn, "%s", ds_err); ds_vm_free(&vm); return -1; }
    DsResumeScan sc;
    memset(&sc, 0, sizeof sc);
    char *dir = ds_path(&vm, DSNAP_DIR);
    if (dir && host_path_exists(dir)) host_list_dir(dir, ds_resume_seen, &sc);
    free(dir);
    int r = 0;
    char rel[96];
    /* A .vbox has its own disk chain. Never resume or change a vslop
     * snapshot tree against it, even after an interrupted resume. */
    if (vm.vbox && (vm.have || sc.found)) {
        snprintf(msg, msgn, "cannot use vslop snapshots or saved state with a VirtualBox VM (.vbox)");
        r = -1;
    } else if (sc.found > 1) { snprintf(msg, msgn, "%s holds %d resume-*.state files; delete them (a cold start)", DSNAP_DIR, sc.found); r = -1; }
    else if (sc.found) {   /* an earlier start got this far */
        ds_resume_name(sc.name, snap, file);
        snprintf(rel, sizeof rel, "%s/%s", DSNAP_DIR, sc.name);
        r = 1;
        if (!dsnap_path_inside(vm.folder, rel)) {   /* resumed, then deleted: never through a link that leads out */
            snprintf(msg, msgn, "%s is a link that leads out of the VM's folder; its saved state is not used", rel);
            r = -1;
        }
    } else if (vm.have) {
        DsSnap *s = dsnap_find(&vm.t, DSNAP_SAVED);
        const char *why = NULL;
        if (s && !ds_resumable(&vm, s, &why))
            fprintf(stderr, "vslop: note: the snapshot \"%s\" is there, but %s: starting from power-off (the snapshot stays)\n", DSNAP_SAVED, why);
        else if (s) {
            *snap = (uint32_t)s->id;
            memcpy(file, s->state + sizeof DSNAP_DIR, 38);
            file[38] = 0;
            snprintf(rel, sizeof rel, "%s/resume-%u-%s.state", DSNAP_DIR, *snap, file);
            char *from = ds_path(&vm, s->state), *to = ds_path(&vm, rel);
            if (!from || !to || !ds_need_host() || !dsnap_host->rename_dir || !dsnap_host->rename_dir(from, to)) {
                snprintf(msg, msgn, "cannot rename %s for the resume", s->state);
                r = -1;
            } else r = 1;
            free(from); free(to);
        }
    }
    /* the snapshot goes: the disks are its images again, as saved */
    DsSnap *s = r > 0 && vm.have ? dsnap_snap(&vm.t, (int)*snap) : NULL;
    if (s && s->name && !strcmp(s->name, DSNAP_SAVED)) {
        if (!ds_need_host() || !ds_vm_confine(&vm) || (vm.t.pending && (!ds_lock(&vm) || !ds_repair(&vm, 0))) ||
            (ds_unlock(&vm), !ds_delete_run(&vm, s, 0))) {
            snprintf(msg, msgn, "resuming the saved state: %s (the saved state is in %s)", ds_err, rel);
            r = -1;
        }
    }
    if (r > 0 && !(*path = ds_path(&vm, rel))) { snprintf(msg, msgn, "out of memory"); r = -1; }
    ds_vm_free(&vm);
    return r;
}
int dsnap_main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr,
                "usage: vslop -snapshot VM list [-files]\n"
                "       vslop -snapshot VM take NAME [-note TEXT]     (\\n in TEXT: a new line)\n"
                "       vslop -snapshot VM restore NAME [-keep NAME2] (-keep: take NAME2 of the current state first)\n"
                "       vslop -snapshot VM delete NAME\n"
                "       vslop -snapshot VM combine [-yes]   (every snapshot deleted, each disk one image with its\n"
                "                                          current state; without -yes it lists them and stops)\n"
                "       vslop -snapshot VM repair\n"
                "       vslop -snapshot VM detach-disk DISK merge|keep  (a disk taken out of vm.cfg: its snapshots\n"
                "                                        merged into it, or kept set aside; DISK: number or path)\n"
                "  VM is the VM's folder or its vm.cfg; NAME may also be #NUMBER. The VM must be powered off.\n");
        return 1;
    }
    /* An empty or blank VM (a manager entry with no folder) would become
     * "/vm.cfg", the root of the drive: refuse it by name. */
    const char *a = argv[0];
    while (*a == ' ' || *a == '\t') a++;
    if (!*a) {
        fprintf(stderr, "vslop: snapshot: no VM given: give the VM's folder or its vm.cfg\n");
        return 1;
    }
    DsVm vm;
    /* A refusal is a message and exit status 1, never die(): on Windows
     * die() also opens a message box, which nobody sees when vslop-manager
     * runs the command hidden, and the command would never end. */
    int ok = ds_command(&vm, argc, argv);
    if (!ok) {   /* ds_err may quote snapshots.cfg: filtered (SEC-010) */
        fputs("vslop: ", stderr);
        ds_put(stderr, ds_err, strlen(ds_err));
        fputc('\n', stderr);
    }
    ds_vm_free(&vm);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------ live */
/* disk_snap.h. The same operations as the command's, in the running
 * process: refusals before the commit are undone at once (ds_finish():
 * the new images and state file deleted, the list as before). */
static int ds_live1(const char *cfg, int restore, const char *name, const char *note, const DsLiveOps *ops, char *msg, size_t msgn);
int dsnap_list_cfg(const char *cfg, DsListed *out, int max, int *n, char *msg, size_t msgn)
{
    DsVm vm;
    *n = 0;
    ds_err[0] = 0;
    if (!ds_vm_load(&vm, cfg)) {
        snprintf(msg, msgn, "%s", ds_err[0] ? ds_err : "snapshot: cannot read the VM's snapshots");
        ds_vm_free(&vm);
        return -1;
    }
    int have = vm.have;
    for (int k = 0; have && k < vm.t.nsnap && *n < max; k++) {   /* newest first: the highest ids */
        int best = -1;
        for (int i = 0; i < vm.t.nsnap; i++) {
            int seen = 0;
            for (int j = 0; j < *n && !seen; j++) seen = out[j].id == vm.t.snap[i].id;
            if (!seen && (best < 0 || vm.t.snap[i].id > vm.t.snap[best].id)) best = i;
        }
        if (best < 0) break;
        DsListed *o = &out[(*n)++];
        o->id = vm.t.snap[best].id;
        o->state = vm.t.snap[best].state != NULL;
        snprintf(o->name, sizeof o->name, "%s", vm.t.snap[best].name ? vm.t.snap[best].name : "");
    }
    ds_vm_free(&vm);
    return have ? 1 : 0;
}
int dsnap_live(const char *cfg, int restore, const char *name, const char *extra, const DsLiveOps *ops, char *msg, size_t msgn)
{
    if (!restore || !extra) return ds_live1(cfg, restore, name, extra, ops, msg, msgn);
    /* restore with keep: the current state as snapshot "extra" first,
     * as a take of its own (the list read again for the restore) */
    DsVm vm;
    int known = ds_vm_load(&vm, cfg) && vm.have && dsnap_find(&vm.t, name);
    ds_vm_free(&vm);
    if (!known) {
        snprintf(msg, msgn, "snapshot: no snapshot named \"%s\" (vslop -snapshot VM list shows them)", name);
        return 0;
    }
    char kept[300];
    int r = ds_live1(cfg, 0, extra, NULL, ops, msg, msgn);
    if (r <= 0) return r;
    snprintf(kept, sizeof kept, "%s", msg);
    r = ds_live1(cfg, 1, name, NULL, ops, msg, msgn);
    if (!r) {   /* the kept state stays a snapshot: say so */
        size_t k = strlen(msg);
        snprintf(msg + k, msgn - k, " (the current state was kept first: %s)", kept);
    } else if (r > 0) {
        size_t k = strlen(msg);
        snprintf(msg + k, msgn - k, "; the state before it kept as \"%s\"", extra);
    }
    return r;
}
static int ds_live1(const char *cfg, int restore, const char *name, const char *note, const DsLiveOps *ops, char *msg, size_t msgn)
{
    DsVm vm;
    char *nt = NULL;
    int r = ds_vm_load(&vm, cfg) && ds_need_host() && ds_vm_confine(&vm) && (!note || (nt = ds_note(note)));
    if (r) {
        vm.live = ops;
        int before = vm.have && vm.t.pending;   /* refused below: an earlier one is not ours to finish */
        r = restore ? ds_restore(&vm, name) : ds_take(&vm, name, nt);
        if (!r && !before && vm.have && vm.t.pending) {   /* ours: a refusal before the commit */
            char why[sizeof ds_err];
            snprintf(why, sizeof why, "%s", ds_err);
            if (!ds_finish(&vm)) SAY("note: undoing it: %s (vslop -snapshot VM repair finishes it)\n", ds_err);
            snprintf(ds_err, sizeof ds_err, "%s", why);
        }
    }
    if (r > 0) snprintf(msg, msgn, "%s \"%s\" (disks and running state)", restore ? "restored snapshot" : "took snapshot", name);
    else {   /* one line (a control port reply): the command's line breaks become spaces */
        size_t k = 0;
        for (const char *c = ds_err; *c && k + 1 < msgn; c++) {
            if (*c == '\n') { while (c[1] == ' ') c++; if (k) msg[k++] = ' '; continue; }
            msg[k++] = *c;
        }
        if (msgn) msg[k] = 0;
    }
    free(nt);
    ds_vm_free(&vm);
    return r;
}
