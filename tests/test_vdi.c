// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_vdi.c - drives src/disk/disk_vdi.c the way vslop's disk_open()/disk_rw() do.
 *
 *   test_vdi [-s SNAPSHOT] [-n N] [-r SEED] read  DISK RAW
 *        every byte of the disk must equal RAW
 *   test_vdi [-s SNAPSHOT] [-n N] [-r SEED] write DISK MODEL
 *        N random writes (default 300; some across blocks, some into blocks
 *        never written) go to the disk and to the raw MODEL file alike, with
 *        read-backs; at the end the whole disk must equal MODEL
 *   test_vdi [-s SNAPSHOT] open DISK
 *        open it as -hda would, print what vslop decided, and exit
 *
 * DISK is a .vdi or a VirtualBox VM's .vbox; -s is vslop's -vbox-snapshot.
 * A refused image ends with vslop's message and exit status 1.
 * tests/test_vdi.sh checks single images against qemu-img; tests/test_vdi_chain.py
 * checks snapshot chains against its own reader.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "disk/disk_vdi.h"   /* -Isrc; linked with src/disk/disk_vdi.c, disk_vbox.c */
#include "disk/disk_snap.h"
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
/* Files open the way vslop.c opens them on Windows (share mode
 * FILE_SHARE_READ): a second handle to a file fails if either handle writes.
 * Emulated here so that a regression that only Windows would show fails on
 * Linux too. */
static struct { int fd; dev_t dev; ino_t ino; int rw; } hs[256];
static int win_share_ok(const char *path, int rw)
{
    struct stat st;
    if (stat(path, &st)) return 1;
    for (int i = 0; i < 256; i++)
        if (hs[i].fd > 0 && hs[i].dev == st.st_dev && hs[i].ino == st.st_ino && (rw || hs[i].rw)) return 0;
    return 1;
}
static int host_open1(HostFile *f, const char *path, int rw)
{
    if (!win_share_ok(path, rw)) return 0;
    int fd = open(path, rw ? O_RDWR : O_RDONLY);
    struct stat st;
    if (fd < 0) return 0;
    fstat(fd, &st);
    for (int i = 0; i < 256; i++)
        if (hs[i].fd <= 0) { hs[i].fd = fd; hs[i].dev = st.st_dev; hs[i].ino = st.st_ino; hs[i].rw = rw; break; }
    *f = fd;
    return 1;
}
/* VDI_TEST_REOPEN_POKE=OFF: when the image is opened for writing (the
 * reopen after the checks, disk_vdi.c), the u32 at OFF grows by 512 first:
 * a header changed in between must be refused whichever field it is (AUD-25). */
static void reopen_poke(const char *path, int rw)
{
    const char *e = getenv("VDI_TEST_REOPEN_POKE");
    if (!e || !rw) return;
    int fd = open(path, O_RDWR);
    uint8_t v[4];
    off_t off = (off_t)strtoul(e, NULL, 0);
    if (fd < 0 || pread(fd, v, 4, off) != 4) die("poke: cannot read %s", path);
    vdi_put32(v, vdi_get32(v) + 512);
    if (pwrite(fd, v, 4, off) != 4) die("poke: cannot write %s", path);
    close(fd);
}
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    reopen_poke(path, rw);
    if (host_open1(f, path, rw)) return 1;
    if (rw && host_open1(f, path, 0)) { *ro = 1; return 1; }
    return 0;
}
void host_close(HostFile f)
{
    for (int i = 0; i < 256; i++) if (hs[i].fd == f) hs[i].fd = 0;
    close(f);
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_path_exists(const char *path) { struct stat st; return stat(path, &st) == 0; }   /* disk_snap.c: snapshots.cfg */
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return pread(f, buf, n, (off_t)off) == (ssize_t)n; }
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { return pwrite(f, buf, n, (off_t)off) == (ssize_t)n; }
#include "stub_host_disk.h"   /* host_punch, host_io_error, ... (src/core/base.h) */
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

/* the platform's real paths, as host_posix.c gives them (links out of a folder, AUD-03) */
static int t_canon(const char *p, char *out, size_t n)
{
    char *r = realpath(p, NULL);
    int ok = r && strlen(r) < n;
    if (ok) memcpy(out, r, strlen(r) + 1);
    free(r);
    return ok;
}
static const DsnapHost t_host = { NULL, NULL, NULL, NULL, t_canon, NULL, NULL, NULL };

static uint64_t rng = 0x9E3779B97F4A7C15ULL;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static uint8_t a[3 << 20], b[3 << 20];

