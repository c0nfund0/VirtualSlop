// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_disk_guard.c - disk safety (src/disk/disk_guard.c, -werror,
 * -disk-reserve), TRIM (ATA DATA SET MANAGEMENT) and -compact, on the real
 * machine model with a stub platform (tests/control_stub.h) and real files
 * whose writes fail when the test says so.
 *
 *   test_disk_guard DIR vdi       the VDI layer: a failed write at every
 *                                 single step of a sequence of writes and
 *                                 TRIMs (fail from there on = a crash or a
 *                                 full drive; fail once = retried), image
 *                                 reopened and checked each time; TRIM in a
 *                                 differencing image reads zeros
 *   test_disk_guard DIR ide|ahci|nvme  a guest's writes through the IDE
 *                                 controller (PIO, bus-master DMA), AHCI
 *                                 (plain DMA, NCQ) or NVMe (Write, Write
 *                                 with FUA) while the host drive is
 *                                 "full": the command is held, the machine
 *                                 pauses, `stat` says why, and the write
 *                                 completes on retry/resume with the data
 *                                 intact; the free-space floor; -werror
 *                                 report; TRIM through the controller
 *                                 (IDENTIFY words, DSM, holes in the file,
 *                                 bad ranges refused; NVMe: ONCS, Dataset
 *                                 Management deallocate)
 *                                 (0.5) the drive pulled and plugged in again:
 *                                 reads and writes held, the image opened
 *                                 again, another file at the path refused
 *   test_disk_guard DIR compact   vslop -compact on a raw image and a VDI
 */
#define STUB_OWN_FILES
#include "control_stub.h"
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ------------------------------------------------- files, with faults */
static long pw_count;          /* host_pwrite() calls so far */
static long pw_fail_at = -1;   /* this call fails ... */
static int pw_fail_on;         /* ... and (1) every later one too, until cleared */
static int pw_all_fail;        /* every write fails ("the drive is full") */
/* A pulled drive (0.5): every call on the disk's old handle fails with
 * HOST_IO_GONE for good (as Windows' handles after a removal), and no file
 * opens until it is plugged in again. */
static int drive_pulled;
static int dead_fd = -1;
static int drive_locked;      /* back, but nothing reads yet (BitLocker not unlocked) */
int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    *ro = 0;
    if (drive_pulled) return 0;
    int fd = open(path, (rw ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd < 0 && rw) { fd = open(path, O_RDONLY | O_CLOEXEC); *ro = 1; }
    if (fd < 0) return 0;
    *f = fd;
    return 1;
}
uint64_t host_size(HostFile f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{
    if (f == dead_fd || drive_locked) { stub_ioerr = HOST_IO_GONE; return 0; }
    return pread(f, buf, n, (off_t)off) == (ssize_t)n;
}
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    if (f == dead_fd) { stub_ioerr = HOST_IO_GONE; return 0; }
    long k = pw_count++;
    if (pw_all_fail || (pw_fail_at >= 0 && (k == pw_fail_at || (pw_fail_on && k > pw_fail_at)))) {
        stub_ioerr = HOST_IO_FULL;
        return 0;
    }
    if (pwrite(f, buf, n, (off_t)off) != (ssize_t)n) { stub_ioerr = HOST_IO_OTHER; return 0; }
    return 1;
}
void host_close(HostFile f) { if (f == dead_fd) dead_fd = -1; close(f); }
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

static const char *g_dir;
static char *pth(const char *name)
{
    static char b[8][512];
    static int i;
    char *p = b[i++ % 8];
    snprintf(p, 512, "%s/%s", g_dir, name);
    return p;
}
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint8_t pat(int seed, uint64_t off) { return (uint8_t)(seed * 37 + off * 13 + (off >> 9) * 7 + 1); }
static void copy_file(const char *from, const char *to)
{
    FILE *a = fopen(from, "rb"), *b = fopen(to, "wb");
    if (!a || !b) die("copy %s", from);
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, a))) fwrite(buf, 1, n, b);
    fclose(a); fclose(b);
}
static uint64_t alloc_of(const char *path) { struct stat st; return stat(path, &st) ? 0 : (uint64_t)st.st_blocks * 512; }

/* ------------------------------------------------------------ VDI files */
#define VB (1u << 20)    /* block size: VirtualBox's (and the only one qemu-img takes) */
#define VN 8u            /* blocks */
#define VSZ ((uint64_t)VB * VN)
/* type 1 (dynamic) or 4 (differencing, child of `parent_uuid`); data: every
 * block allocated with pat(seed) (NULL seed 0: none) */
static void make_vdi(const char *path, int type, const uint8_t uuid[16], const uint8_t *parent_uuid, int seed)
{
    uint8_t h[0x400];
    memset(h, 0, sizeof h);
    memcpy(h, "<<< Oracle VM VirtualBox Disk Image >>>\n", 40);
    put32(h + 0x40, 0xBEDA107Fu); put32(h + 0x44, 0x00010001u); put32(h + 0x48, 0x190); put32(h + 0x4C, (uint32_t)type);
    put32(h + 0x154, 0x200); put32(h + 0x158, 0x400);
    put32(h + 0x168, 512);   /* legacy geometry's sector size (qemu-img wants it) */
    put32(h + 0x170, (uint32_t)VSZ); put32(h + 0x174, 0);
    put32(h + 0x178, VB); put32(h + 0x17C, 0); put32(h + 0x180, VN); put32(h + 0x184, seed ? VN : 0);
    memcpy(h + 0x188, uuid, 16);
    memcpy(h + 0x198, uuid, 16); h[0x198] ^= 0x55;   /* modification UUID */
    if (parent_uuid) { memcpy(h + 0x1A8, parent_uuid, 16); memcpy(h + 0x1B8, parent_uuid, 16); h[0x1B8] ^= 0x55; }
    for (uint32_t b = 0; b < VN; b++) put32(h + 0x200 + 4 * b, seed ? b : 0xFFFFFFFFu);
    FILE *f = fopen(path, "wb");
    if (!f) die("cannot write %s", path);
    fwrite(h, 1, sizeof h, f);
    if (seed) {
        uint8_t *d = malloc(VSZ);
        for (uint64_t i = 0; i < VSZ; i++) d[i] = pat(seed, i);
        fwrite(d, 1, VSZ, f);
        free(d);
    }
    fclose(f);
}
static uint32_t vdi_nalloc_of(const char *path)
{
    int fd = open(path, O_RDONLY);
    uint32_t v = 0;
    if (fd < 0 || pread(fd, &v, 4, 0x184) != 4) v = 0xFFFFFFFFu;
    if (fd >= 0) close(fd);
    return v;
}

typedef struct { int trim; uint64_t off, len; int seed; } VOp;
static const VOp vops[] = {
    { 0, 0, VB, 1 },                      /* a new block */
    { 0, VB + 8192, 4096, 2 },            /* part of a new block */
    { 0, 4096, 4096, 3 },                 /* into an allocated block */
    { 1, 0, VB, 0 },                      /* TRIM block 0: its slot is free */
    { 0, 2 * VB, VB, 4 },                 /* takes block 0's old slot */
    { 0, 16384, 4096, 5 },                /* block 0 again: a new slot, zeros around */
    { 1, VB, VB, 0 },                     /* TRIM block 1 */
    { 0, 4 * VB - 4096, 8192, 6 },        /* across blocks 3 and 4 */
    { 1, 2 * VB, VB + 4096, 0 },          /* TRIM block 2 and part of 3 (left alone) */
    { 0, VB, 4096, 7 },                   /* block 1 after its TRIM */
};
#define NVOPS ((int)(sizeof vops / sizeof vops[0]))
/* the disk after ops [0, n) - trimmed whole blocks read as zeros; base: the
 * parent's data (NULL: zeros) */
