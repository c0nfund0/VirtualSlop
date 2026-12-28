/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * hostdisk.c - vslbench-host's side of the disk tests.
 *
 *   vslbench-host -make-disk FILE SIZE
 *       a new test disk of SIZE (16M..4T, e.g. 1G) carrying the marker
 *       the benchmark OS looks for (diskmark.h). FILE.img (or any other
 *       name): a raw image, sparse; FILE.vdi: a dynamic VirtualBox image;
 *       FILE.vmdk: a VMware descriptor with a raw FILE-flat.vmdk. An
 *       existing file is never overwritten.
 *   vslbench-host -disk-bench FILE [-cache none|host] [-t SECONDS]
 *       the guest's disk rows timed on the host itself, on a raw test disk
 *       (a .img from -make-disk, or the -flat.vmdk): the baseline for the
 *       VMs' rows. -cache none (the default) bypasses the host's file cache
 *       (Linux O_DIRECT; Windows FILE_FLAG_NO_BUFFERING |
 *       FILE_FLAG_WRITE_THROUGH), -cache host goes through it.
 *   vslbench-host ... -disk FILE  the same rows inside a full run.
 *
 * Writes go only to a file carrying the marker, and there only to the test
 * area and the fill record, as in the guest. The file's contents are
 * untrusted: the marker is checked against the file's size.
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "bench64.h"
#include "diskmark.h"

#define XFER (1u << 20)             /* the guest's sequential request size (blk.h's BLK_BUF_BYTES) */
#define AREA_MAX (1ULL << 30)       /* as disk.c */

/* ------------------------------------------------------------ files */

