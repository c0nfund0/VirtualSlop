// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * test_vdi.c - checks src/disk_vdi.h against images made by qemu-img.
 *
 *   test_vdi read  IMAGE.vdi RAW    every byte of the VDI must equal RAW
 *   test_vdi write IMAGE.vdi MODEL  random writes (some across blocks, some
 *                                   into blocks never written) go to the VDI
 *                                   and to the raw MODEL file alike
 *
 * tests/test_vdi.sh then converts the written VDI back with qemu-img and
 * compares it with MODEL, and runs "qemu-img check" on it.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef int HostFile;
static void die(const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    exit(1);
}
static uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
static int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n) { return pread(f, buf, n, (off_t)off) == (ssize_t)n; }
static int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n) { return pwrite(f, buf, n, (off_t)off) == (ssize_t)n; }

/* the part of vslop_core.h's Disk that disk_vdi.h uses */
typedef struct { HostFile h; uint64_t off, nsec; uint32_t ssz; struct Vdi *vdi; } Disk;
#include "../src/disk_vdi.h"

static uint64_t rng = 0x9E3779B97F4A7C15ULL;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

int main(int argc, char **argv)
{
    if (argc != 4) die("usage: test_vdi read|write IMAGE.vdi RAW");
    int wr = !strcmp(argv[1], "write");
    Disk d;
    memset(&d, 0, sizeof d);
    d.ssz = 512;
    d.h = open(argv[2], wr ? O_RDWR : O_RDONLY);
    int raw = open(argv[3], wr ? O_RDWR : O_RDONLY);
    if (d.h < 0 || raw < 0) die("cannot open the files");
    if (!vdi_open(&d, argv[2])) die("%s: not recognised as VDI", argv[2]);
    uint64_t size = d.nsec * 512;
    if (size != host_size(raw)) die("size %llu, raw file %llu", (unsigned long long)size, (unsigned long long)host_size(raw));
    static uint8_t a[3 << 20], b[3 << 20];
    if (!wr) {
        for (uint64_t off = 0; off < size; off += sizeof a) {
            uint32_t n = size - off < sizeof a ? (uint32_t)(size - off) : (uint32_t)sizeof a;
            if (!vdi_rw(&d, off, a, n, 0) || !host_pread(raw, off, b, n)) die("read failed at %llu", (unsigned long long)off);
            if (memcmp(a, b, n)) die("contents differ near byte %llu", (unsigned long long)off);
        }
        printf("read %llu MB, identical\n", (unsigned long long)(size >> 20));
        return 0;
    }
    for (int i = 0; i < 300; i++) {
        uint32_t n = (uint32_t)(1 + rnd() % 2048) * 512;        /* up to 1 MB: often crosses a block */
        uint64_t off = (rnd() % (d.nsec - n / 512)) * 512;
        for (uint32_t k = 0; k < n; k++) a[k] = (uint8_t)rnd();
        if (!vdi_rw(&d, off, a, n, 1) || !host_pwrite(raw, off, a, n)) die("write failed");
        uint64_t roff = (rnd() % (d.nsec - 64)) * 512;          /* and read back somewhere */
        if (!vdi_rw(&d, roff, a, 64 * 512, 0) || !host_pread(raw, roff, b, 64 * 512) || memcmp(a, b, 64 * 512))
            die("read-back differs at %llu", (unsigned long long)roff);
    }
    printf("300 writes, %u blocks allocated of %u\n", d.vdi->nalloc, d.vdi->nblocks);
    return 0;
}