static void vmodel(uint8_t *m, int n, const uint8_t *base)
{
    if (base) memcpy(m, base, VSZ); else memset(m, 0, VSZ);
    for (int i = 0; i < n; i++) {
        const VOp *o = &vops[i];
        if (!o->trim) { for (uint64_t k = 0; k < o->len; k++) m[o->off + k] = pat(o->seed, o->off + k); continue; }
        uint64_t b0 = (o->off + VB - 1) / VB, b1 = (o->off + o->len) / VB;
        for (uint64_t b = b0; b < b1; b++) memset(m + b * VB, 0, VB);
    }
}
static int vrun(Disk *d, const VOp *o)
{
    if (o->trim) return disk_discard(d, o->off / 512, o->len / 512);
    static uint8_t buf[2 * VB];
    for (uint64_t k = 0; k < o->len; k++) buf[k] = pat(o->seed, o->off + k);
    return disk_rw(d, o->off / 512, (uint32_t)(o->len / 512), buf, 1);
}
static int vread(Disk *d, uint8_t *out) { return disk_rw(d, 0, (uint32_t)(VSZ / 512), out, 0); }
static void vopen(Disk *d, const char *path)
{
    vdi_release_all();
    free(d->path);
    if (!disk_open(d, path, 1, 512) || !d->vdi || d->ro) die("cannot open %s", path);
}

/* The sequence with host_pwrite() call k failing: once (and the failed
 * operation retried), or from k on (then the image is reopened, as after a
 * crash or with the drive still full). */
static void vdi_faults(const char *pristine, const uint8_t *base, const char *what)
{
    static uint8_t got[VSZ], before[VSZ], after[VSZ];
    Disk d;
    memset(&d, 0, sizeof d);
    char *img = pth("work.vdi");
    /* a clean run: how many writes it takes, and that it is right */
    copy_file(pristine, img);
    vopen(&d, img);
    pw_fail_at = -1; pw_count = 0;
    for (int i = 0; i < NVOPS; i++) CHECK(vrun(&d, &vops[i]), "%s: clean run, op %d", what, i);
    long total = pw_count;
    vmodel(after, NVOPS, base);
    CHECK(vread(&d, got) && !memcmp(got, after, VSZ), "%s: clean run reads back", what);
    vopen(&d, img);
    CHECK(vread(&d, got) && !memcmp(got, after, VSZ), "%s: clean run, reopened", what);
    CHECK(vdi_nalloc_of(img) <= VN, "%s: allocated count within the disk", what);
    int bad = 0;
    for (long k = 0; k < total; k++) {
        for (int mode = 0; mode < 2; mode++) {
            copy_file(pristine, img);
            vopen(&d, img);
            pw_count = 0; pw_fail_at = k; pw_fail_on = mode;
            int failed_op = -1;
            for (int i = 0; i < NVOPS; i++) {
                long c0 = pw_count;
                int ok = vrun(&d, &vops[i]);
                int hit = c0 <= k && k < pw_count;
                if (hit && failed_op < 0) failed_op = i;
                if (!mode && hit) {   /* fail once: the device holds it and runs it again */
                    pw_fail_at = -1;
                    if (!ok || vops[i].trim) ok = vrun(&d, &vops[i]);
                    CHECK(ok, "%s: k %ld: op %d retried", what, k, i);
                }
            }
            pw_fail_at = -1;
            if (!mode) {
                bad += !(vread(&d, got) && !memcmp(got, after, VSZ));
                vopen(&d, img);
                bad += !(vread(&d, got) && !memcmp(got, after, VSZ));
                continue;
            }
            /* from k on: reopened, the disk is as after op j-1 or op j for
             * every block op j touched (failed_op = j), as after j-1 elsewhere */
            vopen(&d, img);   /* dies (abort) on an inconsistent image */
            if (failed_op < 0) { bad++; continue; }
            vmodel(before, failed_op, base);
            vmodel(after, failed_op + 1, base);
            CHECK(vread(&d, got), "%s: k %ld: reads", what, k);
            for (uint32_t b = 0; b < VN; b++) {
                int old = !memcmp(got + b * VB, before + b * VB, VB), nw = !memcmp(got + b * VB, after + b * VB, VB);
                if (!old && !nw) { bad++; fprintf(stderr, "%s: k %ld (op %d): block %u neither old nor new\n", what, k, failed_op, b); }
            }
            /* and it goes on working: the rest of the sequence, then all of it reads right */
            for (int i = failed_op; i < NVOPS; i++) bad += !vrun(&d, &vops[i]);
            vmodel(after, NVOPS, base);
            bad += !(vread(&d, got) && !memcmp(got, after, VSZ));
            vopen(&d, img);
            bad += !(vread(&d, got) && !memcmp(got, after, VSZ));
            CHECK(vdi_nalloc_of(img) <= VN, "%s: k %ld: allocated count within the disk", what, k);
        }
    }
    CHECK(!bad, "%s: %d bad outcomes over %ld fault points x 2 modes", what, bad, total);
    printf("%s: %ld host writes in the sequence, each failed once and from there on: %s\n", what, total, bad ? "BAD" : "consistent");
    vdi_release_all();
    free(d.path);
}

/* review D17: disk_rw() itself refuses a count whose byte length does not
 * fit 32 bits (it used to wrap: 2^23 + 1 sectors read 512 bytes and said
 * yes), whatever the caller checked */
static void test_rw_bounds(void)
{
    char *p = pth("bounds.raw");
    int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, 1u << 20)) die("bounds disk");
    close(fd);
    Disk d;
    memset(&d, 0, sizeof d);
    if (!disk_open(&d, p, 1, 512)) die("open bounds disk");
    d.nsec = 1ull << 40;          /* as if it were huge: only the count is wrong */
    uint8_t buf[1024];
    CHECK(!disk_rw(&d, 0, (1u << 23) + 1, buf, 0), "disk_rw: 2^23 + 1 sectors (4 GB + 512 bytes) refused, not read as 512");
    CHECK(!disk_rw(&d, 0, 1u << 23, buf, 0), "disk_rw: 2^23 sectors (4 GB) refused, not read as 0");
    CHECK(!disk_rw(&d, 0, 0xFFFFFFFFu, buf, 1), "disk_rw: 2^32 - 1 sectors written: refused");
    CHECK(disk_rw(&d, 0, 2, buf, 0), "disk_rw: 2 sectors still read");
    host_close(d.h);
}

static void test_vdi(void)
{
    test_rw_bounds();
    uint8_t u1[16], u2[16], u3[16];
    for (int i = 0; i < 16; i++) { u1[i] = (uint8_t)(0x10 + i); u2[i] = (uint8_t)(0xA0 + i); u3[i] = (uint8_t)(0x60 + i); }
    g_werror_stop = 0;   /* writes here go through disk_rw(): the guest's error, not a pause */
    char *base = pth("dyn.pristine");   /* not .vdi: the parent search would see two images with one UUID */
    make_vdi(base, 1, u1, NULL, 0);
    vdi_faults(base, NULL, "dynamic VDI");

    /* a differencing image on a parent full of data: TRIM must read zeros, not the parent's data */
    char *dir2 = pth("chain");
    mkdir(dir2, 0755);
    char par[600], child[600], pristine[600];
    snprintf(par, sizeof par, "%s/base.vdi", dir2);
    snprintf(child, sizeof child, "%s/child.vdi", dir2);
    snprintf(pristine, sizeof pristine, "%s/child.pristine", g_dir);
    make_vdi(par, 1, u3, NULL, 9);
    make_vdi(pristine, 4, u2, u3, 0);
    static uint8_t pd[VSZ], got[VSZ];
    for (uint64_t i = 0; i < VSZ; i++) pd[i] = pat(9, i);
    const char *save = g_dir;
    copy_file(pristine, child);
    Disk d;
    memset(&d, 0, sizeof d);
    vopen(&d, child);
    CHECK(vread(&d, got) && !memcmp(got, pd, VSZ), "child reads the parent's data");
    CHECK(disk_discard(&d, 0, VB / 512), "TRIM of an unwritten block of the child");
    CHECK(vread(&d, got) && !memcmp(got + VB, pd + VB, VSZ - VB), "the other blocks still the parent's");
    int z = 1;
    for (uint32_t i = 0; i < VB; i++) z &= !got[i];
    CHECK(z, "a trimmed block of a differencing image reads zeros, not the parent's data");
    uint8_t buf[4096];
    memset(buf, 0xEE, sizeof buf);
    CHECK(disk_rw(&d, VB / 512 + 8, 8, buf, 1), "write into block 1 (copy-up)");
    CHECK(disk_discard(&d, VB / 512, VB / 512), "TRIM block 1 (allocated in the child)");
    CHECK(disk_rw(&d, VB / 512, 8, buf, 1), "write into block 1 again");
    vopen(&d, child);
    CHECK(vread(&d, got), "child reopened");
    z = 1;
    for (uint32_t i = 4096; i < VB; i++) z &= !got[VB + i];
    CHECK(!memcmp(got + VB, buf, 4096) && z, "block 1: the new write, then zeros - not the parent's data");
    CHECK(!memcmp(got + 2 * VB, pd + 2 * VB, VSZ - 2 * VB), "blocks 2.. the parent's");
    uint32_t nal = vdi_nalloc_of(child);
    CHECK(nal == 1 || nal == 2, "child: %u blocks allocated (one slot reused)", nal);
    /* the parent was never written */
    vdi_release_all();
    free(d.path); d.path = NULL;
    int fd = open(par, O_RDONLY);
    static uint8_t pfile[VSZ];
    CHECK(fd >= 0 && pread(fd, pfile, VSZ, 0x400) == (ssize_t)VSZ && !memcmp(pfile, pd, VSZ), "the parent image is unchanged");
    if (fd >= 0) close(fd);
    remove(child);
    g_dir = dir2;   /* vdi_faults() works on g_dir/work.vdi: beside its parent */
    copy_file(pristine, pth("child.pristine"));
    vdi_faults(pth("child.pristine"), pd, "differencing VDI");
    g_dir = save;
}

