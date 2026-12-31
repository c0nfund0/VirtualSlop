// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_disk_grow.c - disks made larger (src/disk/disk_grow.h for a running
 * machine's, src/disk/disk_resize.h for vslop -resize) on real files, whose
 * writes are recorded, dropped or made to fail. tests/test_disk_grow.sh
 * makes the images (qemu-img) and checks the results with it again.
 *
 *   test_disk_grow new IMAGE BYTES BLOCK      an empty dynamic VHD or VHDX of ours
 *   test_disk_grow hdrlast IMAGE              ... an empty dynamic VHD, its header moved behind its table
 *   test_disk_grow fill IMAGE SRC             SRC's nonzero 64 KB pieces written to it
 *   test_disk_grow crash live|off IMAGE SRC BYTES
 *       IMAGE reads as SRC (a raw file). It is made BYTES large, every
 *       write, change of length and flush recorded; then for the file
 *       after each of them, with what was not flushed yet there in any
 *       combination (a lost write that made the file longer: length only,
 *       or neither): the image opens at its old or new size and reads as
 *       SRC, zeros behind it, and vslop -resize to BYTES finishes. IMAGE
 *       is left as the finished one. DG_LOG=FILE (live, a VHDX): FILE is
 *       the image stopped when only the log has the change.
 *   test_disk_grow fail live|off IMAGE SRC BYTES
 *       one operation, or all from it on, fails (each in turn): refused,
 *       or done; the disk in use (live) reads as before, takes writes,
 *       grows when asked again; the file opens and has it all.
 *   test_disk_grow refuse live|off IMAGE BYTES TEXT
 *       refused, with TEXT in the reason, the file's bytes unchanged.
 *   test_disk_grow states IMAGE               the refusals by the disk's state
 */
#define STUB_OWN_FILES
#include "core/base.h"
#define host_path_exists stub_path_exists_fn
#define host_punch stub_punch
#define host_truncate stub_truncate
#define host_flush stub_flush
int host_path_exists(const char *path);
int host_punch(HostFile f, uint64_t off, uint64_t n);
int host_truncate(HostFile f, uint64_t size);
int host_flush(HostFile f);
#include "control_stub.h"
#undef host_path_exists
#undef host_punch
#undef host_truncate
#undef host_flush
#include "disk/disk_chain.h"
#include "disk/disk_grow.h"
#include "disk/disk_guard.h"
#include "disk/disk_resize.h"
#include "disk/disk_vdi.h"
#include "disk/disk_vhd.h"
#include "disk/disk_vhdx.h"
#include "disk/disk_vhdx_host.h"
#include "disk/vhd_write.h"
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#ifndef SEEK_DATA   /* (Linux's; _GNU_SOURCE only) */
#define SEEK_DATA 3
#define SEEK_HOLE 4
#endif

static char where[300];   /* what is being tried, for a failure's message */
#define CHECK(cond, ...) do { if (!(cond)) { fprintf(stderr, "FAIL line %d: %s: ", __LINE__, where); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(1); } } while (0)