static void compare_all(Disk *d, int raw, uint64_t size)
{
    for (uint64_t off = 0; off < size; off += sizeof a) {
        uint32_t n = size - off < sizeof a ? (uint32_t)(size - off) : (uint32_t)sizeof a;
        if (!vdi_rw(d, off, a, n, 0) || !host_pread(raw, off, b, n)) die("read failed at %llu", (unsigned long long)off);
        if (memcmp(a, b, n)) {
            uint32_t k = 0;
            while (a[k] == b[k]) k++;
            die("contents differ at byte %llu", (unsigned long long)(off + k));
        }
    }
}

int main(int argc, char **argv)
{
    int i = 1, nwr = 300;
    dsnap_host = &t_host;
    for (; i + 1 < argc && argv[i][0] == '-'; i += 2) {
        if (!strcmp(argv[i], "-s")) vdi_snapshot = argv[i + 1];
        else if (!strcmp(argv[i], "-n")) nwr = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-r")) rng ^= strtoull(argv[i + 1], NULL, 0) * 0x2545F4914F6CDD1DULL;
        else break;
    }
    {   /* AUD-25: the file's byte order, whatever the host's */
        uint8_t le[4];
        vdi_put32(le, 0x11223344u);
        if (le[0] != 0x44 || le[1] != 0x33 || le[2] != 0x22 || le[3] != 0x11 || vdi_get32(le) != 0x11223344u) die("vdi_put32/vdi_get32 not little-endian");
        uint32_t m[2];
        memcpy(&m[0], le, 4); memcpy(&m[1], le, 4);
        vdi_map_swap(m, 2);
        if (m[0] != 0x11223344u || m[1] != 0x11223344u) die("vdi_map_swap: file order not turned into values");
    }
    if (argc - i < 2) die("usage: test_vdi [-s SNAPSHOT] [-n N] [-r SEED] read|write|open DISK [RAW]");
    const char *cmd = argv[i], *path = argv[i + 1];
    int wr = !strcmp(cmd, "write");
    Disk d;
    memset(&d, 0, sizeof d);
    d.ssz = 512;
    if (!vdi_open(&d, path, wr || !strcmp(cmd, "open"))) die("%s: not recognised as VDI", path);
    uint64_t size = d.nsec * 512;
    const Vdi *v = d.vdi;
    int levels = 0;
    for (const Vdi *u = v; u; u = u->parent) levels += !u->mem;
    printf("%s: %llu bytes, %d image(s), %s\n", path, (unsigned long long)size, levels,
           v->mem ? "writes in memory" : d.ro ? "read-only" : "writes to the file");
    if (!strcmp(cmd, "open")) return 0;
    if (argc - i < 3) die("%s needs a raw file", cmd);
    int raw = open(argv[i + 2], wr ? O_RDWR : O_RDONLY);
    if (raw < 0) die("cannot open %s", argv[i + 2]);
    if (size != host_size(raw)) die("size %llu, raw file %llu", (unsigned long long)size, (unsigned long long)host_size(raw));
    if (!wr) {
        compare_all(&d, raw, size);
        printf("read %llu KB, identical\n", (unsigned long long)(size >> 10));
        return 0;
    }
    if (d.ro) die("%s: opened read-only", path);
    uint32_t maxs = d.nsec < 2048 ? (uint32_t)d.nsec : 2048;
    for (int k = 0; k < nwr; k++) {
        uint32_t n = (uint32_t)(1 + rnd() % maxs) * 512;   /* up to 1 MB: often crosses a block */
        if (rnd() % 3 == 0) n = (uint32_t)(1 + rnd() % 8) * 512;   /* and small ones */
        uint64_t off = (rnd() % (d.nsec - n / 512 + 1)) * 512;
        for (uint32_t j = 0; j < n; j++) a[j] = (uint8_t)rnd();
        if (!vdi_rw(&d, off, a, n, 1) || !host_pwrite(raw, off, a, n)) die("write failed");
        uint32_t rn = d.nsec < 64 ? (uint32_t)d.nsec : 64;
        uint64_t roff = (rnd() % (d.nsec - rn + 1)) * 512;    /* and read back somewhere */
        if (!vdi_rw(&d, roff, a, rn * 512, 0) || !host_pread(raw, roff, b, rn * 512) || memcmp(a, b, rn * 512))
            die("read-back differs at %llu", (unsigned long long)roff);
    }
    compare_all(&d, raw, size);
    if (v->mem) printf("%d writes, %llu KB in memory\n", nwr, (unsigned long long)(v->mem_used >> 10));
    else printf("%d writes, %u blocks allocated of %u\n", nwr, v->nalloc, v->nblocks);
    vdi_release_all();
    return 0;
}