/* -------------------------------------------------------- the machine */
static int use_ahci, use_nvme;
static char g_img[512];
#define DSZ (8u << 20)             /* the raw disk: 8 MB */
static void machine_up(void)
{
    ram_size = 2u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    g_ahci = use_ahci;
    if (use_nvme) g_hd_bus = HD_BUS_NVME;
    snprintf(g_img, sizeof g_img, "%s", pth("disk.raw"));
    int fd = open(g_img, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || ftruncate(fd, DSZ)) die("disk");
    close(fd);
    if (!disk_open(&hd, g_img, 1, 512)) die("open disk");
    hd_geom(&hd);
    legacy_devices_register();
    machine_reset();
    pci_bios_place();
    for (int n = 0; n < pci_nfns; n++) {
        pci_fns[n].cfg[0x04] |= 7;
        if (pci_fns[n].cfg_written) pci_fns[n].cfg_written(&pci_fns[n]);
    }
}
static void file_read(uint64_t off, void *p, uint32_t n)
{
    int fd = open(g_img, O_RDONLY);
    if (fd < 0 || pread(fd, p, n, (off_t)off) != (ssize_t)n) die("read back");
    close(fd);
}
static int file_has(uint64_t lba, uint32_t cnt, int seed)
{
    uint8_t *b = malloc((size_t)cnt * 512);
    file_read(lba * 512, b, cnt * 512);
    int ok = 1;
    for (uint32_t i = 0; i < cnt * 512; i++) if (b[i] != pat(seed, lba * 512 + i)) { ok = 0; break; }
    free(b);
    return ok;
}
static int file_zero(uint64_t lba, uint32_t cnt)
{
    uint8_t *b = malloc((size_t)cnt * 512);
    file_read(lba * 512, b, cnt * 512);
    int ok = 1;
    for (uint32_t i = 0; i < cnt * 512; i++) if (b[i]) { ok = 0; break; }
    free(b);
    return ok;
}
static void fill_ram(uint32_t a, uint64_t lba, uint32_t cnt, int seed)
{
    uint8_t *g = gpa_ptr(a, (uint64_t)cnt * 512);
    for (uint32_t i = 0; i < cnt * 512; i++) g[i] = pat(seed, lba * 512 + i);
}
static void later(uint64_t s) { stub_now += s * 1000000000ull; }
static int parked(void) { int p = ctl_park_step(0, 0); return p; }

/* -------- IDE */
static uint8_t ide_status(void) { return (uint8_t)bus_in(0x3F6, 1); }
static void ide_taskfile(uint64_t lba, uint32_t cnt, uint8_t feat)
{
    bus_out(0x1F6, 1, 0xE0);
    bus_out(0x1F1, 1, 0); bus_out(0x1F1, 1, feat);
    bus_out(0x1F2, 1, (cnt >> 8) & 0xFF); bus_out(0x1F3, 1, (uint32_t)(lba >> 24) & 0xFF);
    bus_out(0x1F4, 1, (uint32_t)(lba >> 32) & 0xFF); bus_out(0x1F5, 1, (uint32_t)(lba >> 40) & 0xFF);
    bus_out(0x1F2, 1, cnt & 0xFF); bus_out(0x1F3, 1, (uint32_t)lba & 0xFF);
    bus_out(0x1F4, 1, (uint32_t)(lba >> 8) & 0xFF); bus_out(0x1F5, 1, (uint32_t)(lba >> 16) & 0xFF);
}
/* WRITE SECTORS EXT by PIO, as a driver does it: a sector of data words
 * each time the device asks (DRQ, not busy); a held write is busy, so the
 * rest waits for ide_pio_more() after the retry */
static uint64_t pio_lba;
static uint32_t pio_left;
static int pio_seed;
static void ide_pio_more(void)
{
    while (pio_left && (ide_status() & 0x88) == 0x08) {
        for (uint32_t i = 0; i < 512; i += 2) {
            uint64_t o = pio_lba * 512 + i;
            bus_out(0x1F0, 2, (uint32_t)pat(pio_seed, o) | (uint32_t)pat(pio_seed, o + 1) << 8);
        }
        pio_lba++; pio_left--;
    }
}
static void ide_pio_write(uint64_t lba, uint32_t cnt, int seed)
{
    ide_taskfile(lba, cnt, 0);
    bus_out(0x1F7, 1, 0x34);
    pio_lba = lba; pio_left = cnt; pio_seed = seed;
    ide_pio_more();
}
static uint16_t bm(void) { return pci_io_bar(pci_ide, 0x20); }
/* a DMA command (WRITE DMA EXT 35h, DSM 06h) with the data at RAM 0x100000 */
static void ide_dma(uint8_t cmd, uint64_t lba, uint32_t cnt, uint8_t feat, uint32_t bytes)
{
    uint8_t *prd = gpa_ptr(0x1000, 8);
    bus_out(bm(), 1, 0x00);                     /* the bus master stopped from the last command */
    put32(prd, 0x100000); put32(prd + 4, (bytes & 0xFFFF) | 0x80000000u);
    bus_out((uint16_t)(bm() + 4), 4, 0x1000);
    bus_out((uint16_t)(bm() + 2), 1, 6);       /* clear interrupt and error */
    ide_taskfile(lba, cnt, feat);
    bus_out(0x1F7, 1, cmd);
    bus_out(bm(), 1, 0x01);                     /* start, to the device */
}
static void ide_identify(uint16_t *w)
{
    bus_out(0x1F6, 1, 0xE0);
    bus_out(0x1F7, 1, 0xEC);
    for (int i = 0; i < 256; i++) w[i] = (uint16_t)bus_in(0x1F0, 2);
}

/* -------- AHCI */
static uint64_t abar(void) { return pci_bar_addr(ahci.pci, 5); }
static uint32_t preg(uint32_t off) { return (uint32_t)mmio_read(abar() + 0x100 + off, 4); }
static void pwreg(uint32_t off, uint32_t v) { mmio_write(abar() + 0x100 + off, 4, v); }
#define CLB 0x20000u
#define CTB 0x22000u
static void ahci_start(void)
{
    pwreg(0x18, 0);
    pwreg(0x00, CLB); pwreg(0x04, 0); pwreg(0x08, 0x21000); pwreg(0x0C, 0);
    pwreg(0x10, 0xFFFFFFFFu);
    pwreg(0x18, 0x10); pwreg(0x18, 0x11);
}
/* command in slot `slot`: FIS, one PRD entry at RAM 0x100000 of `bytes` */
static void ahci_cmd(int slot, uint8_t cmd, uint64_t lba, uint32_t cnt, uint16_t feat, int wr, uint32_t bytes, int ncq_tag);
static void nv_io(uint8_t opc, uint64_t lba, uint32_t cnt, uint32_t c12x, uint32_t c10);   /* NVMe, below */
/* A guest read of [lba, lba+cnt) into RAM 0x100000: IDE PIO (READ SECTORS
 * EXT, the data collected as it comes) or bus-master DMA (READ DMA EXT);
 * AHCI DMA or NCQ (READ FPDMA QUEUED). */