#ifdef _WIN32
typedef HANDLE hf;
#define HF_BAD INVALID_HANDLE_VALUE
static hf hf_create(const char *p)
{
    return CreateFileA(p, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
}
static hf hf_open(const char *p, int direct)
{
    DWORD fl = FILE_ATTRIBUTE_NORMAL | (direct ? FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH : 0);
    return CreateFileA(p, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING, fl, NULL);
}
static int hf_io(hf f, int write, uint64_t off, void *b, uint32_t n)
{
    OVERLAPPED o;
    memset(&o, 0, sizeof o);
    o.Offset = (DWORD)off; o.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    BOOL ok = write ? WriteFile(f, b, n, &got, &o) : ReadFile(f, b, n, &got, &o);
    return ok && got == n ? 0 : -1;
}
static int hf_size(hf f, uint64_t *sz) { LARGE_INTEGER s; if (!GetFileSizeEx(f, &s)) return -1; *sz = (uint64_t)s.QuadPart; return 0; }
static int hf_setsize(hf f, uint64_t sz)
{
    LARGE_INTEGER s;
    s.QuadPart = (LONGLONG)sz;
    return SetFilePointerEx(f, s, NULL, FILE_BEGIN) && SetEndOfFile(f) ? 0 : -1;
}
static int hf_flush(hf f) { return FlushFileBuffers(f) ? 0 : -1; }
static void hf_close(hf f) { CloseHandle(f); }
static void hf_remove(const char *p) { DeleteFileA(p); }
static void *abuf(size_t n) { return VirtualAlloc(NULL, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
static unsigned long my_pid(void) { return (unsigned long)GetCurrentProcessId(); }
#else
typedef int hf;
#define HF_BAD (-1)
static hf hf_create(const char *p) { return open(p, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644); }
static hf hf_open(const char *p, int direct)
{
    return open(p, O_RDWR | O_NOFOLLOW | O_CLOEXEC | (direct ? O_DIRECT : 0));
}
static int hf_io(hf f, int write, uint64_t off, void *b, uint32_t n)
{
    ssize_t r = write ? pwrite(f, b, n, (off_t)off) : pread(f, b, n, (off_t)off);
    return r == (ssize_t)n ? 0 : -1;
}
static int hf_size(hf f, uint64_t *sz) { struct stat st; if (fstat(f, &st) || !S_ISREG(st.st_mode)) return -1; *sz = (uint64_t)st.st_size; return 0; }
static int hf_setsize(hf f, uint64_t sz) { return ftruncate(f, (off_t)sz); }
static int hf_flush(hf f) { return fdatasync(f); }
static void hf_close(hf f) { close(f); }
static void hf_remove(const char *p) { unlink(p); }
static void *abuf(size_t n) { void *p = NULL; return posix_memalign(&p, 4096, n) ? NULL : p; }
static unsigned long my_pid(void) { return (unsigned long)getpid(); }
#endif

static uint64_t new_id(void)
{
    /* an identifier, not a secret: the clock, the process and an address, mixed */
    uint64_t x = bp_ns() ^ ((uint64_t)time(NULL) << 32) ^ ((uint64_t)my_pid() << 16) ^ (uint64_t)(uintptr_t)&x;
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static int ends_ci(const char *s, const char *suf)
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

/* ------------------------------------------------------------ -make-disk */

static int make_raw(const char *path, uint64_t size, const uint8_t mark[512])
{
    hf f = hf_create(path);
    if (f == HF_BAD) { fprintf(stderr, "vslbench-host: cannot create %s (does it exist already?)\n", path); return -1; }
    int ok = !hf_io(f, 1, 0, (void *)mark, 512) && !hf_setsize(f, size) && !hf_flush(f);
    hf_close(f);
    if (!ok) { fprintf(stderr, "vslbench-host: cannot write %s\n", path); hf_remove(path); return -1; }
    return 0;
}

static void uuid4(uint8_t u[16])
{
    uint64_t a = new_id(), b = new_id() ^ 0xA5A5A5A55A5A5A5AULL;
    dm_put64(u, a); dm_put64(u + 8, b);
    u[7] = (uint8_t)((u[7] & 0x0F) | 0x40);
    u[8] = (uint8_t)((u[8] & 0x3F) | 0x80);
}

/* a dynamic VDI (1 MB blocks) with block 0 allocated, holding the marker */
static int make_vdi(const char *path, uint64_t size, const uint8_t mark[512])
{
    const uint32_t bsize = 1u << 20;
    uint64_t nb = size / bsize;
    if (nb > (16u << 20)) { fprintf(stderr, "vslbench-host: too large for a VDI image\n"); return -1; }
    uint32_t off_map = 0x200, off_data = (uint32_t)((off_map + nb * 4 + 511) & ~511ULL);
    size_t total = (size_t)off_data + bsize;
    uint8_t *b = calloc(1, total);
    if (!b) { fprintf(stderr, "vslbench-host: out of memory\n"); return -1; }
    static const char text[] = "<<< Oracle VM VirtualBox Disk Image >>>\n";
    memcpy(b, text, sizeof text - 1);
    dm_put32(b + 0x40, 0xBEDA107Fu);
    dm_put32(b + 0x44, 0x00010001u);
    dm_put32(b + 0x48, 0x190);
    dm_put32(b + 0x4C, 1);                                       /* dynamic */
    dm_put32(b + 0x154, off_map);
    dm_put32(b + 0x158, off_data);
    dm_put32(b + 0x168, 512);
    dm_put64(b + 0x170, size);
    dm_put32(b + 0x178, bsize);
    dm_put32(b + 0x180, (uint32_t)nb);
    dm_put32(b + 0x184, 1);                                      /* block 0 allocated */
    uuid4(b + 0x188);
    uuid4(b + 0x198);
    dm_put32(b + 0x1D4, 512);
    dm_put32(b + off_map, 0);
    memset(b + off_map + 4, 0xFF, (size_t)(nb - 1) * 4);          /* the rest: not allocated (zeros) */
    memcpy(b + off_data, mark, 512);
    hf f = hf_create(path);
    if (f == HF_BAD) { free(b); fprintf(stderr, "vslbench-host: cannot create %s (does it exist already?)\n", path); return -1; }
    int ok = !hf_io(f, 1, 0, b, (uint32_t)total) && !hf_flush(f);
    hf_close(f);
    free(b);
    if (!ok) { fprintf(stderr, "vslbench-host: cannot write %s\n", path); hf_remove(path); return -1; }
    return 0;
}

/* a monolithicFlat VMDK: the descriptor FILE and the raw extent FILE-flat.vmdk next to it */
static int make_vmdk(const char *path, uint64_t size, const uint8_t mark[512])
{
    size_t n = strlen(path);
    char flat[4096];
    if (n < 5 || n + 6 > sizeof flat) { fprintf(stderr, "vslbench-host: path too long\n"); return -1; }
    snprintf(flat, sizeof flat, "%.*s-flat.vmdk", (int)(n - 5), path);
    const char *base = flat + strlen(flat);
    while (base > flat && base[-1] != '/' && base[-1] != '\\') base--;
    for (const char *c = base; *c; c++)
        if (*c == '"' || (unsigned char)*c < 0x20) { fprintf(stderr, "vslbench-host: unusual characters in the name\n"); return -1; }
    if (make_raw(flat, size, mark)) return -1;
    uint64_t sec = size / 512, cyl = sec / (16 * 63);
    if (cyl > 16383) cyl = 16383;
    char d[8192];
    int k = snprintf(d, sizeof d,
        "# Disk DescriptorFile\nversion=1\nCID=%08x\nparentCID=ffffffff\ncreateType=\"monolithicFlat\"\n\n"
        "# Extent description\nRW %llu FLAT \"%s\" 0\n\n# The Disk Data Base\n#DDB\n\n"
        "ddb.virtualHWVersion = \"4\"\nddb.geometry.cylinders = \"%llu\"\nddb.geometry.heads = \"16\"\n"
        "ddb.geometry.sectors = \"63\"\nddb.adapterType = \"lsilogic\"\n",
        (unsigned)new_id(), (unsigned long long)sec, base, (unsigned long long)cyl);
    hf f = hf_create(path);
    int ok = f != HF_BAD && k > 0 && k < (int)sizeof d && !hf_io(f, 1, 0, d, (uint32_t)k) && !hf_flush(f);
    if (f != HF_BAD) hf_close(f);
    if (!ok) {
        fprintf(stderr, "vslbench-host: cannot create %s (does it exist already?)\n", path);
        if (f != HF_BAD) hf_remove(path);
        hf_remove(flat);
        return -1;
    }
    printf("%s: the raw data is in %s\n", path, flat);
    return 0;
}

int disk_make_main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "usage: vslbench-host -make-disk FILE SIZE   (SIZE 16M..4T, e.g. 1G; FILE .img, .vdi or .vmdk)\n"); return 2; }
    uint64_t size = dm_size_arg(argv[1]);
    if (!size) { fprintf(stderr, "vslbench-host: SIZE: 16M to 4T in whole MB, e.g. 512M, 1G\n"); return 2; }
    uint8_t mark[512];
    uint64_t id = new_id();
    if (dm_make(mark, id, size)) { fprintf(stderr, "vslbench-host: SIZE out of range\n"); return 2; }
    int r = ends_ci(argv[0], ".vdi") ? make_vdi(argv[0], size, mark)
          : ends_ci(argv[0], ".vmdk") ? make_vmdk(argv[0], size, mark)
          : make_raw(argv[0], size, mark);
    if (r) return 1;
    printf("%s: vslbench64 test disk, %llu MB, id %016llx; the benchmark overwrites everything after its first MB\n",
           argv[0], (unsigned long long)(size >> 20), (unsigned long long)id);
    return 0;
}

/* ------------------------------------------------------------ the tests */

static hf df = HF_BAD;
static struct dm_marker mk;
static uint8_t *dbuf;
static uint64_t region, fill_bytes;
static double fill_s = -1;
static int fill_was_done, dk_ok;
static char dk_why[64] = "needs -disk FILE";
static double rd4k_us;
static uint64_t rng;
static const char *cache_word;

static double na(const char *why) { snprintf(b_note, sizeof b_note, "%s", why); return B_NAV; }
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static uint64_t rnd_off(void) { return mk.area_off + (rnd() % (region / 4096)) * 4096; }

/* as disk.c's dio(): writes only to the test area and the fill record */
static int dio(int write, uint64_t off, uint32_t bytes)
{
    int in_area = off >= mk.area_off && off - mk.area_off < mk.area_len && bytes <= mk.area_len - (off - mk.area_off);
    int is_fill = off == DM_FILL_OFF && bytes == 4096;
    if (!dk_ok || !bytes || bytes > XFER || !(in_area || is_fill)) return -1;
    if (hf_io(df, write, off, dbuf, bytes)) return -1;
    return 0;
}
static int dflush(void) { return hf_flush(df); }

static void pattern(uint8_t *p, uint32_t n)
{
    uint64_t x = mk.id | 1;
    for (uint32_t i = 0; i + 8 <= n; i += 8) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; memcpy(p + i, &x, 8); }
}

