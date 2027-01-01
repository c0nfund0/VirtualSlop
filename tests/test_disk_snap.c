// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_disk_snap.c - disk snapshots (src/disk/disk_snap*.c, vdi_diff.c)
 * driven the way vslop drives them, on real files, with no hypervisor.
 *
 *   test_disk_snap [-crash N] snap VM ARGS...
 *        vslop -snapshot VM ARGS...; with -crash N the process ends (exit
 *        status 99) right before its Nth change to a file (a write, a file
 *        replaced, deleted or its attribute changed), as a crash would;
 *        -crash 0 prints how many changes it made ("changes: N")
 *   test_disk_snap current VM
 *        the file the VM's first disk runs on now (dsnap_cfg_apply());
 *        T_DISK=N in the environment: its Nth disk (current, read, write)
 *   test_disk_snap read VM MODEL
 *        the VM's first disk, opened as vslop opens it, equals MODEL
 *   test_disk_snap write VM MODEL [SEED]
 *        random writes (across 1 MB blocks, small ones) and TRIMs of whole
 *        blocks to the disk and to the raw MODEL alike, then compared
 *   test_disk_snap open PATH
 *        open PATH as -hda opens it: "memory" (the guest's writes kept in
 *        memory) or "file"
 *   test_disk_snap list VM
 *        the VM's snapshots as the VM window's Machine > Load snapshot
 *        lists them (dsnap_list_cfg()): "ID state|disks NAME", newest first
 *   test_disk_snap tree FILE
 *        parse a snapshots.cfg: "ok" or the error (exit status 1)
 *   VHD and VHDX chains (disk_chain.h), on files as given:
 *   test_disk_snap [-crash N] vxdiff PARENT CHILD   a new differencing image
 *   test_disk_snap vxopen PATH [rw]   open as -hda does: "ok" or "refused: ..."
 *   test_disk_snap vxread PATH MODEL  the disk (through its parents) equals MODEL
 *   test_disk_snap [-crash N] vxwrite PATH MODEL [SEED]   random writes, mirrored
 *   test_disk_snap [-crash N] vxmerge CHILD PARENT        merge child into parent
 *   test_disk_snap [-crash N] vxrelink CHILD PARENT       point child at parent
 *   test_disk_snap vxsetloc CHILD REL [LINKFROM]  write REL (any text) as the
 *        child's relative parent locator, its link LINKFROM's (or kept)
 *   test_disk_snap vxpaths TOP        the chain's files, top first
 *   test_disk_snap fill VM MODEL BLOCK BYTE
 *        the 1 MB block BLOCK of the disk and of MODEL written with BYTE
 *        (0: a block of zeros written as data)
 *   test_disk_snap trim VM MODEL BLOCK
 *        the block discarded (TRIM: zeros in the image's map), zeros in MODEL
 *
 * tests/test_disk_snap.sh runs the cases.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#include "disk/disk_vdi.h"
#include "disk/disk_snap.h"
#include "disk/vdi_diff.h"
#include "disk/disk_resize.h"
#include "disk/disk_chain.h"
#include "disk/disk_vhd.h"
#include "disk/disk_vhdx.h"
#include "disk/disk_vhdx_host.h"
#include "core/vslop_config.h"

void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "vslop: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(3);   /* not 1: the command's refusals (exit 1) must not come from die() */
}
int g_rtc_utc = 1;
uint64_t g_disk_reserve = 0;

/* crash injection: every change to a file counts */
static long crash_at = -1, changes;
static int counting = 1;   /* livesnap: only the snapshot operation's changes count */
static void change(void)
{
    if (!counting) return;
    changes++;
    if (crash_at > 0 && changes >= crash_at) { fflush(stdout); _exit(99); }
}