static uint64_t rd_start, rd_lba;
static uint32_t rd_left;
static void ide_pio_collect(void)   /* the sectors the drive has ready, into RAM 0x100000 on */
{
    while (rd_left && (ide_status() & 0x88) == 0x08) {
        uint8_t *o = gpa_ptr(0x100000 + (uint32_t)(rd_lba - rd_start) * 512, 512);
        for (uint32_t i = 0; i < 512; i += 2) {
            uint32_t w = bus_in(0x1F0, 2);
            o[i] = (uint8_t)w; o[i + 1] = (uint8_t)(w >> 8);
        }
        rd_lba++; rd_left--;
    }
}
static void guest_read(int how, uint64_t lba, uint32_t cnt)
{
    memset(gpa_ptr(0x100000, cnt * 512), 0, cnt * 512);
    if (use_nvme) {
        nv_io(0x02, lba, cnt, 0, 0);
    } else if (use_ahci) {
        if (how) ahci_cmd(0, 0x60, lba, cnt, 0, 0, cnt * 512, 3);
        else ahci_cmd(0, 0x25, lba, cnt, 0, 0, cnt * 512, -1);
    } else if (how) {
        uint8_t *prd = gpa_ptr(0x1000, 8);
        bus_out(bm(), 1, 0x00);
        put32(prd, 0x100000); put32(prd + 4, ((cnt * 512) & 0xFFFF) | 0x80000000u);
        bus_out((uint16_t)(bm() + 4), 4, 0x1000);
        bus_out((uint16_t)(bm() + 2), 1, 6);
        ide_taskfile(lba, cnt, 0);
        bus_out(0x1F7, 1, 0x25);
        bus_out(bm(), 1, 0x09);                     /* start, to memory */
    } else {
        ide_taskfile(lba, cnt, 0);
        bus_out(0x1F7, 1, 0x24);
        rd_start = rd_lba = lba; rd_left = cnt;
        ide_pio_collect();
    }
}
/* RAM 0x100000 holds what guest_write(.., seed) wrote at lba */
static int ram_has(uint64_t lba, uint32_t cnt, int seed)
{
    const uint8_t *g = gpa_ptr(0x100000, cnt * 512);
    for (uint64_t o = 0; o < (uint64_t)cnt * 512; o++) if (g[o] != pat(seed, lba * 512 + o)) return 0;
    return 1;
}
static void ahci_cmd(int slot, uint8_t cmd, uint64_t lba, uint32_t cnt, uint16_t feat, int wr, uint32_t bytes, int ncq_tag)
{
    uint8_t *h = gpa_ptr(CLB + 32u * (uint32_t)slot, 32), *t = gpa_ptr(CTB + 0x100u * (uint32_t)slot, 0x100);
    memset(h, 0, 32); memset(t, 0, 0x100);
    put32(h, 5u | (wr ? 1u << 6 : 0) | (bytes ? 1u << 16 : 0));
    put32(h + 8, CTB + 0x100u * (uint32_t)slot);
    t[0] = 0x27; t[1] = 0x80; t[2] = cmd; t[3] = (uint8_t)feat; t[11] = (uint8_t)(feat >> 8);
    t[4] = (uint8_t)lba; t[5] = (uint8_t)(lba >> 8); t[6] = (uint8_t)(lba >> 16); t[7] = 0x40;
    t[8] = (uint8_t)(lba >> 24); t[9] = (uint8_t)(lba >> 32); t[10] = (uint8_t)(lba >> 40);
    t[12] = (uint8_t)cnt; t[13] = (uint8_t)(cnt >> 8);
    if (ncq_tag >= 0) { t[3] = (uint8_t)cnt; t[11] = (uint8_t)(cnt >> 8); t[12] = (uint8_t)(ncq_tag << 3); t[13] = 0; }
    if (bytes) { put32(t + 0x80, 0x100000); put32(t + 0x84, 0); put32(t + 0x8C, bytes - 1); }
    if (ncq_tag >= 0) pwreg(0x34, 1u << ncq_tag);
    pwreg(0x38, 1u << slot);
}
static int ahci_err(void) { return (preg(0x10) & 0x40000000u) != 0; }   /* PxIS.TFES */
static void ahci_recover(void) { pwreg(0x18, 0x10); pwreg(0x10, 0xFFFFFFFFu); ahci_start(); }

/* -------- NVMe: admin queue and I/O queue 1, 16 entries each; data at RAM 0x100000 */
#define NV_ASQ 0x30000u
#define NV_ACQ 0x31000u
#define NV_SQ  0x32000u
#define NV_CQ  0x33000u
#define NV_QN  16u
static uint32_t nv_tail[2], nv_head[2], nv_phase[2];
static int nv_st = -1;                     /* the last I/O command's status; -1: not completed (yet) */
static uint64_t nbar(void) { return pci_bar_addr(nv.pci, 0); }
static void nv_submit(int q, uint8_t *c)
{
    uint16_t cid = (uint16_t)(nv_tail[q] + 1u + 100u * (uint32_t)q);
    memcpy(c + 2, &cid, 2);
    memcpy(gpa_ptr((q ? NV_SQ : NV_ASQ) + 64u * nv_tail[q], 64), c, 64);
    nv_tail[q] = (nv_tail[q] + 1) % NV_QN;
    mmio_write(nbar() + 0x1000 + 8u * (uint32_t)q, 4, nv_tail[q]);
}
static int nv_reap(int q)   /* a completion's status, or -1 */
{
    const uint8_t *e = gpa_ptr((q ? NV_CQ : NV_ACQ) + 16u * nv_head[q], 16);
    uint32_t d3;
    memcpy(&d3, e + 12, 4);
    if ((d3 >> 16 & 1) != nv_phase[q]) return -1;
    if (++nv_head[q] == NV_QN) { nv_head[q] = 0; nv_phase[q] ^= 1; }
    mmio_write(nbar() + 0x1000 + 8u * (uint32_t)q + 4, 4, nv_head[q]);
    return (int)(d3 >> 17 & 0x7FF);
}
static void nv_start(void)
{
    uint8_t c[64];
    memset(gpa_ptr(NV_ACQ, 0x1000), 0, 0x1000); memset(gpa_ptr(NV_CQ, 0x1000), 0, 0x1000);
    memset(nv_tail, 0, sizeof nv_tail); memset(nv_head, 0, sizeof nv_head);
    nv_phase[0] = nv_phase[1] = 1;
    mmio_write(nbar() + 0x14, 4, 0);
    mmio_write(nbar() + 0x24, 4, (NV_QN - 1) | (NV_QN - 1) << 16);
    mmio_write(nbar() + 0x28, 8, NV_ASQ); mmio_write(nbar() + 0x30, 8, NV_ACQ);
    mmio_write(nbar() + 0x14, 4, 1u | 6u << 16 | 4u << 20);
    memset(c, 0, 64); c[0] = 0x05; memcpy(c + 24, &(uint64_t){ NV_CQ }, 8); put32(c + 40, 1u | (NV_QN - 1) << 16); put32(c + 44, 3);
    nv_submit(0, c);
    int s1 = nv_reap(0);
    memset(c, 0, 64); c[0] = 0x01; memcpy(c + 24, &(uint64_t){ NV_SQ }, 8); put32(c + 40, 1u | (NV_QN - 1) << 16); put32(c + 44, 1u | 1u << 16);
    nv_submit(0, c);
    int s2 = nv_reap(0);
    CHECK(s1 == 0 && s2 == 0 && (mmio_read(nbar() + 0x1C, 4) & 3) == 1, "NVMe: controller up, queue pair 1 (%d %d)", s1, s2);
}
/* an NVM command on queue 1, data (cnt blocks) at RAM 0x100000 */
static void nv_io(uint8_t opc, uint64_t lba, uint32_t cnt, uint32_t c12x, uint32_t c10)
{
    uint8_t c[64];
    memset(c, 0, 64);
    c[0] = opc; put32(c + 4, 1);
    uint64_t p1 = 0x100000, p2 = cnt * 512u > 4096 ? 0x101000 : 0;
    memcpy(c + 24, &p1, 8); memcpy(c + 32, &p2, 8);
    if (c10) { put32(c + 40, c10); put32(c + 44, c12x); }   /* Dataset Management: NR, attributes */
    else { put32(c + 40, (uint32_t)lba); put32(c + 44, (uint32_t)(lba >> 32)); put32(c + 48, (cnt - 1) | c12x); }
    nv_st = -1;
    nv_submit(1, c);
}
static int nv_done(void) { if (nv_st < 0) nv_st = nv_reap(1); return nv_st; }