/* ------------------------------------------------- files, recorded and failing */
enum { OP_WRITE, OP_SIZE, OP_FLUSH };
typedef struct { int kind; uint64_t off, end; uint32_t n; uint8_t *data; } Op;   /* end: the file's length after it */
static Op ops[4096];
static int nops, recording;
static int op_count, fail_from = -1, fail_once, no_punch;
static int op_fails(void)
{
    int k = op_count++;
    if (fail_from < 0 || (fail_once ? k != fail_from : k < fail_from)) return 0;
    stub_ioerr = HOST_IO_FULL;
    return 1;
}
static void op_add(int kind, HostFile f, uint64_t off, const void *p, uint32_t n)
{
    if (!recording) return;
    CHECK(nops < (int)(sizeof ops / sizeof *ops), "more operations than the test records");
    Op *o = &ops[nops++];
    memset(o, 0, sizeof *o);
    o->kind = kind; o->off = off; o->n = n; o->end = host_size(f);
    if (n) { o->data = (uint8_t *)malloc(n); memcpy(o->data, p, n); }
}
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    int fd = open(path, (rw ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0 && rw) { fd = open(path, O_RDONLY | O_CLOEXEC); *ro = 1; }
    if (fd < 0) return 0;
    *f = fd;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return pread(f, buf, n, (off_t)off) == (ssize_t)n; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    if (op_fails()) return 0;
    if (pwrite(f, buf, n, (off_t)off) != (ssize_t)n) { stub_ioerr = HOST_IO_OTHER; return 0; }
    op_add(OP_WRITE, f, off, buf, n);
    return 1;
}
void host_close(HostFile f) { close(f); }
int host_truncate(HostFile f, uint64_t size)
{
    if (op_fails() || ftruncate(f, (off_t)size)) return 0;
    op_add(OP_SIZE, f, size, NULL, 0);
    return 1;
}
int host_flush(HostFile f)
{
    if (op_fails()) return 0;
    op_add(OP_FLUSH, f, 0, NULL, 0);
    return 1;
}
int host_punch(HostFile f, uint64_t off, uint64_t n) { return !no_punch && stub_punch(f, off, n); }   /* zeros where zeros are: not recorded */
int host_path_exists(const char *path) { struct stat st; return lstat(path, &st) == 0; }
int host_list_dir(const char *dir, int (*fn)(void *, const char *), void *ctx)
{
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    struct dirent *e;
    while ((e = readdir(dp)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && !fn(ctx, e->d_name)) break;
    closedir(dp);
    return 1;
}

/* to becomes from, holes kept */
static void copy_sparse(const char *from, const char *to)
{
    static uint8_t b[1 << 20];
    int a = open(from, O_RDONLY), o = open(to, O_RDWR | O_CREAT | O_TRUNC, 0600);
    struct stat st;
    CHECK(a >= 0 && o >= 0 && !fstat(a, &st) && !ftruncate(o, st.st_size), "copy %s", from);
    for (off_t at = 0, end; (at = lseek(a, at, SEEK_DATA)) >= 0; at = end) {
        end = lseek(a, at, SEEK_HOLE);
        for (off_t p = at; p < end; ) {
            size_t k = end - p < (off_t)sizeof b ? (size_t)(end - p) : sizeof b;
            CHECK(pread(a, b, k, p) == (ssize_t)k && pwrite(o, b, k, p) == (ssize_t)k, "copy %s", from);
            p += (off_t)k;
        }
    }
    close(a); close(o);
}
static int same_file(const char *a, const char *b)
{
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "cmp -s '%s' '%s'", a, b);
    return system(cmd) == 0;
}