/* the host contract as vslop_kvm.c has it (flock: a writer is alone) */
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    int fd = open(path, rw ? O_RDWR : O_RDONLY);
    if (fd < 0 && rw) { fd = open(path, O_RDONLY); *ro = 1; }
    if (fd < 0) return 0;
    if (flock(fd, (rw && !*ro ? LOCK_EX : LOCK_SH) | LOCK_NB) < 0) { close(fd); *ro = HOST_OPEN_BUSY; return 0; }
    *f = fd;
    return 1;
}
void host_close(HostFile f) { close(f); }
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return pread(f, buf, n, (off_t)off) == (ssize_t)n; }
/* T_FAIL_WRITE=N: the Nth write fails (a drive that fills up), as a refusal, not a crash */
static long writes;
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    change();
    const char *fw = getenv("T_FAIL_WRITE");
    if (fw && ++writes == atol(fw)) return 0;
    return pwrite(f, buf, n, (off_t)off) == (ssize_t)n;
}
int host_path_exists(const char *path) { struct stat st; return stat(path, &st) == 0; }
int host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx)
{
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    struct dirent *e;
    while ((e = readdir(dp)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && !fn(ctx, e->d_name)) break;
    closedir(dp);
    return 1;
}
int host_save_pieces_ex(const char *path, const HostPiece *v, int nv, HostSaveProgress cb, void *ctx)
{
    (void)cb; (void)ctx;
    change();
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int f = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (f < 0) return 0;
    int ok = 1;
    for (int i = 0; ok && i < nv; i++) ok = write(f, v[i].p, v[i].n) == (ssize_t)v[i].n;
    close(f);
    return ok && rename(tmp, path) == 0;
}
int host_random(void *p, size_t n) { return getrandom(p, n, 0) == (ssize_t)n; }
void host_time(HostTime *t)
{
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    t->year = tm.tm_year + 1900; t->month = tm.tm_mon + 1; t->day = tm.tm_mday;
    t->hour = tm.tm_hour; t->min = tm.tm_min; t->sec = tm.tm_sec; t->dow = tm.tm_wday;
}
#include "stub_host_disk.h"   /* host_punch (real), host_free_space, host_io_error, ... */

static int t_mkdir(const char *p) { return mkdir(p, 0700) == 0 || errno == EEXIST; }
static int t_remove(const char *p) { change(); return unlink(p) == 0 || errno == ENOENT; }
static int t_ro(const char *p, int ro)
{
    struct stat st;
    if (stat(p, &st)) return 0;
    change();
    return chmod(p, ro ? st.st_mode & 07555 : (st.st_mode | 0200) & 07777) == 0;
}
static int t_stamp(const char *p, uint64_t *m)
{
    struct stat st;
    if (stat(p, &st)) return 0;
    *m = (uint64_t)st.st_mtim.tv_sec * 1000000000u + (uint64_t)st.st_mtim.tv_nsec + 1;
    return 1;
}
static int t_canon(const char *p, char *out, size_t n)
{
    char *r = realpath(p, NULL);
    int ok = r && strlen(r) < n;
    if (ok) memcpy(out, r, strlen(r) + 1);
    free(r);
    return ok;
}
static int t_replace(const char *from, const char *to) { change(); return rename(from, to) == 0; }
static const DsnapHost t_host = { t_mkdir, t_remove, t_ro, t_stamp, t_canon, NULL, NULL, t_replace };

static uint64_t rng = 0x9E3779B97F4A7C15ULL;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static uint8_t a[2 << 20], b[2 << 20];

/* the file the first disk of VM runs on now */
static char *current(const char *vm)
{
    static char cfg[4096];
    snprintf(cfg, sizeof cfg, "%s/vm.cfg", vm);
    /* the VM's first disk: from vm.cfg, as -config gives it */
    FILE *f = fopen(cfg, "rb");
    if (!f) die("no %s", cfg);
    static char buf[CFG_MAX_FILE + 2];
    size_t n = fread(buf, 1, CFG_MAX_FILE, f);
    fclose(f);
    char err[300];
    int cnt = 0;
    char **o = cfg_parse(cfg, buf, n, &cnt, err, sizeof err);
    if (!o) die("%s: %s", cfg, err);
    char *argv[4] = { "vslop", NULL, NULL, NULL };
    /* T_DISK=N: the Nth disk instead (detach-disk's cases, two disks) */
    int want = getenv("T_DISK") ? atoi(getenv("T_DISK")) : 1, seen = 0;
    for (int i = 0; i + 1 < cnt; i++)
        if ((!strcmp(o[i], "-hda") || !strcmp(o[i], "-drive")) && ++seen == want) { argv[1] = o[i]; argv[2] = o[i + 1]; break; }
    if (!argv[1]) die("%s: no disk", cfg);
    dsnap_cfg_apply(cfg, 3, argv);
    const char *v = argv[2], *fe = strstr(v, "file=");
    return (char *)(strcmp(argv[1], "-hda") && fe ? fe + 5 : v);
}

void disk_note_ids(Disk *d) { (void)d; }
/* as disk_open(): VDI, VHDX, VHD (with their parents), else raw. 1 = open; 0 = refused (err) */
static int open_disk2(Disk *d, const char *path, int rw, char *err, size_t errn)
{
    memset(d, 0, sizeof *d);
    d->ssz = 512;
    if (vdi_open(d, path, rw)) return 1;
    int ro = 0;
    if (!host_open(&d->h, path, rw, &ro) || (rw && ro)) return snprintf(err, errn, "cannot open %s", path), 0;
    d->ro = !rw;
    int k = vhdx_attach(d, path, err, errn);
    if (!k) k = vhd_attach(d, path, err, errn);
    if (k < 0) { host_close(d->h); return 0; }
    if (!k) d->nsec = host_size(d->h) / 512;
    return 1;
}
static void open_disk(Disk *d, const char *path, int rw)
{
    char err[600];
    if (!open_disk2(d, path, rw, err, sizeof err)) die("%s: %s", path, err);
}
static int disk_io(Disk *d, uint64_t off, uint8_t *p, uint32_t n, int wr)
{
    if (d->vdi) return vdi_rw(d, off, p, n, wr);
    if (d->vhdx) return vhdx_rw(d, off, p, n, wr);
    if (d->vhd) return vhd_rw(d, off, p, n, wr);
    return wr ? host_pwrite(d->h, off, p, n) : host_pread(d->h, off, p, n);
}
static void compare(Disk *d, int model)
{
    uint64_t size = d->nsec * 512;
    if (size != host_size(model)) die("size %llu, model %llu", (unsigned long long)size, (unsigned long long)host_size(model));
    for (uint64_t off = 0; off < size; off += sizeof a) {
        uint32_t n = size - off < sizeof a ? (uint32_t)(size - off) : (uint32_t)sizeof a;
        if (!disk_io(d, off, a, n, 0) || pread(model, b, n, (off_t)off) != (ssize_t)n) die("read failed at %llu", (unsigned long long)off);
        if (memcmp(a, b, n)) { uint32_t k = 0; while (a[k] == b[k]) k++; die("contents differ at byte %llu", (unsigned long long)(off + k)); }
    }
}

/* n random writes to d, the same into model */
static void rand_writes(Disk *d, int model, int n)
{
    uint32_t maxs = d->nsec < 4096 ? (uint32_t)d->nsec : 4096;
    for (int k = 0; k < n; k++) {
        uint32_t len = (uint32_t)(1 + rnd() % maxs) * 512;
        uint64_t off = (rnd() % (d->nsec - len / 512 + 1)) * 512;
        for (uint32_t j = 0; j < len; j++) a[j] = (uint8_t)rnd();
        if (!disk_io(d, off, a, len, 1) || pwrite(model, a, len, (off_t)off) != (ssize_t)len) die("write failed");
    }
}
static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot read %s", path);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc((size_t)sz + 1);
    if (!p || fread(p, 1, (size_t)sz, f) != (size_t)sz) die("cannot read %s", path);
    fclose(f);
    *n = (size_t)sz;
    return p;
}
static void copy_file(const char *from, const char *to)
{
    size_t n;
    uint8_t *p = slurp(from, &n);
    int fd = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0600);   /* test files 0600, as vslop's own */
    FILE *f = fd < 0 ? NULL : fdopen(fd, "wb");
    if (!f || fwrite(p, 1, n, f) != n || fclose(f)) die("cannot write %s", to);
    free(p);
}
/* A new differencing image at path on the image (uuid, modify) of size. */
static void new_diff(const char *path, uint64_t size, const uint8_t *pu, const uint8_t *pm, uint8_t uuid[16])
{
    char err[300];
    if (!vdi_uuid_new(uuid) || !vdi_create_diff(path, size, pu, pm, uuid, err, sizeof err)) die("%s: %s", path, err);
}
/* live VM MODEL: vdi_push() and vdi_switch() on the running disk (0.3
 * live snapshots, disk_vdi.h) - the VM's disk, raw or a VDI without
 * snapshots, open for writing as vslop runs it. */