/* one write through the guest's path of choice; `how`: 0 PIO (IDE) or plain
 * DMA (AHCI), 1 DMA (IDE) or NCQ (AHCI) */
static void guest_write(int how, uint64_t lba, uint32_t cnt, int seed)
{
    if (use_nvme) {
        fill_ram(0x100000, lba, cnt, seed);
        nv_io(0x01, lba, cnt, how ? 1u << 30 : 0, 0);   /* how 1: FUA */
    } else if (use_ahci) {
        fill_ram(0x100000, lba, cnt, seed);
        if (how) ahci_cmd(0, 0x61, lba, cnt, 0, 1, cnt * 512, 3);
        else ahci_cmd(0, 0x35, lba, cnt, 0, 1, cnt * 512, -1);
    } else if (how) {
        fill_ram(0x100000, lba, cnt, seed);
        ide_dma(0x35, lba, cnt, 0, cnt * 512);
    } else {
        ide_pio_write(lba, cnt, seed);
    }
}
/* the command has finished without error */
static int write_done(void)
{
    if (use_nvme) return nv_done() == 0;
    if (!use_ahci) ide_pio_more();   /* the sectors a held PIO write still had to send */
    if (use_ahci) return !(preg(0x38) & 1) && !preg(0x34) && !ahci_err() && !(preg(0x20) & 0x01);
    uint8_t s = ide_status();
    return !(s & 0x80) && !(s & 0x01) && (s & 0x40);
}
/* the command is held: still busy, no error */
static int write_held(void)
{
    if (use_nvme) return nv_done() < 0 && nv.held && !(mmio_read(nbar() + 0x1C, 4) & 2);
    if (use_ahci) return (preg(0x38) & 1) && !ahci_err();
    return (ide_status() & 0x80) && !(ide_status() & 0x01);
}
static int write_failed(void)
{
    if (use_nvme) return nv_done() > 0;
    if (use_ahci) return ahci_err();
    return (ide_status() & 0x01) != 0;
}

static CtlConn conn;
static const char *ctl(const char *line)
{
    char b[256];
    snprintf(b, sizeof b, "%s\n", line);
    stub_out_n = 0; if (stub_out) stub_out[0] = 0;
    ctl_feed(&conn, (const uint8_t *)b, strlen(b));
    return stub_out ? (const char *)stub_out : "";
}

/* NVMe's TRIM: ONCS says Dataset Management; deallocate releases space in
 * the file; a range past the end or near 2^64 refuses the whole command */
static void nvme_trim(void)
{
    uint8_t c[64];
    memset(c, 0, 64); c[0] = 0x06; memcpy(c + 24, &(uint64_t){ 0x100000 }, 8); put32(c + 40, 1);
    nv_submit(0, c);
    CHECK(nv_reap(0) == 0 && (rd16_p(gpa_ptr(0x100000 + 520, 2)) & 0x0C) == 0x0C, "NVMe Identify: ONCS Dataset Management, Write Zeroes");
    static uint8_t data[4u << 20];
    for (uint32_t i = 0; i < sizeof data; i++) data[i] = pat(9, i) | 1;
    int fd = open(g_img, O_RDWR);
    CHECK(fd >= 0 && pwrite(fd, data, sizeof data, 1u << 20) == (ssize_t)sizeof data && !fsync(fd), "data in the file");
    close(fd);
    uint64_t a0 = alloc_of(g_img);
    uint8_t *list = gpa_ptr(0x100000, 512);
    memset(list, 0, 512);
    put32(list + 4, 2048); memcpy(list + 8, &(uint64_t){ (1u << 20) / 512 }, 8);           /* 1 MB at 1 MB */
    put32(list + 36, 2048); memcpy(list + 40, &(uint64_t){ (2u << 20) / 512 }, 8);         /* range 1 unused, then the next 1 MB */
    nv_io(0x09, 0, 1, 4, 2);
    CHECK(nv_done() == 0, "NVMe: deallocate completes");
    uint64_t a1 = alloc_of(g_img);
    CHECK(a1 + (2u << 20) - (64u << 10) <= a0, "NVMe: deallocate gave 2 MB back to the host (%llu -> %llu bytes)",
          (unsigned long long)a0, (unsigned long long)a1);
    CHECK(file_zero((1u << 20) / 512, 4096), "NVMe: the deallocated range reads zeros");
    uint8_t b[512];
    file_read(3u << 20, b, 512);
    CHECK(b[0] == (pat(9, 2u << 20) | 1), "NVMe: past it the data stays");
    memset(list, 0, 512);
    put32(list + 4, 8); memcpy(list + 8, &(uint64_t){ (3u << 20) / 512 }, 8);
    put32(list + 20, 16); memcpy(list + 24, &(uint64_t){ DSZ / 512 - 8 }, 8);
    nv_io(0x09, 0, 1, 4, 1);
    CHECK(nv_done() == 0x80, "NVMe: a range past the end refused (%d)", nv_st);
    file_read(3u << 20, b, 512);
    CHECK(b[0] == (pat(9, 2u << 20) | 1), "NVMe: ... and no range of that command applied");
    memset(list, 0, 512);
    put32(list + 4, 0xFFFFFFFFu); memcpy(list + 8, &(uint64_t){ UINT64_MAX - 7 }, 8);
    nv_io(0x09, 0, 1, 4, 0x100);   /* NR 0 with bit 8 of CDW10 (reserved): one range */
    CHECK(nv_done() == 0x80, "NVMe: a range near 2^64 refused (%d)", nv_st);
}
/* a held write the guest gives up on (controller reset) is not written */
static void nvme_dropped(void)
{
    pw_all_fail = 1;
    guest_write(0, 300, 8, 10);
    CHECK(write_held(), "NVMe: held for the reset test");
    mmio_write(nbar() + 0x14, 4, 0);                /* CC.EN off: the guest resets the controller */
    pw_all_fail = 0;
    later(6); disk_guard_park();
    CHECK(!disk_hold && file_zero(300, 8), "NVMe: a command the guest dropped is not written on resume");
    parked();
    nv_start();
    guest_write(0, 440, 8, 13);
    CHECK(write_done() && file_has(440, 8, 13), "NVMe: a write after the reset");
}