static double t_rd4k(const btest *t)
{
    (void)t;
    if (!dk_ok) return na(dk_why);
    uint64_t n = 0, t0 = bp_ns(), end = t0 + (uint64_t)(b_seconds * 1e9);
    while (bp_ns() < end || n < 16) { if (dio(0, rnd_off(), 4096)) return na("read failed"); n++; }
    rd4k_us = (double)(bp_ns() - t0) / 1e3 / (double)n;
    return rd4k_us;
}
static double t_iops(const btest *t) { (void)t; if (!dk_ok) return na(dk_why); return rd4k_us > 0 ? 1e6 / rd4k_us : na("the read test failed"); }
static double t_wr4k(const btest *t)
{
    (void)t;
    if (!dk_ok) return na(dk_why);
    pattern(dbuf, 4096);
    uint64_t n = 0, t0 = bp_ns(), end = t0 + (uint64_t)(b_seconds * 1e9);
    while (bp_ns() < end || n < 8) {
        memcpy(dbuf, &n, 8);
        if (dio(1, rnd_off(), 4096)) return na("write failed");
        if (dflush()) return na("flush failed");
        n++;
    }
    return (double)(bp_ns() - t0) / 1e3 / (double)n;
}
static double seq(int write)
{
    if (!dk_ok) return na(dk_why);
    if (write) pattern(dbuf, XFER);
    uint64_t bytes = 0, off = 0, t0 = bp_ns(), end = t0 + (uint64_t)(b_seconds * 1e9);
    while (bp_ns() < end || bytes < 4ULL * XFER) {
        if (off + XFER > region) off = 0;
        if (dio(write, mk.area_off + off, XFER)) return na(write ? "write failed" : "read failed");
        if (write) dbuf[0]++;
        off += XFER; bytes += XFER;
    }
    if (write && dflush()) return na("flush failed");
    return (double)bytes / ((double)(bp_ns() - t0) / 1e9) / 1e6;
}
static double t_seq_rd(const btest *t) { (void)t; return seq(0); }
static double t_seq_wr(const btest *t) { (void)t; return seq(1); }
static double t_door(const btest *t) { (void)t; return na(dk_ok ? "guest only" : dk_why); }