static int live(const char *vm, const char *mpath)
{
    char p1[4096], p2[4096], bad[4096], fz[4096], err[400];
    snprintf(p1, sizeof p1, "%s/Snapshots/live1.vdi", vm);
    snprintf(p2, sizeof p2, "%s/Snapshots/live2.vdi", vm);
    snprintf(bad, sizeof bad, "%s/Snapshots/bad.vdi", vm);
    snprintf(fz, sizeof fz, "%s.frozen", mpath);
    char dir[4096];
    snprintf(dir, sizeof dir, "%s/Snapshots", vm);
    mkdir(dir, 0700);
    char *path = current(vm);
    Disk d;
    open_disk(&d, path, 1);
    d.path = strdup(path);
    d.present = 1;   /* as disk_open() leaves it */
    int model = open(mpath, O_RDWR);
    if (model < 0) die("cannot open %s", mpath);
    rand_writes(&d, model, 40);
    /* what the new top builds on */
    uint8_t pu[16], pm[16], u1[16], u2[16], ub[16], junk[16];
    uint64_t size = d.nsec * 512;
    int raw = !d.vdi;
    if (raw) { if (!vdi_uuid_new(pu)) die("random"); memcpy(pm, pu, 16); }
    else if (!vdi_ids(d.h, pu, pm, NULL, err, sizeof err)) die("%s", err);
    /* refused: an image on another parent, a missing one; d unchanged */
    if (!vdi_uuid_new(junk)) die("random");
    new_diff(bad, size, junk, junk, ub);
    if (vdi_push(&d, bad, raw ? pu : NULL, err, sizeof err)) die("a push onto an image on another parent worked");
    printf("refused: %s\n", err);
    if (vdi_push(&d, p2, raw ? pu : NULL, err, sizeof err)) die("a push of a missing file worked");
    if (d.vdi ? d.vdi->ro : raw != !d.vdi) die("a refused push changed the disk");
    rand_writes(&d, model, 10);
    compare(&d, model);
    /* the push */
    new_diff(p1, size, pu, pm, u1);
    size_t fn;
    uint8_t *frozen = slurp(path, &fn);
    copy_file(mpath, fz);
    if (!vdi_push(&d, p1, raw ? pu : NULL, err, sizeof err)) die("push: %s", err);
    Vdi *base = d.vdi->parent;
    if (!base || strcmp(d.path, p1)) die("the disk is not on the new top");
    compare(&d, model);
    rand_writes(&d, model, 60);
    compare(&d, model);
    size_t fn2;
    uint8_t *after = slurp(path, &fn2);
    if (fn2 != fn || memcmp(frozen, after, fn)) die("the frozen image changed after the push");
    printf("push: reads as before, writes go to the new top, %s unchanged\n", path);
    /* a switch to another chain on the frozen image (a restore) */
    new_diff(p2, size, pu, pm, u2);
    DsImage i0, i1, *ims[2] = { &i0, &i1 };
    memset(&i0, 0, sizeof i0); memset(&i1, 0, sizeof i1);
    memcpy(i0.uuid, u2, 16); memcpy(i1.uuid, pu, 16);
    i1.raw = raw; i1.size = raw ? fn : 0;
    const char *ps[2] = { p2, path };
    DsImage wrong = i0, *wims[2] = { &wrong, &i1 };
    memcpy(wrong.uuid, ub, 16);
    if (vdi_switch(&d, ps, (const DsImage *const *)wims, 2, err, sizeof err)) die("a switch to the wrong image worked");
    printf("refused: %s\n", err);
    const char *wps[2] = { bad, path };
    memcpy(wrong.uuid, ub, 16);
    if (vdi_switch(&d, wps, (const DsImage *const *)wims, 2, err, sizeof err)) die("a switch to an image on another parent worked");
    printf("refused: %s\n", err);
    if (strcmp(d.path, p1) || d.vdi->parent != base) die("a refused switch changed the disk");
    compare(&d, model);
    if (!vdi_switch(&d, ps, (const DsImage *const *)ims, 2, err, sizeof err)) die("switch: %s", err);
    if (strcmp(d.path, p2) || d.vdi->parent != base) die("the switch did not keep the base open as it was");
    char fz2[4200];   /* the frozen state, then what the guest writes after the switch */
    snprintf(fz2, sizeof fz2, "%s.2", fz);
    copy_file(fz, fz2);
    int fzm = open(fz2, O_RDWR);
    if (fzm < 0) die("%s", fz2);
    compare(&d, fzm);
    HostFile h;
    int ro = 0;
    if (!host_open(&h, p1, 1, &ro) || ro) die("%s is still open after the switch", p1);
    host_close(h);
    rand_writes(&d, fzm, 40);
    compare(&d, fzm);
    uint8_t *again = slurp(path, &fn2);
    if (fn2 != fn || memcmp(frozen, again, fn)) die("the frozen image changed after the switch");
    printf("switch: reads as the frozen image, writes go to the new top, the old top closed\n");
    /* another branch, two levels deep: push live3 on live2, then switch to
     * live4 on live1 (closed since the first switch) - the base is shared,
     * live1 opened again, live2 and live3 closed */
    char p3[4096], p4[4096];
    snprintf(p3, sizeof p3, "%s/Snapshots/live3.vdi", vm);
    snprintf(p4, sizeof p4, "%s/Snapshots/live4.vdi", vm);
    uint8_t u3[16], u4[16], m2[16], m1[16], x[16];
    if (!vdi_ids(d.h, x, m2, NULL, err, sizeof err)) die("%s", err);
    new_diff(p3, size, u2, m2, u3);
    if (!vdi_push(&d, p3, NULL, err, sizeof err)) die("push on live2: %s", err);
    rand_writes(&d, fzm, 20);
    if (!host_open(&h, p1, 0, &ro) || !vdi_ids(h, x, m1, NULL, err, sizeof err)) die("live1: %s", err);
    host_close(h);
    new_diff(p4, size, u1, m1, u4);
    DsImage j0, j1, *jms[3] = { &j0, &j1, &i1 };
    memset(&j0, 0, sizeof j0); memset(&j1, 0, sizeof j1);
    memcpy(j0.uuid, u4, 16); memcpy(j1.uuid, u1, 16);
    const char *qs[3] = { p4, p1, path };
    if (!vdi_switch(&d, qs, (const DsImage *const *)jms, 3, err, sizeof err)) die("switch to live1's branch: %s", err);
    if (strcmp(d.path, p4) || !d.vdi->parent || d.vdi->parent->parent != base) die("the second switch did not keep the base");
    compare(&d, model);
    for (int k = 0; k < 2; k++) {
        if (!host_open(&h, k ? p3 : p2, 1, &ro) || ro) die("%s is still open after the second switch", k ? p3 : p2);
        host_close(h);
    }
    rand_writes(&d, model, 20);
    compare(&d, model);
    printf("switch: to another branch (live1), its writes back, live2 and live3 closed\n");
    if (!raw) {   /* the files as a chain the ordinary way (vdi_open() finds the parents by their UUIDs) */
        remove(bad); remove(p2); remove(p3);
        vdi_release_all();
        Disk e;
        open_disk(&e, p4, 0);
        compare(&e, model);
        printf("reopened: %s reads as written\n", p4);
    }
    free(frozen); free(after); free(again);
    return 0;
}