static void test_machine(void)
{
    machine_up();
    ctl_make_token();
    ctl_conn_init(&conn, stub_send, 0);
    ctl(ctl_cfg.token);
    g_disk_reserve = 0;
    if (use_ahci) ahci_start();
    if (use_nvme) nv_start();
    const char *name = use_nvme ? "NVMe" : use_ahci ? "AHCI" : "IDE";
    for (int how = 0; how < 2; how++) {
        const char *kind = use_nvme ? (how ? "FUA" : "Write") : use_ahci ? (how ? "NCQ" : "DMA") : (how ? "DMA" : "PIO");
        uint64_t lba = 100 + (uint64_t)how * 64;
        uint32_t cnt = 16;
        /* a write that works */
        guest_write(how, lba, cnt, 1);
        CHECK(write_done() && file_has(lba, cnt, 1), "%s %s: a write", name, kind);
        /* the drive is full: held, paused, said so */
        pw_all_fail = 1;
        guest_write(how, lba, cnt, 2);
        CHECK(write_held(), "%s %s: the write is held (busy, no error)", name, kind);
        CHECK(disk_hold == DG_FULL, "%s %s: the machine is held for a full drive", name, kind);
        CHECK(file_has(lba, cnt, 1), "%s %s: nothing of it written yet", name, kind);
        CHECK(parked() == 1 && parked() == 1, "%s %s: CPU 0 stays parked", name, kind);
        char m[800];
        CHECK(disk_guard_msg(m, sizeof m) && strstr(m, "host disk full writing") && strstr(m, g_img), "%s %s: message: %s", name, kind, m);
        const char *st = ctl("stat");
        CHECK(strstr(st, "paused 1") && strstr(st, "disk: PAUSED: host disk full writing"), "%s %s: stat: %.300s", name, kind, st);
        CHECK(strstr(st, "disk: host drive ") && strstr(st, "(-disk-reserve 0 MB, -werror stop)"), "%s %s: stat shows the drive", name, kind);
        /* more guest activity while held does not get through */
        later(2); disk_guard_park();
        CHECK(write_held() && disk_hold, "%s %s: no retry before 5 s", name, kind);
        later(4); disk_guard_park();
        CHECK(write_held() && disk_hold == DG_FULL, "%s %s: retried, still full: still held", name, kind);
        /* space again: the retry completes it */
        pw_all_fail = 0;
        later(6); disk_guard_park();
        CHECK(!disk_hold && write_done() && file_has(lba, cnt, 2), "%s %s: retried when space came back: written, no error", name, kind);
        CHECK(parked() == 0, "%s %s: CPU 0 runs again", name, kind);
        /* the same, resumed by hand on the control port */
        pw_all_fail = 1;
        guest_write(how, lba, cnt, 3);
        CHECK(write_held() && disk_hold, "%s %s: held again", name, kind);
        pw_all_fail = 0;
        const char *r = ctl("resume");
        CHECK(strstr(r, "OK resuming"), "%s %s: resume: %s", name, kind, r);
        disk_guard_park();   /* CPU 0's next look */
        CHECK(!disk_hold && write_done() && file_has(lba, cnt, 3), "%s %s: resume: written", name, kind);
        parked();
        /* -werror report: the guest gets the error, nothing is held */
        g_werror_stop = 0;
        pw_all_fail = 1;
        guest_write(how, lba, cnt, 4);
        CHECK(write_failed() && !disk_hold, "%s %s: -werror report: a disk error, no pause", name, kind);
        pw_all_fail = 0;
        g_werror_stop = 1;
        if (use_ahci) ahci_recover();
        /* below the reserve: held before anything is written; resumes when there is space */
        g_disk_reserve = 2048ull << 20;
        stub_free = 1000ull << 20;
        hd.fs_at = 0;
        guest_write(how, lba, cnt, 5);
        CHECK(write_held() && disk_hold == DG_SPACE && file_has(lba, cnt, 3), "%s %s: below the reserve: held, nothing written", name, kind);
        CHECK(disk_guard_msg(m, sizeof m) && strstr(m, "-disk-reserve"), "%s %s: reserve message: %s", name, kind, m);
        later(3); disk_guard_park();
        CHECK(disk_hold == DG_SPACE, "%s %s: still below: still held", name, kind);
        stub_free = 3000ull << 20;
        later(3); disk_guard_park();
        CHECK(!disk_hold && write_done() && file_has(lba, cnt, 5), "%s %s: space back: resumed by itself, written", name, kind);
        parked();
        /* resume by hand below the reserve: goes on, no new reserve pause */
        stub_free = 1000ull << 20; hd.fs_at = 0;
        guest_write(how, lba, cnt, 6);
        CHECK(disk_hold == DG_SPACE, "%s %s: below the reserve again", name, kind);
        ctl("resume"); disk_guard_park();
        CHECK(!disk_hold && write_done() && file_has(lba, cnt, 6), "%s %s: resumed below the reserve: written", name, kind);
        hd.fs_at = 0;
        guest_write(how, lba, cnt, 7);
        CHECK(!disk_hold && write_done() && file_has(lba, cnt, 7), "%s %s: and no reserve pause after that", name, kind);
        /* the reserve met again: the hand override ends, the next shortage pauses again */
        stub_free = 3000ull << 20; hd.fs_at = 0;
        guest_write(how, lba, cnt, 7);
        CHECK(!disk_hold && write_done(), "%s %s: reserve met again", name, kind);
        stub_free = 1000ull << 20; hd.fs_at = 0;
        guest_write(how, lba, cnt, 11);
        CHECK(disk_hold == DG_SPACE, "%s %s: ... and the next shortage pauses again", name, kind);
        stub_free = 3000ull << 20;
        later(3); disk_guard_park();
        CHECK(!disk_hold && write_done() && file_has(lba, cnt, 11), "%s %s: written once there is space", name, kind);
        parked();
        stub_free = UINT64_MAX; g_disk_reserve = 0;
        /* a write error that is not "full" (another kind): held too */
        pw_fail_at = pw_count; pw_fail_on = 0;
        guest_write(how, lba, cnt, 8);
        CHECK(write_held() && disk_hold == DG_FULL, "%s %s: one failed write held", name, kind);
        later(6); disk_guard_park();
        CHECK(!disk_hold && write_done() && file_has(lba, cnt, 8), "%s %s: written on the retry", name, kind);
        pw_fail_at = -1;
        parked();
    }

    if (use_nvme) { nvme_trim(); nvme_dropped(); return; }
    /* TRIM: IDENTIFY says so; DSM releases space in the file */
    uint16_t w[256];
    if (use_ahci) {
        ahci_cmd(1, 0xEC, 0, 0, 0, 0, 512, -1);
        memcpy(w, gpa_ptr(0x100000, 512), 512);
    } else {
        ide_identify(w);
    }
    CHECK(w[169] & 1, "%s IDENTIFY: DATA SET MANAGEMENT TRIM (word 169)", name);
    CHECK(w[105] == ATA_DSM_MAX, "%s IDENTIFY: word 105 = %u", name, w[105]);
    CHECK(w[69] & 0x4000, "%s IDENTIFY: deterministic read after TRIM (word 69)", name);
    CHECK(!(w[69] & 0x0020), "%s IDENTIFY: not 'reads zeros after TRIM'", name);
    /* 4 MB of data, then TRIM 2 MB of it in two ranges and an unused entry */
    {
        static uint8_t data[4u << 20];
        for (uint32_t i = 0; i < sizeof data; i++) data[i] = pat(9, i) | 1;
        int fd = open(g_img, O_RDWR);
        CHECK(fd >= 0 && pwrite(fd, data, sizeof data, 1u << 20) == (ssize_t)sizeof data && !fsync(fd), "data in the file");
        close(fd);
        uint64_t a0 = alloc_of(g_img);
        uint8_t *list = gpa_ptr(0x100000, 512);
        memset(list, 0, 512);
        uint64_t e0 = (uint64_t)((1u << 20) / 512) | (uint64_t)2048 << 48;    /* 1 MB at 1 MB */
        uint64_t e1 = (uint64_t)((2u << 20) / 512) | (uint64_t)2048 << 48;    /* the next 1 MB: merged */
        memcpy(list, &e0, 8); memcpy(list + 16, &e1, 8);                     /* entry 1 unused (count 0) */
        if (use_ahci) ahci_cmd(2, 0x06, 0, 1, 1, 1, 512, -1);
        else ide_dma(0x06, 0, 1, 1, 512);
        CHECK(write_done(), "%s: DSM TRIM completes", name);
        uint64_t a1 = alloc_of(g_img);
        CHECK(a1 + (2u << 20) - (64u << 10) <= a0, "%s: TRIM gave 2 MB back to the host (%llu -> %llu bytes)", name,
              (unsigned long long)a0, (unsigned long long)a1);
        CHECK(file_zero((1u << 20) / 512, 4096), "%s: the trimmed range reads zeros", name);
        uint8_t b[512];
        file_read(3u << 20, b, 512);
        CHECK(b[0] == (pat(9, 2u << 20) | 1), "%s: past it the data stays", name);
        /* a range past the end: refused, nothing trimmed */
        e0 = (uint64_t)(DSZ / 512 - 8) | (uint64_t)16 << 48;
        e1 = (uint64_t)((3u << 20) / 512) | (uint64_t)8 << 48;
        memset(list, 0, 512);
        memcpy(list, &e1, 8); memcpy(list + 8, &e0, 8);
        if (use_ahci) ahci_cmd(2, 0x06, 0, 1, 1, 1, 512, -1);
        else ide_dma(0x06, 0, 1, 1, 512);
        CHECK(write_failed(), "%s: TRIM range past the end refused", name);
        file_read(3u << 20, b, 512);
        CHECK(b[0] == (pat(9, 2u << 20) | 1), "%s: ... and no range of that command applied", name);
        if (use_ahci) ahci_recover();
        /* a huge LBA (wraps when added) */
        e0 = 0xFFFFFFFFFFFFull | (uint64_t)0xFFFF << 48;
        memset(list, 0, 512); memcpy(list, &e0, 8);
        if (use_ahci) ahci_cmd(2, 0x06, 0, 1, 1, 1, 512, -1);
        else ide_dma(0x06, 0, 1, 1, 512);
        CHECK(write_failed(), "%s: TRIM at LBA 2^48-1 refused", name);
        if (use_ahci) ahci_recover();
        /* DSM without the TRIM bit, with too many blocks, with none: aborted */
        if (use_ahci) { ahci_cmd(2, 0x06, 0, 1, 0, 1, 512, -1); CHECK(write_failed(), "%s: DSM without TRIM aborted", name); ahci_recover(); }
        else { ide_dma(0x06, 0, 1, 0, 512); CHECK(write_failed(), "%s: DSM without TRIM aborted", name); }
        if (use_ahci) { ahci_cmd(2, 0x06, 0, ATA_DSM_MAX + 1, 1, 1, 512 * (ATA_DSM_MAX + 1), -1); CHECK(write_failed(), "%s: DSM too long aborted", name); ahci_recover(); }
        else { ide_dma(0x06, 0, ATA_DSM_MAX + 1, 1, 512 * (ATA_DSM_MAX + 1)); CHECK(write_failed(), "%s: DSM too long aborted", name); }
        if (use_ahci) { ahci_cmd(2, 0x06, 0, 0, 1, 1, 512, -1); CHECK(write_failed(), "%s: DSM of 0 blocks aborted", name); ahci_recover(); }
        else { ide_dma(0x06, 0, 0, 1, 512); CHECK(write_failed(), "%s: DSM of 0 blocks aborted", name); }
    }
    /* snapshots refuse a held command; a guest reset of the controller drops it */
    pw_all_fail = 1;
    guest_write(0, 300, 8, 10);
    CHECK(write_held(), "%s: held for the reset test", name);
    if (use_ahci) pwreg(0x18, 0x10);              /* PxCMD.ST off: the guest gives up on the port */
    else { bus_out(0x3F6, 1, 0x04); bus_out(0x3F6, 1, 0x00); }   /* SRST */
    pw_all_fail = 0;
    later(6); disk_guard_park();
    CHECK(!disk_hold && file_zero(300, 8), "%s: a command the guest dropped is not written on resume", name);
    parked();
    if (use_ahci) return;
    /* review D16: a DMA command waiting for the bus master to start is
     * dropped by SRST and by EXECUTE DEVICE DIAGNOSTIC, as by a device
     * switch: starting the bus master afterwards writes nothing */
    for (int k = 0; k < 2; k++) {
        uint64_t lba = 400 + (uint64_t)k * 16;
        fill_ram(0x100000, lba, 8, 12);
        uint8_t *prd = gpa_ptr(0x1000, 8);
        bus_out(bm(), 1, 0x00);
        put32(prd, 0x100000); put32(prd + 4, (8 * 512) | 0x80000000u);
        bus_out((uint16_t)(bm() + 4), 4, 0x1000);
        bus_out((uint16_t)(bm() + 2), 1, 6);
        ide_taskfile(lba, 8, 0);
        bus_out(0x1F7, 1, 0x35);                    /* WRITE DMA EXT, bus master not started yet */
        if (k == 0) { bus_out(0x3F6, 1, 0x04); bus_out(0x3F6, 1, 0x00); }   /* SRST */
        else bus_out(0x1F7, 1, 0x90);              /* EXECUTE DEVICE DIAGNOSTIC */
        bus_out(bm(), 1, 0x01);                     /* now the bus master starts */
        CHECK(file_zero(lba, 8), "IDE: a DMA write pending at %s is dropped", k ? "EXECUTE DEVICE DIAGNOSTIC" : "SRST");
        bus_out(bm(), 1, 0x00);
    }
    /* and a DMA write after them still works */
    guest_write(1, 440, 8, 13);
    CHECK(write_done() && file_has(440, 8, 13), "IDE: a DMA write after the resets");
}