/* ------------------------------------------------------------ the disk */
static uint8_t *src;          /* what the disk reads as before */
static uint64_t src_n, target;
static int all_zero = 1;      /* the grown part must be all zeros (nothing was stopped or failed) */
static void src_load(const char *path)
{
    int f = open(path, O_RDONLY);
    struct stat st;
    CHECK(f >= 0 && !fstat(f, &st), "%s", path);
    src_n = (uint64_t)st.st_size;
    src = (uint8_t *)malloc(src_n);
    CHECK(src && read(f, src, src_n) == (ssize_t)src_n, "read %s", path);
    close(f);
}
static void d_open(Disk *d, const char *path)
{
    CHECK(disk_open(d, path, 1, 512) && !d->ro, "%s does not open", path);
}
static void d_close(Disk *d)
{
    if (d->vdi) vdi_release_all();   /* (closes its files) */
    else { vhd_detach(d); vhdx_detach(d); host_close(d->h); }
    free(d->path);
    memset(d, 0, sizeof *d);
}
/* d reads as src, and zeros behind it; all: every sector, else a sample */
static void d_check(Disk *d, int all)
{
    static uint8_t b[65536];
    static const uint8_t z[65536];
    uint64_t size = d->nsec * 512;
    CHECK(size == src_n || size == target || (d->vdi && size > src_n && size < target), "size %llu", (unsigned long long)size);   /* (a VDI may take two steps) */
    uint32_t k = all ? 65536 : 4096;
    for (uint64_t o = 0; o < src_n; o += 65536) {
        CHECK(disk_rw(d, o / 512, k / 512, b, 0), "read at %llu", (unsigned long long)o);
        CHECK(!memcmp(b, src + o, k), "the data at %llu changed", (unsigned long long)o);
    }
    CHECK(disk_rw(d, (src_n - 4096) / 512, 8, b, 0) && !memcmp(b, src + src_n - 4096, 4096), "the old end changed");
    if (size == src_n) return;
    uint64_t near_end = size - src_n < (8u << 20) ? size : src_n + (8u << 20);
    for (uint64_t o = src_n; o < near_end; o += 65536) {
        CHECK(disk_rw(d, o / 512, 128, b, 0), "read at %llu", (unsigned long long)o);
        /* a fixed VHD stopped before its old footer was zeroed keeps that one sector (disk_vhd.h "Growing") */
        if (!all_zero && o == src_n && d->vhd && !d->vhd->dyn && !memcmp(b, "conectix", 8)) memset(b, 0, 512);
        CHECK(!memcmp(b, z, 65536), "no zeros at %llu", (unsigned long long)o);
    }
    for (uint64_t o = size - 65536, i = 0; i < 40 && o > src_n; i++, o = src_n + (o - src_n) / 65536 * 7 / 8 * 65536)
        CHECK(disk_rw(d, o / 512, 128, b, 0) && !memcmp(b, z, 65536), "no zeros at %llu", (unsigned long long)o);
    CHECK(!disk_rw(d, d->nsec, 1, b, 0), "a read behind the end");
}
static void path_check(const char *path, int all, uint64_t *size)
{
    Disk d;
    d_open(&d, path);
    d_check(&d, all);
    if (size) *size = d.nsec * 512;
    d_close(&d);
}
/* the image grows, as the machine does it (d open) or as -resize does */
static int grow(int live, Disk *d, const char *path, char *err, size_t errn)
{
    err[0] = 0;
    if (!live) return disk_resize(path, target, err, errn);
    uint64_t was = d->nsec;
    int ok = disk_grow_live(d, target, err, errn);
    CHECK(ok ? d->nsec == target / 512 : d->nsec == was, "nsec %llu after %d", (unsigned long long)d->nsec, ok);
    CHECK(ok || err[0], "no reason given");
    return ok;
}
/* one write of each kind of place, then read again: the disk is usable */
static void d_use(Disk *d, int seed)
{
    static uint8_t b[8192], c[8192];
    uint64_t end = d->nsec * 512, at[] = { 5 << 20, src_n - 8192, end - 8192, end / 2 / 4096 * 4096, (11 << 20) + 4096 };
    for (int round = 0; round < 2; round++)
        for (size_t i = 0; i < sizeof at / sizeof *at; i++) {
            for (size_t k = 0; k < sizeof b; k++) b[k] = (uint8_t)(seed + (int)i * 31 + (int)k * 7);
            if (!round) CHECK(disk_rw(d, at[i] / 512, 16, b, 1), "write at %llu", (unsigned long long)at[i]);
            if (!round && at[i] < src_n) memcpy(src + at[i], b, sizeof b);
            if (round && i != 1 && i != 2) CHECK(disk_rw(d, at[i] / 512, 16, c, 0) && !memcmp(b, c, sizeof b), "write at %llu lost", (unsigned long long)at[i]);
        }
}

/* ------------------------------------------------------------ crash */
/* ops[a..b) onto the file f, ops i in the epoch [a, a + m) only where
 * mask says; lost ones that made the file longer: by length only (len) */