/* livesnap VM MODEL take|restore NAME [SEED]: the VM "runs" on its current
 * disk (raw or VDI, as -config opens it); 40 writes, then dsnap_live()
 * with a stand-in machine state, then 40 more writes - a restore first
 * makes MODEL the snapshot's (MODEL.NAME, saved by its take). With
 * -crash N the process dies at the snapshot operation's Nth file change. */
static int st_checked, st_applied;
static uint8_t st_want[4 + sizeof(DsStateLink)];
static int st_save(void *ctx, const char *path, const DsStateLink *l, char *err, size_t errn)
{
    (void)ctx;
    uint8_t b[sizeof st_want];
    memcpy(b, "VSNP", 4); memcpy(b + 4, l, sizeof *l);
    if (!host_save_file(path, b, sizeof b)) { snprintf(err, errn, "cannot write the state"); return 0; }
    return 1;
}
static int st_check(void *ctx, const char *path, const DsStateLink *l, char *err, size_t errn)
{
    (void)ctx;
    size_t n;
    FILE *f = fopen(path, "rb");
    if (!f) { snprintf(err, errn, "no state file"); return 0; }
    fclose(f);
    uint8_t *p = slurp(path, &n);
    memcpy(st_want, "VSNP", 4); memcpy(st_want + 4, l, sizeof *l);
    int ok = n == sizeof st_want && !memcmp(p, st_want, n);
    free(p);
    if (!ok) { snprintf(err, errn, "the state file is not this snapshot's"); return 0; }
    st_checked = 1;
    return 1;
}
/* ST_APPLY_FAIL set: the machine refuses its state after the disks switched
 * (a CPU refusing it, as WHP did with -hyperv). */