/* ------------------------------------------------------------ -compact */
static void test_compact(void)
{
    /* raw: 4 MB, written as data and explicit zeros */
    char *raw = pth("c.raw");
    static uint8_t d[4u << 20], back[4u << 20];
    for (uint32_t i = 0; i < sizeof d; i++) d[i] = ((i >> 16) % 3 == 0) ? (uint8_t)(pat(3, i) | 1) : 0;
    d[(2u << 20) + 5] = 7;   /* one byte in a page of otherwise zeros */
    int fd = open(raw, O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, d, sizeof d) == (ssize_t)sizeof d && !fsync(fd), "raw image written");
    close(fd);
    uint64_t a0 = alloc_of(raw);
    CHECK(disk_compact(raw), "compact raw");
    uint64_t a1 = alloc_of(raw);
    fd = open(raw, O_RDONLY);
    CHECK(fd >= 0 && read(fd, back, sizeof back) == (ssize_t)sizeof back && !memcmp(back, d, sizeof d), "raw: same contents after -compact");
    close(fd);
    CHECK(a1 + (2u << 20) <= a0, "raw: smaller on the drive (%llu -> %llu)", (unsigned long long)a0, (unsigned long long)a1);

    /* VDI: all blocks allocated, three of them zeros, one trimmed */
    char *vdi = pth("c.vdi");
    uint8_t u[16];
    for (int i = 0; i < 16; i++) u[i] = (uint8_t)(0x30 + i);
    make_vdi(vdi, 1, u, NULL, 5);
    static uint8_t model[VSZ], got[VSZ];
    for (uint64_t i = 0; i < VSZ; i++) model[i] = pat(5, i);
    Disk dk;
    memset(&dk, 0, sizeof dk);
    vopen(&dk, vdi);
    static uint8_t z[VB];
    memset(z, 0, sizeof z);
    CHECK(disk_rw(&dk, 1 * VB / 512, VB / 512, z, 1) && disk_rw(&dk, 4 * VB / 512, VB / 512, z, 1) &&
          disk_rw(&dk, 6 * VB / 512, VB / 512, z, 1), "zero blocks written");
    memset(model + 1 * VB, 0, VB); memset(model + 4 * VB, 0, VB); memset(model + 6 * VB, 0, VB);
    CHECK(disk_discard(&dk, 2 * VB / 512, VB / 512), "block 2 trimmed");
    memset(model + 2 * VB, 0, VB);
    vdi_release_all(); free(dk.path); dk.path = NULL;
    struct stat st;
    stat(vdi, &st);
    uint64_t s0 = (uint64_t)st.st_size;
    CHECK(vdi_nalloc_of(vdi) == VN, "before: %u blocks counted", vdi_nalloc_of(vdi));
    /* stderr into a file for the call: the progress lines (owner bug #7) */
    char errf[600];
    snprintf(errf, sizeof errf, "%s.err", vdi);
    fflush(stderr);
    int saved = dup(2), ef = open(errf, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (ef >= 0) { dup2(ef, 2); close(ef); }
    int ok = disk_compact(vdi);
    fflush(stderr);
    if (saved >= 0) { dup2(saved, 2); close(saved); }
    CHECK(ok, "compact VDI");
    {
        char out[4096] = {0};
        int rf = open(errf, O_RDONLY);
        ssize_t n = rf >= 0 ? read(rf, out, sizeof out - 1) : -1;
        if (rf >= 0) close(rf);
        unlink(errf);
        CHECK(n > 0 && strstr(out, "Scanning VDI 100%"), "scan progress shown");
        CHECK(n > 0 && strstr(out, "Moving blocks 0% (0 of ") && strstr(out, "Moving blocks 100% ("),
              "block-move progress shown, from 0%% to 100%%");
    }
    stat(vdi, &st);
    CHECK(vdi_nalloc_of(vdi) == VN - 4, "after: %u blocks stored (4 zero or trimmed dropped)", vdi_nalloc_of(vdi));
    CHECK((uint64_t)st.st_size == 0x400 + (uint64_t)(VN - 4) * VB && (uint64_t)st.st_size < s0, "file shortened to %llu",
          (unsigned long long)st.st_size);
    vopen(&dk, vdi);
    CHECK(vread(&dk, got) && !memcmp(got, model, VSZ), "VDI: same contents after -compact");
    /* and it is still writable: a new block goes at the end */
    uint8_t one[512];
    memset(one, 0x42, sizeof one);
    CHECK(disk_rw(&dk, 4 * VB / 512, 1, one, 1), "write after compact");
    memcpy(model + 4 * VB, one, 512);
    vopen(&dk, vdi);
    CHECK(vread(&dk, got) && !memcmp(got, model, VSZ), "VDI: after compact and a write");
    vdi_release_all(); free(dk.path);
}