static void ops_apply(int f, int a, int b, unsigned mask, int m, int len, int torn)
{
    for (int i = a; i < b; i++) {
        const Op *o = &ops[i];
        int lost = i - a < m && !((mask >> (i - a)) & 1);
        struct stat st;
        CHECK(!fstat(f, &st), "stat");
        if (o->kind == OP_SIZE && !lost) CHECK(!ftruncate(f, (off_t)o->off), "truncate");
        if (o->kind != OP_WRITE) continue;
        uint32_t n = lost ? 0 : torn && i == b - 1 && o->n > 512 ? o->n / 1024 * 512 : o->n;
        if (n) CHECK(pwrite(f, o->data, n, (off_t)o->off) == (ssize_t)n, "write");
        if (len && (uint64_t)st.st_size < o->off + o->n) CHECK(!ftruncate(f, (off_t)(o->off + o->n)), "extend");
    }
}
static int t_crash(int live, const char *path)
{
    char base[600], cut[600], err[600];
    snprintf(base, sizeof base, "%s.base", path);
    snprintf(cut, sizeof cut, "%s.cut.%s", path, strrchr(path, '.') + 1);   /* (the name's end matters: a fixed .vhd) */
    snprintf(where, sizeof where, "%s", path);
    copy_sparse(path, base);
    Disk d;
    if (live) { d_open(&d, path); d_check(&d, 1); }
    recording = 1;
    int ok = grow(live, &d, path, err, sizeof err);
    recording = 0;
    CHECK(ok, "not grown: %s", err);
    if (live) {
        d_check(&d, 1);
        char why[300];
        struct stat st;
        CHECK(!fstat(d.vdi ? d.vdi->h : d.h, &st), "stat");
        if (!d.vdi) CHECK(d.fsize == (uint64_t)st.st_size, "fsize %llu, the file %llu", (unsigned long long)d.fsize, (unsigned long long)st.st_size);
        CHECK(disk_reopen(&d, why, sizeof why) == 1, "reopen: %s", why);
        d_close(&d);
    }
    path_check(path, 1, NULL);
    all_zero = 0;
    int images = 0, epoch = 0;
    for (int k = 0; k <= nops; k++) {   /* stopped after k operations; base has those before the epoch */
        int m = k - epoch > 5 ? 5 : k - epoch;
        int variants = (1 << m) * 2 + (k > epoch);
        for (int v = 0; v < variants; v++) {
            int torn = v == (1 << m) * 2;
            unsigned mask = torn ? ~0u : (unsigned)v >> 1;
            if (!torn && mask == (1u << m) - 1 && (v & 1)) continue;   /* nothing lost: length does not matter */
            snprintf(where, sizeof where, "%s: stopped after operation %d of %d, mask %x%s%s", path, k, nops, mask, v & 1 ? ", lengths kept" : "", torn ? ", torn" : "");
            copy_sparse(base, cut);
            int f = open(cut, O_RDWR);
            ops_apply(f, epoch, k, mask, m, v & 1, torn);
            /* a fixed VHD's one known gap (disk_vhd.h "Growing"): its new
             * length without its new footer; -resize puts the footer there */
            uint8_t s[1024];
            int64_t n = lseek(f, 0, SEEK_END);
            int gap = !live && n == (int64_t)target + 512 && strstr(path, "fixed.vhd") && !vhdx_is_name(path) &&
                      pread(f, s, 512, n - 512) == 512 && !s[0];
            close(f);
            images++;
            /* a VHDX whose log entry is written and none of its pages: for another program to replay */
            if (live && getenv("DG_LOG") && k == nops - 3 && !v) copy_sparse(cut, getenv("DG_LOG"));
            uint64_t size;
            if (!gap) path_check(cut, 0, &size);
            if (gap || v % 3 == 0) {
                CHECK(disk_resize(cut, target, err, sizeof err), "-resize does not finish it: %s", err);
                path_check(cut, 0, &size);
                CHECK(size == target, "-resize again: %llu", (unsigned long long)size);
            }
        }
        if (k < nops && ops[k].kind == OP_FLUSH) {   /* all before it is there for good */
            int f = open(base, O_RDWR);
            ops_apply(f, epoch, k, ~0u, 0, 0, 0);
            close(f);
            epoch = k + 1;
        }
    }
    unlink(base); unlink(cut);
    printf("%s %s: %d operations, %d stops\n", live ? "live" : "off", path, nops, images);
    return 0;
}