static int st_apply(void *ctx, char *err, size_t errn)
{
    (void)ctx;
    if (getenv("ST_APPLY_FAIL")) { snprintf(err, errn, "a CPU refused its state (stand-in)"); return 0; }
    st_applied = st_checked;
    return 1;
}
static int livesnap(int argc, char **argv)
{
    const char *vm = argv[0], *mpath = argv[1], *op = argv[2], *name = argv[3];
    if (argc > 4) rng ^= strtoull(argv[4], NULL, 0) * 0x2545F4914F6CDD1DULL;
    char cfg[4096], keep[4200];
    snprintf(cfg, sizeof cfg, "%s/vm.cfg", vm);
    snprintf(keep, sizeof keep, "%s.%s", mpath, name);
    char *path = current(vm);
    Disk d;
    counting = 0;
    open_disk(&d, path, 1);
    d.path = strdup(path);
    d.present = 1;
    int model = open(mpath, O_RDWR);
    if (model < 0) die("cannot open %s", mpath);
    rand_writes(&d, model, 40);
    int restore = !strcmp(op, "restore");
    if (!restore) copy_file(mpath, keep);
    Disk *run[1] = { &d };
    DsLiveOps ops = { NULL, run, 1, st_save, st_check, st_apply };
    char msg[1200];
    counting = 1;
    int r = dsnap_live(cfg, restore, name, NULL, &ops, msg, sizeof msg);
    counting = 0;
    printf("%s: %d: %s\n", op, r, msg);
    if (r < 0 && restore && getenv("ST_APPLY_FAIL")) {   /* the disks are the snapshot's all the same */
        close(model);
        model = open(keep, O_RDWR);
        if (model < 0) die("cannot open %s", keep);
        compare(&d, model);
        return 3;
    }
    if (r <= 0) { compare(&d, model); return r < 0 ? 3 : 2; }   /* refused: the disk as it was */
    if (restore) {
        if (!st_applied) die("restored without the state checked and applied");
        close(model);
        copy_file(keep, mpath);
        model = open(mpath, O_RDWR);
        if (model < 0) die("cannot open %s", mpath);
    }
    compare(&d, model);
    rand_writes(&d, model, 40);
    compare(&d, model);
    if (crash_at == 0) printf("changes: %ld\n", changes);
    return 0;
}

