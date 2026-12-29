/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * vdi2vhd - a VirtualBox/vslop VDI image (with its snapshot parents) to a
 * dynamic VHD, for Hyper-V's synthetic SCSI disk in an HCS VM
 * (docs/GPUP_PLAN.md, option C step 5).
 *
 *   vdi2vhd OUT.vhd TOP.vdi [PARENT.vdi ...]
 *
 * TOP is the image the VM runs on; a differencing image (a snapshot's)
 * needs its parents, nearest first. A block a differencing image does not
 * hold (map entry 0xFFFFFFFF) is read from the next image; 0xFFFFFFFE is a
 * block of zeros. Each image's parent UUID must be the next image's UUID.
 *
 * The sources are opened read-only, sharing only reading: if vslop (or
 * anything else) has one open for writing, the open fails. OUT must not
 * exist. Blocks of zeros are not stored. OUT is an ordinary (not sparse)
 * file: Hyper-V refuses sparse, compressed or encrypted VHD files.
 *
 * VDI: VirtualBox's format (the header vslop's disk_vdi.c reads). VHD:
 * Microsoft's "Virtual Hard Disk Image Format Specification" 1.0, dynamic
 * disk, 2 MB blocks, footer + dynamic header + BAT, a sector bitmap before
 * each block. Max 2040 GB.
 *
 * Built into gpup_hcs_probe.exe (its vdi2vhd mode); on Linux, for the
 * tests: gcc -O2 -Wall -DVDI2VHD_MAIN -o build/vdi2vhd tools/gpup-hcs/vdi2vhd.c
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#define _FILE_OFFSET_BITS 64
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_CHAIN 64
#define VHD_BLOCK (2u << 20)
#define VHD_MAX_BYTES (2040ull << 30)

/* ---- files: read-only sources, a new output ---- */
#ifdef _WIN32
typedef HANDLE fh_t;
#define FH_BAD INVALID_HANDLE_VALUE
static fh_t open_ro(const char *path)
{
    wchar_t w[MAX_PATH * 2];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, MAX_PATH * 2))
        return FH_BAD;
    return CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                       FILE_FLAG_SEQUENTIAL_SCAN, NULL);
}
static fh_t open_new(const char *path)
{
    wchar_t w[MAX_PATH * 2];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, MAX_PATH * 2))
        return FH_BAD;
    return CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
}
static int pread_all(fh_t h, void *buf, size_t n, uint64_t off)
{
    OVERLAPPED o = {0};
    DWORD got = 0;
    o.Offset = (DWORD)off;
    o.OffsetHigh = (DWORD)(off >> 32);
    return ReadFile(h, buf, (DWORD)n, &got, &o) && got == n;
}
static int pwrite_all(fh_t h, const void *buf, size_t n, uint64_t off)
{
    OVERLAPPED o = {0};
    DWORD put = 0;
    o.Offset = (DWORD)off;
    o.OffsetHigh = (DWORD)(off >> 32);
    return WriteFile(h, buf, (DWORD)n, &put, &o) && put == n;
}
static void close_fh(fh_t h) { CloseHandle(h); }
static void remove_file(const char *path)
{
    wchar_t w[MAX_PATH * 2];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, w, MAX_PATH * 2))
        DeleteFileW(w);
}
#else
typedef int fh_t;
#define FH_BAD (-1)
static fh_t open_ro(const char *path) { return open(path, O_RDONLY); }
static fh_t open_new(const char *path) { return open(path, O_WRONLY | O_CREAT | O_EXCL, 0644); }
static int pread_all(fh_t h, void *buf, size_t n, uint64_t off)
{
    return pread(h, buf, n, (off_t)off) == (ssize_t)n;
}
static int pwrite_all(fh_t h, const void *buf, size_t n, uint64_t off)
{
    return pwrite(h, buf, n, (off_t)off) == (ssize_t)n;
}
static void close_fh(fh_t h) { close(h); }
static void remove_file(const char *path) { unlink(path); }
#endif