/* ------------------------------------------------------------ fail */
static int t_fail(int live, const char *path)
{
    char work[600], err[600];
    snprintf(work, sizeof work, "%s.work.%s", path, strrchr(path, '.') + 1);
    uint8_t *keep = (uint8_t *)malloc(src_n);
    memcpy(keep, src, src_n);
    int refused = 0, total = 0;
    all_zero = 0;
    for (int n = 0; ; n++) {
        int past = 0;
        for (int once = 0; once < 2; once++) {
            snprintf(where, sizeof where, "%s: operation %d fails%s", path, n, once ? "" : " and all after it");
            memcpy(src, keep, src_n);
            copy_sparse(path, work);
            Disk d;
            if (live) { d_open(&d, work); d_use(&d, n); }
            op_count = 0; fail_from = n; fail_once = once;
            int ok = grow(live, &d, work, err, sizeof err);
            past = op_count <= n;
            fail_from = -1;
            CHECK(!past || ok, "nothing failed, yet refused: %s", err);
            total++;
            refused += !ok;
            if (live) {
                d_check_after:
                d_use(&d, n + 1);
                if (!ok) {   /* the drive works again */
                    ok = grow(1, &d, work, err, sizeof err);
                    CHECK(ok, "the second try: %s", err);
                    goto d_check_after;
                }
                d_close(&d);
                /* (writes went to the new end and middle too: only the old part is known) */
                Disk e;
                d_open(&e, work);
                static uint8_t b[65536];
                CHECK(e.nsec == target / 512, "reopened: %llu sectors", (unsigned long long)e.nsec);
                for (uint64_t o = 0; o < src_n; o += 65536)
                    CHECK(disk_rw(&e, o / 512, 128, b, 0) && !memcmp(b, src + o, 65536), "reopened: the data at %llu", (unsigned long long)o);
                d_close(&e);
            } else {
                path_check(work, 1, NULL);
                CHECK(disk_resize(work, target, err, sizeof err), "again: %s", err);
                path_check(work, 1, NULL);
            }
        }
        if (past) break;
        CHECK(n < 4000, "no end");
    }
    free(keep);
    unlink(work);
    printf("%s %s: %d failures, %d refused, none lost anything\n", live ? "live" : "off", path, total, refused);
    return 0;
}

/* ------------------------------------------------------------ refusals */
static void refuse_live(Disk *d, uint64_t bytes, const char *text)
{
    char err[600] = "";
    uint64_t was = d->nsec;
    CHECK(!disk_grow_live(d, bytes, err, sizeof err) && d->nsec == was, "grown to %llu (wanted: %s)", (unsigned long long)bytes, text);
    CHECK(strstr(err, text), "refused with \"%s\", not \"%s\"", err, text);
}
static int t_refuse(int live, const char *path, const char *text)
{
    char base[600], err[600];
    snprintf(where, sizeof where, "%s", path);
    snprintf(base, sizeof base, "%s.base", path);
    copy_sparse(path, base);
    if (live) {
        Disk d;
        d_open(&d, path);
        refuse_live(&d, target, text);
        d_close(&d);
    } else {
        CHECK(!disk_resize(path, target, err, sizeof err), "not refused");
        CHECK(strstr(err, text), "refused with \"%s\", not \"%s\"", err, text);
    }
    CHECK(same_file(path, base), "a refused resize changed the file");
    unlink(base);
    return 0;
}
static int t_states(const char *path)
{
    const uint64_t mb = 1 << 20;
    snprintf(where, sizeof where, "%s", path);
    Disk d, none;
    memset(&none, 0, sizeof none);
    refuse_live(&none, 64 * mb, "no disk");
    d_open(&d, path);
    uint64_t now = d.nsec * 512;
    refuse_live(&d, now, "never smaller");
    refuse_live(&d, now - mb, "never smaller");
    refuse_live(&d, 0, "never smaller");
    refuse_live(&d, now + mb + 512, "whole MB");
    refuse_live(&d, DRS_MAX_BYTES + mb, "16 TB");
    refuse_live(&d, UINT64_MAX - mb + 1, "16 TB");
    d.ro = 1; refuse_live(&d, now + mb, "read-only"); d.ro = 0;
    d.unlocked_io = 1; refuse_live(&d, now + mb, "busy"); d.unlocked_io = 0;
    disk_hold = DG_FULL; refuse_live(&d, now + mb, "held"); disk_hold = DG_RUN;
    d.drive = 1; refuse_live(&d, now + mb, "CD"); d.drive = 0;
    Disk was = cd;
    cd = d; refuse_live(&cd, now + mb, "CD"); cd = was;
    was = fd_user;
    fd_user = d; refuse_live(&fd_user, now + mb, "floppy"); fd_user = was;
    if (!d.vdi && !d.vhd && !d.vhdx) {
        no_punch = 1; refuse_live(&d, now + mb, "sparse"); no_punch = 0;
        CHECK(host_size(d.h) == now, "the file kept a new length");
    }
    d_close(&d);
    return 0;
}