/* the VHD and VHDX chain commands (see the top) */
static int vxcmd(const char *cmd, int argc, char **argv)
{
    char err[600];
    HostFile h, p;
    int ro = 0;
    if (!strcmp(cmd, "vxdiff") && argc >= 2) {
        if (!host_open(&p, argv[0], 0, &ro)) die("cannot open %s", argv[0]);
        uint8_t u[16];
        if (!vdi_uuid_new(u)) die("random");
        if (!vxc_create_diff(argv[1], p, argv[0], u, err, sizeof err)) { printf("refused: %s\n", err); return 1; }
        host_close(p);
        if (crash_at == 0) printf("changes: %ld\n", changes);
        return 0;
    }
    if (!strcmp(cmd, "vxopen") && argc >= 1) {
        Disk d;
        int rw = argc > 1 && !strcmp(argv[1], "rw");   /* rw: a VHDX's log is replayed */
        if (!open_disk2(&d, argv[0], rw, err, sizeof err)) { printf("refused: %s\n", err); return 1; }
        printf("ok\n");
        if (d.vhdx) vhdx_detach(&d);
        return 0;
    }
    if ((!strcmp(cmd, "vxread") || !strcmp(cmd, "vxwrite")) && argc >= 2) {
        int wr = cmd[2] == 'w';
        Disk d;
        open_disk(&d, argv[0], wr);
        int model = open(argv[1], wr ? O_RDWR : O_RDONLY);
        if (model < 0) die("cannot open %s", argv[1]);
        if (wr) {
            if (argc > 2) rng ^= strtoull(argv[2], NULL, 0) * 0x2545F4914F6CDD1DULL;
            rand_writes(&d, model, 60);
            if (crash_at == 0) printf("changes: %ld\n", changes);
        }
        compare(&d, model);
        printf("read: identical\n");
        if (d.vhdx) vhdx_detach(&d);
        return 0;
    }
    if ((!strcmp(cmd, "vxmerge") || !strcmp(cmd, "vxrelink")) && argc >= 2) {
        if (!host_open(&h, argv[0], !strcmp(cmd, "vxrelink"), &ro) || ro) die("cannot open %s", argv[0]);
        if (!host_open(&p, argv[1], !strcmp(cmd, "vxmerge"), &ro) || ro) die("cannot open %s", argv[1]);
        int ok, ch = 0;
        if (!strcmp(cmd, "vxmerge")) ok = vxc_merge(h, p, argv[1], err, sizeof err);
        else ok = vxc_relink(h, argv[0], p, argv[1], 0, &ch, err, sizeof err);
        if (crash_at == 0) printf("changes: %ld\n", changes);
        if (!ok) { printf("refused: %s\n", err); return 1; }
        printf("%s\n", ch ? "relinked" : "done");
        return 0;
    }
    if (!strcmp(cmd, "vxsetloc") && argc >= 2) {   /* any text as the relative locator: hostile files */
        if (!host_open(&h, argv[0], 1, &ro) || ro) die("cannot open %s", argv[0]);
        uint8_t link[16];
        int have = 0;
        if (argc > 2) {
            uint8_t u[16];
            if (!host_open(&p, argv[2], 0, &ro) || !vxc_ids(p, u, link, NULL, err, sizeof err)) die("%s: %s", argv[2], err);
            host_close(p);
            have = 1;
        }
        int x = vxc_kind_file(h) == VXC_VHDX;
        if (x) {   /* the format alone (no parents) */
            extern int vxt_setloc_vhdx(HostFile f, const char *rel, const uint8_t *link, char *err, size_t errn);
            if (!vxt_setloc_vhdx(h, argv[1], have ? link : NULL, err, sizeof err)) { printf("refused: %s\n", err); return 1; }
        } else {
            extern int vxt_setloc_vhd(HostFile f, const char *rel, const uint8_t *link, char *err, size_t errn);
            if (!vxt_setloc_vhd(h, argv[1], have ? link : NULL, err, sizeof err)) { printf("refused: %s\n", err); return 1; }
        }
        printf("set\n");
        return 0;
    }
    if (!strcmp(cmd, "vxpaths") && argc >= 1) {
        char *paths[VXC_MAX_DEPTH + 1];
        int n = vxc_chain_paths(argv[0], paths, VXC_MAX_DEPTH + 1, err, sizeof err);
        if (n < 0) { printf("refused: %s\n", err); return 1; }
        for (int k = 0; k < n; k++) printf("%s\n", paths[k]);
        return 0;
    }
    die("unknown %s", cmd);
}
static int fx_rd(void *c, uint64_t off, void *buf, uint32_t n) { return host_pread(*(HostFile *)c, off, buf, n); }
static int fx_wr(void *c, uint64_t off, const void *buf, uint32_t n) { return host_pwrite(*(HostFile *)c, off, buf, n); }
static int fx_fl(void *c) { return host_flush(*(HostFile *)c); }
static int fx_rs(void *c, uint64_t size) { return host_truncate(*(HostFile *)c, size); }
static int fx_rnd(void *p, size_t n) { return host_random(p, n); }
int vxt_setloc_vhdx(HostFile f, const char *rel, const uint8_t *link, char *err, size_t errn)
{
    HostFile hh = f;
    VhdxIo io = { fx_rd, fx_wr, fx_fl, fx_rs, fx_rnd, host_size(f), &hh };
    Vhdx *v = vhdx_open(&io, 1, VHDX_ALLOW_PARENT | VHDX_KEEP_DATA_GUID, err, errn);
    if (!v) return 0;
    VhdxParent par;
    vhdx_parent(v, &par);
    int ok = vhdx_relink(v, link ? link : par.linkage, rel, "");
    if (!ok) snprintf(err, errn, "%s", vhdx_error(v));
    vhdx_close(v);
    return ok;
}
int vxt_setloc_vhd(HostFile f, const char *rel, const uint8_t *link, char *err, size_t errn)
{
    HostFile hh = f;
    VhdIo io = { &hh, fx_rd, fx_wr, fx_rs, host_size(f), fx_fl };
    Vhd *v = vhd_open_io2(&io, 0, VHD_ALLOW_PARENT, err, errn);
    if (!v) return 0;
    int ok = vhd_relink(v, link ? link : v->puid, v->pts, rel, "", err, errn);
    vhd_free(v);
    return ok;
}