/* The drive holding the image is pulled (0.5): a read or write is held,
 * the machine pauses ("not answering"), nothing reaches the guest as an
 * error; plugged in again, the image is opened again by its path and the
 * held command completes with the right data. A different file at that
 * path is refused (held on) until the right one is back. */
static void test_pulled(void)
{
    const char *name = use_nvme ? "NVMe" : use_ahci ? "AHCI" : "IDE";
    char m[800];
    /* from a clean state: no reserve, no fault, nothing held */
    g_disk_reserve = 0; stub_free = UINT64_MAX; hd.fs_at = 0; pw_all_fail = 0; pw_fail_at = -1;
    if (disk_hold) { ctl("resume"); disk_guard_park(); }
    parked();
    if (use_ahci) ahci_recover();
    for (int how = 0; how < 2; how++) {
        const char *kind = use_nvme ? (how ? "FUA" : "Write") : use_ahci ? (how ? "NCQ" : "DMA") : (how ? "DMA" : "PIO");
        uint64_t lba = 300 + (uint64_t)how * 32;
        uint32_t cnt = 8;
        guest_write(how, lba, cnt, 20 + how);
        CHECK(write_done() && file_has(lba, cnt, 20 + how), "%s %s: written before the pull", name, kind);
        HostFile old = hd.h;
        dead_fd = hd.h; drive_pulled = 1;
        guest_read(how, lba, cnt);
        CHECK(write_held(), "%s %s: pulled drive: the read is held (busy, no error)", name, kind);
        CHECK(disk_hold == DG_GONE, "%s %s: the machine is held: drive gone (%d)", name, kind, disk_hold);
        CHECK(disk_guard_msg(m, sizeof m) && strstr(m, "not answering") && strstr(m, g_img), "%s %s: message: %s", name, kind, m);
        CHECK(parked() == 1, "%s %s: CPU 0 parked", name, kind);
        later(6); disk_guard_park();
        CHECK(disk_hold == DG_GONE && write_held(), "%s %s: still gone after a retry: still held", name, kind);
        drive_pulled = 0;   /* plugged in again; the old handle stays dead */
        later(6); disk_guard_park();
        if (!use_ahci && !how) ide_pio_collect();
        CHECK(!disk_hold && hd.h != old, "%s %s: back: opened again (%d)", name, kind, disk_hold);
        CHECK(write_done() && ram_has(lba, cnt, 20 + how), "%s %s: the held read completed with the data", name, kind);
        parked();
        /* a write while pulled: held, lands after */
        dead_fd = hd.h; drive_pulled = 1;
        guest_write(how, lba, cnt, 30 + how);
        CHECK(write_held() && disk_hold == DG_GONE && file_has(lba, cnt, 20 + how), "%s %s: pulled: the write is held", name, kind);
        drive_pulled = 0;
        later(6); disk_guard_park();
        CHECK(!disk_hold && write_done() && file_has(lba, cnt, 30 + how), "%s %s: back: the held write went through", name, kind);
        parked();
    }
    /* back but locked (BitLocker): it opens, nothing reads - wait, say so */
    dead_fd = hd.h; drive_pulled = 1;
    guest_read(1, 300, 8);
    CHECK(write_held() && disk_hold == DG_GONE, "%s: pulled (locked drive)", name);
    drive_pulled = 0; drive_locked = 1;
    later(6); disk_guard_park();
    CHECK(disk_hold == DG_GONE && write_held(), "%s: back but locked: still held", name);
    CHECK(disk_guard_msg(m, sizeof m) && strstr(m, "cannot be read yet") && strstr(m, "waiting"), "%s: says it waits: %s", name, m);
    later(6); disk_guard_park();
    CHECK(disk_hold == DG_GONE, "%s: still locked: still held", name);
    drive_locked = 0;   /* unlocked */
    later(6); disk_guard_park();
    CHECK(!disk_hold && write_done() && ram_has(300, 8, 30), "%s: unlocked: the read completed with the data", name);
    parked();
    /* another file at the path when the drive comes back: not used */
    char orig[600], other[600];
    snprintf(orig, sizeof orig, "%s.orig", g_img);
    snprintf(other, sizeof other, "%s.other", g_img);
    unlink(orig);
    CHECK(link(g_img, orig) == 0, "link");
    copy_file(g_img, other);
    dead_fd = hd.h; drive_pulled = 1;
    guest_read(1, 300, 8);
    CHECK(write_held() && disk_hold == DG_GONE, "%s: pulled again", name);
    CHECK(rename(other, g_img) == 0, "rename");   /* the same name and size, another file */
    drive_pulled = 0;
    later(6); disk_guard_park();
    CHECK(disk_hold == DG_GONE && write_held(), "%s: another file at the path: still held", name);
    CHECK(disk_guard_msg(m, sizeof m) && strstr(m, "not the same file"), "%s: says so: %s", name, m);
    CHECK(rename(orig, g_img) == 0, "rename back");
    later(6); disk_guard_park();
    CHECK(!disk_hold && write_done() && ram_has(300, 8, 30), "%s: the right file back: the read completed", name);
    parked();
    /* -werror report: a pulled drive is the guest's error, nothing held */
    g_werror_stop = 0;
    dead_fd = hd.h;
    guest_read(1, 300, 8);
    CHECK(write_failed() && !disk_hold, "%s: -werror report: a read error, no pause", name);
    g_werror_stop = 1;
    dead_fd = -1;
    if (use_ahci) ahci_recover();
}

int main(int argc, char **argv)
{
    if (argc != 3) { fprintf(stderr, "usage: test_disk_guard DIR vdi|ide|ahci|nvme|compact\n"); return 2; }
    g_dir = argv[1];
    if (!strcmp(argv[2], "vdi")) test_vdi();
    else if (!strcmp(argv[2], "ide")) { test_machine(); test_pulled(); }
    else if (!strcmp(argv[2], "ahci")) { use_ahci = 1; test_machine(); test_pulled(); }
    else if (!strcmp(argv[2], "nvme")) { use_nvme = 1; test_machine(); test_pulled(); }
    else if (!strcmp(argv[2], "compact")) test_compact();
    else return 2;
    printf("%s: %d checks, %d failed\n", argv[2], checks, fails);
    return fails != 0;
}