static uint32_t le32(const unsigned char *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t le64(const unsigned char *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static void be32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}
static void be64(unsigned char *p, uint64_t v)
{
    be32(p, (uint32_t)(v >> 32));
    be32(p + 4, (uint32_t)v);
}

/* Messages name files without their folders (no user profile paths in
 * logs). */
static const char *base(const char *p)
{
    const char *b = p;
    for (; *p; p++)
        if (*p == '/' || *p == '\\')
            b = p + 1;
    return b;
}

/* ---- VDI ---- */
#define VDI_FREE 0xFFFFFFFFu
#define VDI_ZERO 0xFFFFFFFEu
typedef struct {
    const char *path;
    fh_t h;
    uint32_t type, off_blocks, off_data, block, extra, nblocks;
    uint64_t size;
    unsigned char uuid[16], link[16];
    uint32_t *map;
} vdi_t;

static int vdi_open(vdi_t *v, const char *path)
{
    unsigned char hd[0x1C8];
    memset(v, 0, sizeof *v);
    v->path = path;
    v->h = open_ro(path);
    if (v->h == FH_BAD) {
        fprintf(stderr, "vdi2vhd: cannot open %s (missing, or open for writing by vslop?)\n", base(path));
        return 0;
    }
    if (!pread_all(v->h, hd, sizeof hd, 0) || le32(hd + 0x40) != 0xBEDA107Fu ||
        (le32(hd + 0x44) >> 16) != 1) {
        fprintf(stderr, "vdi2vhd: %s is not a VDI image (version 1.x)\n", base(path));
        return 0;
    }
    v->type = le32(hd + 0x4C);
    v->off_blocks = le32(hd + 0x154);
    v->off_data = le32(hd + 0x158);
    v->size = le64(hd + 0x170);
    v->block = le32(hd + 0x178);
    v->extra = le32(hd + 0x17C);
    v->nblocks = le32(hd + 0x180);
    memcpy(v->uuid, hd + 0x188, 16);
    memcpy(v->link, hd + 0x1A8, 16);
    if (v->type < 1 || v->type > 4 || v->block != (1u << 20) || v->extra > (1u << 20) ||
        v->nblocks == 0 || v->nblocks > (16u << 20) ||
        (uint64_t)v->nblocks * v->block < v->size) {
        fprintf(stderr, "vdi2vhd: %s: unsupported header (type %u, block %u, extra %u, %u blocks, %llu bytes)\n",
                base(path), v->type, v->block, v->extra, v->nblocks, (unsigned long long)v->size);
        return 0;
    }
    v->map = malloc((size_t)v->nblocks * 4);
    if (!v->map || !pread_all(v->h, v->map, (size_t)v->nblocks * 4, v->off_blocks)) {
        fprintf(stderr, "vdi2vhd: %s: cannot read its block map\n", base(path));
        return 0;
    }
    for (uint32_t i = 0; i < v->nblocks; i++) {
        uint32_t e = le32((unsigned char *)&v->map[i]);
        if (e < VDI_ZERO && e >= v->nblocks) {
            fprintf(stderr, "vdi2vhd: %s: block %u points outside the image (%u)\n", base(path), i, e);
            return 0;
        }
        v->map[i] = e;
    }
    return 1;
}

static void uuid_txt(const unsigned char *u, char out[37])
{
    /* VirtualBox stores RTUUID: the first three fields little-endian */
    snprintf(out, 37, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", le32(u),
             u[4] | u[5] << 8, u[6] | u[7] << 8, u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

/* ---- VHD ---- */
static uint32_t vhd_checksum(const unsigned char *p, size_t n)
{
    uint32_t s = 0;
    for (size_t i = 0; i < n; i++)
        s += p[i];
    return ~s;
}

/* The spec's CHS calculation (appendix "CHS calculation"). */
static void vhd_geometry(uint64_t size, unsigned char *p)
{
    uint64_t total = size / 512;
    uint32_t spt, heads, cth;
    if (total > 65535ull * 16 * 255)
        total = 65535ull * 16 * 255;
    if (total >= 65535ull * 16 * 63) {
        spt = 255;
        heads = 16;
        cth = (uint32_t)(total / spt);
    } else {
        spt = 17;
        cth = (uint32_t)(total / spt);
        heads = (cth + 1023) / 1024;
        if (heads < 4)
            heads = 4;
        if (cth >= heads * 1024 || heads > 16) {
            spt = 31;
            heads = 16;
            cth = (uint32_t)(total / spt);
        }
        if (cth >= heads * 1024) {
            spt = 63;
            heads = 16;
            cth = (uint32_t)(total / spt);
        }
    }
    uint32_t cyl = cth / heads;
    p[0] = (unsigned char)(cyl >> 8);
    p[1] = (unsigned char)cyl;
    p[2] = (unsigned char)heads;
    p[3] = (unsigned char)spt;
}

static void vhd_footer(unsigned char f[512], uint64_t size, const unsigned char id[16])
{
    memset(f, 0, 512);
    memcpy(f, "conectix", 8);
    be32(f + 8, 2);              /* features: reserved bit */
    be32(f + 12, 0x00010000);    /* format version */
    be64(f + 16, 512);           /* the dynamic header */
    be32(f + 24, (uint32_t)(time(NULL) - 946684800)); /* since 2000-01-01 */
    /* Creator "win ": the footer's size is the disk's size (Hyper-V's
     * reading; qemu also takes the size from the footer for "win "), not
     * the CHS geometry, which cannot express most sizes exactly. */
    memcpy(f + 28, "win ", 4);
    be32(f + 32, 0x000a0000);    /* creator version */
    memcpy(f + 36, "Wi2k", 4);
    be64(f + 40, size);
    be64(f + 48, size);
    vhd_geometry(size, f + 56);
    be32(f + 60, 3);             /* dynamic */
    memcpy(f + 68, id, 16);
    be32(f + 64, vhd_checksum(f, 512));
}

static int is_zero(const unsigned char *p, size_t n)
{
    const uint64_t *q = (const uint64_t *)p;
    for (size_t i = 0; i < n / 8; i++)
        if (q[i])
            return 0;
    return 1;
}

/* Returns 0 on success. */
int vdi2vhd(const char *out, int nsrc, char **src)
{
    static vdi_t chain[MAX_CHAIN];
    int n = 0, rc = 1;
    fh_t o = FH_BAD;
    unsigned char *buf = NULL, *bat = NULL;
    char a[37], b[37];

    if (nsrc < 1 || nsrc > MAX_CHAIN) {
        fprintf(stderr, "vdi2vhd: 1 to %d source images\n", MAX_CHAIN);
        return 1;
    }
    for (n = 0; n < nsrc; n++) {
        if (!vdi_open(&chain[n], src[n]))
            goto done;
        uuid_txt(chain[n].uuid, a);
        printf("vdi2vhd: %s: %s image, %llu MB, %u blocks, uuid %s\n", base(src[n]),
               chain[n].type == 4 ? "differencing" : chain[n].type == 2 ? "fixed" : "dynamic",
               (unsigned long long)(chain[n].size >> 20), chain[n].nblocks, a);
        if (n > 0 && memcmp(chain[n - 1].link, chain[n].uuid, 16)) {
            uuid_txt(chain[n - 1].link, b);
            fprintf(stderr, "vdi2vhd: %s's parent is %s, not %s (%s)\n", base(src[n - 1]), b, base(src[n]), a);
            goto done;
        }
    }
    if (chain[n - 1].type == 4) {
        uuid_txt(chain[n - 1].link, b);
        fprintf(stderr, "vdi2vhd: %s is a differencing image: give its parent (uuid %s) after it\n",
                base(src[n - 1]), b);
        goto done;
    }
    uint64_t size = chain[0].size;
    if (size > VHD_MAX_BYTES || size < VHD_BLOCK || size % 512) {
        fprintf(stderr, "vdi2vhd: disk size %llu bytes is not possible in a VHD\n",
                (unsigned long long)size);
        goto done;
    }
    uint32_t entries = (uint32_t)((size + VHD_BLOCK - 1) / VHD_BLOCK);
    size_t bat_bytes = ((size_t)entries * 4 + 511) & ~(size_t)511;
    bat = malloc(bat_bytes);
    buf = malloc(512 + VHD_BLOCK);
    if (!bat || !buf)
        goto done;
    memset(bat, 0xFF, bat_bytes);

    o = open_new(out);
    if (o == FH_BAD) {
        fprintf(stderr, "vdi2vhd: cannot create %s (it must not exist)\n", base(out));
        goto done;
    }
    unsigned char id[16], footer[512], dyn[1024];
    srand((unsigned)time(NULL) ^ (unsigned)(uintptr_t)&id);
    for (int i = 0; i < 16; i++)
        id[i] = (unsigned char)(rand() >> 7);
    id[6] = (unsigned char)((id[6] & 0x0F) | 0x40);
    id[8] = (unsigned char)((id[8] & 0x3F) | 0x80);
    vhd_footer(footer, size, id);
    memset(dyn, 0, sizeof dyn);
    memcpy(dyn, "cxsparse", 8);
    be64(dyn + 8, ~0ull);
    be64(dyn + 16, 1536);         /* BAT */
    be32(dyn + 24, 0x00010000);
    be32(dyn + 28, entries);
    be32(dyn + 32, VHD_BLOCK);
    be32(dyn + 36, vhd_checksum(dyn, sizeof dyn));
    uint64_t pos = 1536 + bat_bytes; /* next block (sector aligned) */
    uint64_t stored = 0, last_note = 0;
    memset(buf, 0xFF, 512);          /* every sector of a stored block is present */
    unsigned char *data = buf + 512;

    for (uint32_t blk = 0; blk < entries; blk++) {
        uint64_t start = (uint64_t)blk * VHD_BLOCK;
        size_t want = size - start < VHD_BLOCK ? (size_t)(size - start) : VHD_BLOCK;
        memset(data, 0, VHD_BLOCK);
        int any = 0;
        for (size_t part = 0; part < want; part += (1u << 20)) {
            uint64_t vb = (start + part) >> 20; /* the VDI's 1 MB block */
            size_t len = want - part < (1u << 20) ? want - part : (1u << 20);
            for (int k = 0; k < n; k++) {
                vdi_t *v = &chain[k];
                uint32_t e = vb < v->nblocks ? v->map[vb] : VDI_ZERO;
                if (e == VDI_FREE && k + 1 < n)
                    continue;
                if (e >= VDI_ZERO)
                    break; /* zeros (or unallocated in the base) */
                uint64_t off = v->off_data + (uint64_t)e * (v->block + v->extra) + v->extra;
                if (!pread_all(v->h, data + part, len, off)) {
                    fprintf(stderr, "vdi2vhd: %s: read error at block %llu\n", base(v->path),
                            (unsigned long long)vb);
                    goto done;
                }
                any = 1;
                break;
            }
        }
        if (!any || is_zero(data, VHD_BLOCK))
            continue;
        if (!pwrite_all(o, buf, 512 + VHD_BLOCK, pos)) {
            fprintf(stderr, "vdi2vhd: write error (disk full?)\n");
            goto done;
        }
        be32(bat + (size_t)blk * 4, (uint32_t)(pos / 512));
        pos += 512 + VHD_BLOCK;
        stored++;
        if (stored * 2 - last_note >= 1024) {
            last_note = stored * 2;
            printf("vdi2vhd: %u of %u blocks read, %llu MB stored\n", blk + 1, entries,
                   (unsigned long long)(stored * 2));
            fflush(stdout);
        }
    }
    if (!pwrite_all(o, footer, 512, 0) || !pwrite_all(o, dyn, sizeof dyn, 512) ||
        !pwrite_all(o, bat, bat_bytes, 1536) || !pwrite_all(o, footer, 512, pos)) {
        fprintf(stderr, "vdi2vhd: write error (disk full?)\n");
        goto done;
    }
    printf("vdi2vhd: %s: %llu MB disk, %llu MB stored in %llu blocks\n", base(out),
           (unsigned long long)(size >> 20), (unsigned long long)(stored * 2),
           (unsigned long long)stored);
    rc = 0;
done:
    for (int k = 0; k < n && k < nsrc; k++) {
        if (chain[k].h != FH_BAD)
            close_fh(chain[k].h);
        free(chain[k].map);
    }
    if (n < nsrc && n >= 0 && chain[n].h != FH_BAD && chain[n].path) {
        close_fh(chain[n].h);
        free(chain[n].map);
    }
    if (o != FH_BAD) {
        close_fh(o);
        if (rc)
            remove_file(out);
    }
    free(buf);
    free(bat);
    return rc;
}

#ifdef VDI2VHD_MAIN
int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: vdi2vhd OUT.vhd TOP.vdi [PARENT.vdi ...]\n");
        return 1;
    }
    return vdi2vhd(argv[1], argc - 2, argv + 2);
}
#endif