int main(int argc, char **argv)
{
    dsnap_host = &t_host;
    int i = 1;
    if (i + 1 < argc && !strcmp(argv[i], "-crash")) { crash_at = atol(argv[i + 1]); i += 2; }
    if (argc - i < 2) die("usage: see tests/test_disk_snap.c");
    const char *cmd = argv[i];
    if (!strcmp(cmd, "cold")) {
        char *path = NULL, file[40], msg[900];
        uint32_t snap = 0;
        int r = dsnap_resume_prepare(argv[i + 1], &path, &snap, file, msg, sizeof msg);
        free(path);
        if (r != 0) die("expected a cold start: %s", msg);
        return 0;
    }
    if (!strcmp(cmd, "snap")) {
        int rc = dsnap_main(argc - i - 1, argv + i + 1);
        if (crash_at == 0) printf("changes: %ld\n", changes);
        return rc;
    }
    if (!strcmp(cmd, "resize")) {   /* vslop -resize IMAGE SIZE */
        if (argc - i < 3) die("resize needs IMAGE SIZE");
        int rc = disk_resize_main(argv[i + 1], argv[i + 2]);
        if (crash_at == 0) printf("changes: %ld\n", changes);
        return rc;
    }
    if (!strcmp(cmd, "create")) {   /* vslop -create NAME.vdi MB */
        if (argc - i < 3 || !vdi_is_name(argv[i + 1])) die("create needs NAME.vdi MB");
        char err[600];
        if (!vdi_create_blank(argv[i + 1], atoll(argv[i + 2]), err, sizeof err)) { printf("refused: %s\n", err); return 1; }
        return 0;
    }
    if (!strcmp(cmd, "list")) {
        char cfg[4096], msg[1200];
        snprintf(cfg, sizeof cfg, "%s/vm.cfg", argv[i + 1]);
        DsListed l[8];
        int n = 0, r = dsnap_list_cfg(cfg, l, 8, &n, msg, sizeof msg);
        if (r < 0) { printf("refused: %s\n", msg); return 1; }
        if (r == 0) printf("none\n");
        for (int k = 0; k < n; k++) printf("%d %s %s\n", l[k].id, l[k].state ? "state" : "disks", l[k].name);
        return 0;
    }
    if (!strcmp(cmd, "tree")) {
        FILE *f = fopen(argv[i + 1], "rb");
        static char buf[DSNAP_MAX_FILE + 2];
        size_t n = f ? fread(buf, 1, DSNAP_MAX_FILE + 1, f) : 0;
        if (f) fclose(f);
        DsTree t;
        char err[400];
        if (!dsnap_parse(buf, n, &t, err, sizeof err)) { printf("refused: %s\n", err); return 1; }
        size_t m = 0;
        char *txt = dsnap_format(&t, &m), *again = malloc(m + 1);
        memcpy(again, txt, m);
        DsTree t2;
        if (!dsnap_parse(again, m, &t2, err, sizeof err)) die("its own output does not parse: %s", err);
        size_t m2 = 0;
        char *txt2 = dsnap_format(&t2, &m2);
        if (m != m2 || memcmp(txt, txt2, m)) die("writing it twice differs");
        printf("ok: %d snapshots, %d images\n", t.nsnap, t.nimg);
        return 0;
    }
    if (!strcmp(cmd, "livesnap")) { if (argc - i < 5) die("livesnap needs VM MODEL take|restore NAME"); return livesnap(argc - i - 1, argv + i + 1); }
    if (!strcmp(cmd, "live")) { if (argc - i < 3) die("live needs VM and MODEL"); return live(argv[i + 1], argv[i + 2]); }
    if (!strcmp(cmd, "current")) { printf("%s\n", current(argv[i + 1])); return 0; }
    if (!strcmp(cmd, "open")) {   /* PATH as -hda PATH: where the guest's writes go */
        Disk d;
        open_disk(&d, argv[i + 1], 1);
        printf("%s\n", d.vdi && d.vdi->mem ? "memory" : "file");
        return 0;
    }
    if (!strncmp(cmd, "vx", 2)) return vxcmd(cmd, argc - i - 1, argv + i + 1);
    if (!strcmp(cmd, "hash")) {   /* SHA-256 of FILE (dsnap_hash_file), for known-answer tests */
        HostFile h;
        int ro = 0;
        if (!host_open(&h, argv[i + 1], 0, &ro)) die("cannot open %s", argv[i + 1]);
        uint8_t out[DSNAP_HASH_LEN];
        int ok = dsnap_hash_file(h, host_size(h), out);
        host_close(h);
        if (!ok) die("read failed");
        char hex[DSNAP_HASH_LEN * 2 + 1];
        dsnap_hash_text(out, hex);
        printf("%s\n", hex);
        return 0;
    }
    if (argc - i < 3) die("%s needs VM and MODEL", cmd);
    if (!strcmp(cmd, "fill") || !strcmp(cmd, "trim")) {   /* known data in one block */
        int fill = !strcmp(cmd, "fill");
        if (argc - i < (fill ? 5 : 4)) die("%s VM MODEL BLOCK%s", cmd, fill ? " BYTE" : "");
        char *path = current(argv[i + 1]);
        Disk d;
        open_disk(&d, path, 1);
        if (d.vdi && d.vdi->mem) die("%s: the guest's writes would go to memory", path);
        int model = open(argv[i + 2], O_RDWR);
        if (model < 0) die("cannot open %s", argv[i + 2]);
        uint64_t off = strtoull(argv[i + 3], NULL, 0) << 20, bs = 1u << 20;
        if (off + bs > d.nsec * 512) die("block past the disk");
        memset(a, fill ? atoi(argv[i + 4]) : 0, bs);
        if (fill) { if (!disk_io(&d, off, a, (uint32_t)bs, 1)) die("write failed"); }
        else if (!d.vdi) die("trim: not a VDI");
        else vdi_discard(&d, off, (uint32_t)bs);
        if (pwrite(model, a, bs, (off_t)off) != (ssize_t)bs) die("model");
        compare(&d, model);
        return 0;
    }
    int wr = !strcmp(cmd, "write");
    char *path = current(argv[i + 1]);
    Disk d;
    open_disk(&d, path, wr);
    if (wr && d.vdi && d.vdi->mem) die("%s: the guest's writes would go to memory", path);
    int model = open(argv[i + 2], wr ? O_RDWR : O_RDONLY);
    if (model < 0) die("cannot open %s", argv[i + 2]);
    if (!wr) { compare(&d, model); printf("read: identical\n"); return 0; }
    if (argc - i > 3) rng ^= strtoull(argv[i + 3], NULL, 0) * 0x2545F4914F6CDD1DULL;
    uint32_t maxs = d.nsec < 4096 ? (uint32_t)d.nsec : 4096;
    for (int k = 0; k < 120; k++) {
        uint32_t n = (uint32_t)(1 + rnd() % maxs) * 512;
        if (rnd() % 3 == 0) n = (uint32_t)(1 + rnd() % 8) * 512;
        uint64_t off = (rnd() % (d.nsec - n / 512 + 1)) * 512;
        if (d.vdi && rnd() % 8 == 0) {   /* TRIM: whole 1 MB blocks in the range read as zeros afterwards */
            vdi_discard(&d, off, n);
            uint64_t bs = d.vdi->bsize, b0 = (off + bs - 1) / bs, b1 = (off + n) / bs;
            memset(a, 0, bs);
            for (uint64_t q = b0; q < b1; q++) if (pwrite(model, a, bs, (off_t)(q * bs)) != (ssize_t)bs) die("model");
            continue;
        }
        for (uint32_t j = 0; j < n; j++) a[j] = (uint8_t)rnd();
        if (!disk_io(&d, off, a, n, 1) || pwrite(model, a, n, (off_t)off) != (ssize_t)n) die("write failed");
    }
    compare(&d, model);
    printf("write: 120 writes and TRIMs, identical\n");
    return 0;
}