/* open FILE once (as it is then used) and check its marker: 0, or -1 with dk_why */
static int disk_open(const char *path, int direct)
{
    uint64_t size = 0;
    df = hf_open(path, direct);
    if (df == HF_BAD) { snprintf(dk_why, sizeof dk_why, "cannot open it%s", direct ? " uncached (try -cache host)" : ""); return -1; }
    dbuf = abuf(XFER);
    if (!dbuf) { snprintf(dk_why, sizeof dk_why, "out of memory"); return -1; }
    /* 4 KB: what an uncached read needs at least (a test disk is 16 MB or more) */
    if (hf_size(df, &size)) { snprintf(dk_why, sizeof dk_why, "cannot read it"); return -1; }
    if (size < 4096) { snprintf(dk_why, sizeof dk_why, "too small (a .vmdk descriptor? give its -flat.vmdk)"); return -1; }
    if (hf_io(df, 0, 0, dbuf, 4096)) {
        snprintf(dk_why, sizeof dk_why, "cannot read it%s", direct ? " uncached (try -cache host)" : "");
        return -1;
    }
    const char *why;
    if (dm_parse(dbuf, size, &mk, &why)) {
        if (dm_get32(dbuf + 0x40) == 0xBEDA107Fu) why = "a VDI image: give a raw test disk (.img)";
        snprintf(dk_why, sizeof dk_why, "%s", why);
        return -1;
    }
    dk_ok = 1;
    region = mk.area_len < AREA_MAX ? mk.area_len : AREA_MAX;
    rng = bp_ns() | 1;
    /* the fill record, as in the guest */
    if (dio(0, DM_FILL_OFF, 4096)) { dk_ok = 0; snprintf(dk_why, sizeof dk_why, "reading failed%s", direct ? " (try -cache host)" : ""); return -1; }
    uint64_t done = dm_fill_parse(dbuf, &mk);
    if (done >= region) { fill_was_done = 1; return 0; }
    fprintf(stderr, "vslbench-host: writing the test area through once (%llu MB)...\n", (unsigned long long)((region - done) >> 20));
    pattern(dbuf, XFER);
    uint64_t t0 = bp_ns();
    for (uint64_t off = done; off < region; off += XFER) {
        uint32_t n = region - off < XFER ? (uint32_t)(region - off) : XFER;
        if (dio(1, mk.area_off + off, n)) { dk_ok = 0; snprintf(dk_why, sizeof dk_why, "write failed while filling"); return -1; }
    }
    if (dflush()) { dk_ok = 0; snprintf(dk_why, sizeof dk_why, "flush failed while filling"); return -1; }
    fill_s = (double)(bp_ns() - t0) / 1e9;
    fill_bytes = region - done;
    memset(dbuf, 0, 4096);
    dm_fill_make(dbuf, mk.id, region);
    if (dio(1, DM_FILL_OFF, 4096) || dflush()) { dk_ok = 0; snprintf(dk_why, sizeof dk_why, "writing the fill record failed"); return -1; }
    return 0;
}

