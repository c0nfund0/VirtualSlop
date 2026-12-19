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
 *        the file the VM's first disk runs on now (dsnap_cfg_apply())
 *   test_disk_snap read VM MODEL
 *        the VM's first disk, opened as vslop opens it, equals MODEL
 *   test_disk_snap write VM MODEL [SEED]
 *        random writes (across 1 MB blocks, small ones) and TRIMs of whole
 *        blocks to the disk and to the raw MODEL alike, then compared
 *   test_disk_snap open PATH
 *        open PATH as -hda opens it: "memory" (the guest's writes kept in
 *        memory) or "file"
 *   test_disk_snap tree FILE
 *        parse a snapshots.cfg: "ok" or the error (exit status 1)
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
#include "core/vslop_config.h"

void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "vslop: ");
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
int g_rtc_utc = 1;
uint64_t g_disk_reserve = 0;

/* crash injection: every change to a file counts */
static long crash_at = -1, changes;
static void change(void)
{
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
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { change(); return pwrite(f, buf, n, (off_t)off) == (ssize_t)n; }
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
int host_save_pieces(const char *path, const HostPiece *v, int nv)
{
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
static const DsnapHost t_host = { t_mkdir, t_remove, t_ro, t_stamp, t_canon };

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
    for (int i = 0; i + 1 < cnt; i++)
        if (!strcmp(o[i], "-hda") || !strcmp(o[i], "-drive")) { argv[1] = o[i]; argv[2] = o[i + 1]; break; }
    if (!argv[1]) die("%s: no disk", cfg);
    dsnap_cfg_apply(cfg, 3, argv);
    const char *v = argv[2], *fe = strstr(v, "file=");
    return (char *)(strcmp(argv[1], "-hda") && fe ? fe + 5 : v);
}

static void open_disk(Disk *d, const char *path, int rw)
{
    memset(d, 0, sizeof *d);
    d->ssz = 512;
    if (vdi_open(d, path, rw)) return;
    int ro = 0;
    if (!host_open(&d->h, path, rw, &ro) || (rw && ro)) die("cannot open %s", path);
    d->nsec = host_size(d->h) / 512;
}
static int disk_io(Disk *d, uint64_t off, uint8_t *p, uint32_t n, int wr)
{
    if (d->vdi) return vdi_rw(d, off, p, n, wr);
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

int main(int argc, char **argv)
{
    dsnap_host = &t_host;
    int i = 1;
    if (i + 1 < argc && !strcmp(argv[i], "-crash")) { crash_at = atol(argv[i + 1]); i += 2; }
    if (argc - i < 2) die("usage: see tests/test_disk_snap.c");
    const char *cmd = argv[i];
    if (!strcmp(cmd, "snap")) {
        int rc = dsnap_main(argc - i - 1, argv + i + 1);
        if (crash_at == 0) printf("changes: %ld\n", changes);
        return rc;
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
    if (!strcmp(cmd, "current")) { printf("%s\n", current(argv[i + 1])); return 0; }
    if (!strcmp(cmd, "open")) {   /* PATH as -hda PATH: where the guest's writes go */
        Disk d;
        open_disk(&d, argv[i + 1], 1);
        printf("%s\n", d.vdi && d.vdi->mem ? "memory" : "file");
        return 0;
    }
    if (argc - i < 3) die("%s needs VM and MODEL", cmd);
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