/* ------------------------------------------------------------ images of ours */
static int rd_zero(void *c, uint64_t off, void *b, uint32_t n) { (void)c; (void)off; memset(b, 0, n); return 1; }
static int wr_file(void *c, uint64_t off, const void *b, uint32_t n) { return pwrite(*(int *)c, b, n, (off_t)off) == (ssize_t)n; }
static int t_new(const char *path, uint64_t size, uint32_t block)
{
    char err[300] = "";
    int f = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600), ok;
    if (vhdx_is_name(path)) {
        uint8_t *b = NULL;
        size_t n = 0;
        ok = vhdx_build(size, block, host_random, &b, &n, err, sizeof err) && wr_file(&f, 0, b, (uint32_t)n);
        free(b);
    } else {
        VhdWriteJob j;
        memset(&j, 0, sizeof j);
        j.size = size; j.id[0] = 7; j.rd = rd_zero; j.wr = wr_file; j.wr_ctx = &f;
        ok = vhd_write_dynamic(&j, NULL, err, sizeof err);
    }
    CHECK(ok, "new %s: %s", path, err);
    close(f);
    return 0;
}
static int t_hdrlast(const char *path)
{
    uint8_t b[2048];   /* the copy, the header, a table of one sector: copy, table, header */
    int f = open(path, O_RDWR);
    CHECK(f >= 0 && pread(f, b, sizeof b, 0) == sizeof b && !memcmp(b + 512, "cxsparse", 8), "%s", path);
    b[512 + 16 + 6] = 2; b[512 + 16 + 7] = 0;      /* table at 512 */
    b[16 + 6] = 4; b[16 + 7] = 0;                  /* header at 1024 */
    uint8_t *part[2] = { b, b + 512 };
    const int len[2] = { 512, 1024 }, at[2] = { 64, 36 };
    for (int i = 0; i < 2; i++) {
        uint32_t s = 0;
        memset(part[i] + at[i], 0, 4);
        for (int k = 0; k < len[i]; k++) s += part[i][k];
        for (int k = 0; k < 4; k++) part[i][at[i] + k] = (uint8_t)(~s >> (24 - 8 * k));
    }
    CHECK(pwrite(f, b, 512, 0) == 512 && pwrite(f, b + 1536, 512, 512) == 512 && pwrite(f, b + 512, 1024, 1024) == 1024 &&
          pwrite(f, b, 512, 2048) == 512 && !ftruncate(f, 2560), "write %s", path);
    close(f);
    return 0;
}
static int t_fill(const char *path)
{
    static const uint8_t z[65536];
    Disk d;
    d_open(&d, path);
    for (uint64_t o = 0; o < src_n; o += 65536)
        if (memcmp(src + o, z, 65536)) CHECK(disk_rw(&d, o / 512, 128, src + o, 1), "fill at %llu", (unsigned long long)o);
    d_close(&d);
    return 0;
}

int main(int argc, char **argv)
{
    const char *cmd = argc > 2 ? argv[1] : "";
    if (!strcmp(cmd, "hdrlast")) return t_hdrlast(argv[2]);
    if (!strcmp(cmd, "states")) return t_states(argv[2]);
    if (!strcmp(cmd, "new") && argc == 5) return t_new(argv[2], strtoull(argv[3], NULL, 0), (uint32_t)strtoul(argv[4], NULL, 0));
    if (!strcmp(cmd, "fill") && argc == 4) { src_load(argv[3]); return t_fill(argv[2]); }
    if (argc != 6) { fprintf(stderr, "usage: see the top of tests/test_disk_grow.c\n"); return 2; }
    int live = !strcmp(argv[2], "live");
    if (!strcmp(cmd, "refuse")) { target = strtoull(argv[4], NULL, 0); return t_refuse(live, argv[3], argv[5]); }
    src_load(argv[4]);
    target = strtoull(argv[5], NULL, 0);
    return !strcmp(cmd, "crash") ? t_crash(live, argv[3]) : t_fail(live, argv[3]);
}