/* the disk rows (path NULL: every row n/a "needs -disk FILE") and their
 * env lines: 0, or 1 when FILE was refused */
int disk_host_tests(const char *path, const char *cache)
{
    static const btest list[] = {
        { "disk_rd4k_qd1",   "us",   t_rd4k, 0, 0 },
        { "disk_rd4k_iops",  "IOPS", t_iops, 0, 0 },
        { "disk_wr4k_flush", "us",   t_wr4k, 0, 0 },
        { "disk_seq_rd",     "MB/s", t_seq_rd, 0, 0 },
        { "disk_seq_wr",     "MB/s", t_seq_wr, 0, 0 },
        { "disk_doorbell",   "ns",   t_door, 0, 0 },
    };
    int direct = !cache || strcmp(cache, "host");
#ifdef _WIN32
    cache_word = direct ? "none (FILE_FLAG_NO_BUFFERING|FILE_FLAG_WRITE_THROUGH)" : "host (buffered)";
#else
    cache_word = direct ? "none (O_DIRECT)" : "host (buffered)";
#endif
    if (path && disk_open(path, direct)) fprintf(stderr, "vslbench-host: %s: %s\n", path, dk_why);
    for (size_t i = 0; i < sizeof list / sizeof list[0]; i++) b_run(&list[i]);
    if (!path) return 0;
    const char *base = path + strlen(path);
    while (base > path && base[-1] != '/' && base[-1] != '\\') base--;
    if (dk_ok) {
        b_env("disk_ctrl", "host file %s", base);
        b_env("disk_cache", "%s", cache_word);
        b_env("disk_area", "%llu MB used of %llu MB at %llu MB, id %016llx", (unsigned long long)(region >> 20),
              (unsigned long long)(mk.area_len >> 20), (unsigned long long)(mk.area_off >> 20), (unsigned long long)mk.id);
        b_env("disk_req", "sequential %u KB, random 4 KB, queue depth 1, %s", XFER >> 10, "with flush");
        if (fill_was_done) b_env("disk_fill", "done by an earlier run");
        else if (fill_s >= 0) b_env("disk_fill", "%llu MB in %.2f s", (unsigned long long)(fill_bytes >> 20), fill_s);
    } else
        b_env("disk_ctrl", "none (%s)", dk_why);
    if (df != HF_BAD) { hf_close(df); df = HF_BAD; }
    return dk_ok ? 0 : 1;
}
