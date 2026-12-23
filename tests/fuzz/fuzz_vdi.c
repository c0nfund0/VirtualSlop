// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * fuzz_vdi.c - libFuzzer harness for VirtualBox disks (src/disk/disk_vdi.c and
 * src/disk/disk_vbox.c): untrusted .vdi images, snapshot chains of them and .vbox
 * machine files given to -hda.
 *
 * Input: u8 cfg, then up to five files, each a u24 length and its bytes, in
 * a small in-memory file system:
 *   0 /vm/m.vbox   1 /vm/a.vdi   2 /vm/Snapshots/b.vdi
 *   3 /vm/Snapshots/c.vdi        4 /d.vdi
 * (a zero length = no such file), then operations { u8 kind (bit 0: write),
 * u32 offset, u16 length } that go through vdi_rw() the way disk_rw() calls
 * it, with disk_rw()'s bounds check first (lba + count <= nsec).
 * cfg bit 0: -hda is m.vbox, else file 1 + (cfg >> 1 & 3); bit 4:
 * -vbox-snapshot S; bit 5: opened for writing (as -hda is).
 *
 * vdi_open() refusing (die()) is the expected outcome for most inputs and is
 * not a finding; anything ASan/UBSan reports is, and so is a broken rule,
 * which aborts: a write through a handle opened read-only, a handle left
 * open for writing other than the disk's own, one at all when the guest's
 * writes go to memory, or any file other than the disk's own changed.
 */
#define _GNU_SOURCE
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "disk/disk_vdi.h"   /* -Isrc; disk_vdi.c, disk_vbox.c and core/log.c are built below */
static jmp_buf fz_jmp;
void die(const char *fmt, ...)
{
#ifdef FZ_VERBOSE
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
#endif
    (void)fmt;
    longjmp(fz_jmp, 1);
}

#define FZ_NF 5
#define FZ_CAP (1u << 20)
static const char *const fz_name[FZ_NF] = { "/vm/m.vbox", "/vm/a.vdi", "/vm/Snapshots/b.vdi", "/vm/Snapshots/c.vdi", "/d.vdi" };
static uint8_t *fz_p[FZ_NF], *fz_orig[FZ_NF];
static uint64_t fz_n[FZ_NF], fz_on[FZ_NF];
static int fz_present[FZ_NF];
#define FZ_NH 64
static struct { int open, file, rw; } fz_h[FZ_NH];

/* "/a/./b//c/../d" -> "/a/b/d"; relative paths are taken from "/" */
static void fz_canon(const char *in, char *out, size_t cap)
{
    char tmp[512];
    size_t k = 0;
    if (snprintf(tmp, sizeof tmp, "/%s", in) >= (int)sizeof tmp) { out[0] = 0; return; }
    out[0] = 0;
    for (char *seg = strtok(tmp, "/\\"); seg; seg = strtok(NULL, "/\\")) {
        if (!strcmp(seg, ".")) continue;
        if (!strcmp(seg, "..")) { while (k && out[k - 1] != '/') k--; if (k) k--; out[k] = 0; continue; }
        size_t l = strlen(seg);
        if (k + l + 2 > cap) { out[0] = 0; return; }
        out[k++] = '/'; memcpy(out + k, seg, l); k += l; out[k] = 0;
    }
    if (!k) { out[0] = '/'; out[1] = 0; }
}

int host_open(HostFile *f, const char *path, int rw, int *ro)
{
    char c[512];
    fz_canon(path, c, sizeof c);
    *ro = 0;
    for (int i = 0; i < FZ_NF; i++) {
        if (!fz_present[i] || strcmp(c, fz_name[i])) continue;
        /* Windows' share rules (vslop.c opens with FILE_SHARE_READ): no
         * second handle to a file if either writes; rw falls back to ro */
        for (int h = 0; h < FZ_NH; h++)
            if (fz_h[h].open && fz_h[h].file == i && (rw || fz_h[h].rw)) {
                if (!rw || fz_h[h].rw) return 0;
                rw = 0; *ro = 1;
            }
        for (int h = 0; h < FZ_NH; h++)
            if (!fz_h[h].open) { fz_h[h].open = 1; fz_h[h].file = i; fz_h[h].rw = rw; *f = h; return 1; }
        return 0;
    }
    return 0;
}
void host_close(HostFile f) { if (!fz_h[f].open) abort(); fz_h[f].open = 0; }
uint64_t host_size(HostFile f) { return fz_n[fz_h[f].file]; }
int host_file_id(HostFile f, uint64_t id[2]) { (void)f; (void)id; return 0; }   /* no file ids: a reopen compares sizes and headers only */
int host_pread(HostFile f, uint64_t off, void *buf, uint32_t n)
{
    int i = fz_h[f].file;
    if (!fz_h[f].open) abort();
    if (off > fz_n[i] || n > fz_n[i] - off) return 0;
    memcpy(buf, fz_p[i] + off, n);
    return 1;
}
int host_pwrite(HostFile f, uint64_t off, const void *buf, uint32_t n)
{
    int i = fz_h[f].file;
    if (!fz_h[f].open || !fz_h[f].rw) abort();   /* a write through a read-only handle */
    if (off > FZ_CAP || n > FZ_CAP - off) return 0;
    if (off > fz_n[i]) memset(fz_p[i] + fz_n[i], 0, off - fz_n[i]);
    memcpy(fz_p[i] + off, buf, n);
    if (off + n > fz_n[i]) fz_n[i] = off + n;
    return 1;
}
/* the disk-safety contract, on the in-memory files: a punched range reads
 * as zeros (src/core/base.h) */
int host_io_error(void) { return HOST_IO_OK; }
uint64_t host_free_space(const char *path, char *vol, size_t voln) { (void)path; if (vol && voln) vol[0] = 0; return UINT64_MAX; }
int host_punch(HostFile f, uint64_t off, uint64_t n)
{
    int i = fz_h[f].file;
    if (!fz_h[f].open || !fz_h[f].rw) abort();   /* TRIM through a read-only handle */
    if (off >= fz_n[i]) return 1;
    if (n > fz_n[i] - off) n = fz_n[i] - off;
    memset(fz_p[i] + off, 0, (size_t)n);
    return 1;
}
uint64_t host_alloc_size(HostFile f) { return fz_n[fz_h[f].file]; }
int host_truncate(HostFile f, uint64_t size) { if (size > FZ_CAP) return 0; fz_n[fz_h[f].file] = (uint32_t)size; return 1; }
int host_flush(HostFile f) { (void)f; return 1; }
int host_path_exists(const char *path)
{
    char c[512];
    fz_canon(path, c, sizeof c);
    for (int i = 0; i < FZ_NF; i++) if (fz_present[i] && !strcmp(c, fz_name[i])) return 1;
    return 0;
}
int host_list_dir(const char *dir, int (*fn)(void *ctx, const char *name), void *ctx)
{
    char c[512];
    fz_canon(dir, c, sizeof c);
    for (int i = 0; i < FZ_NF; i++) {
        if (!fz_present[i]) continue;
        const char *slash = strrchr(fz_name[i], '/');
        size_t dl = (size_t)(slash - fz_name[i]);
        int match = dl ? strlen(c) == dl && !memcmp(c, fz_name[i], dl) : !strcmp(c, "/");
        if (match && !fn(ctx, slash + 1)) break;
    }
    return 1;
}

#ifdef FZ_VERBOSE   /* -DFZ_VERBOSE: vslop's messages, to see what an input does */
#include "disk/disk_vdi.c"
#include "disk/disk_vbox.c"
#include "disk/disk_snap.c"      /* snapshots.cfg next to an image (none in these inputs) */
#include "core/vslop_config.c"
#include "core/log.c"
#else
static int fz_fprintf(FILE *f, const char *fmt, ...) { (void)f; (void)fmt; return 0; }   /* quiet */
#define fprintf fz_fprintf
#include "disk/disk_vdi.c"
#include "disk/disk_vbox.c"
#include "disk/disk_snap.c"      /* snapshots.cfg next to an image (none in these inputs) */
#include "core/vslop_config.c"
#include "core/log.c"     /* vlog(): quiet too */
#undef fprintf
#endif

static uint8_t fz_buf[1 << 20];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!fz_p[0])
        for (int i = 0; i < FZ_NF; i++) { fz_p[i] = malloc(FZ_CAP); fz_orig[i] = malloc(FZ_CAP); }
    if (size < 1) return 0;
    int cfg = data[0];
    data++; size--;
    for (int i = 0; i < FZ_NF; i++) {
        uint32_t L = 0;
        if (size >= 3) { L = (uint32_t)(data[0] | data[1] << 8 | data[2] << 16); data += 3; size -= 3; }
        if (L > size) L = (uint32_t)size;
        if (L > FZ_CAP) L = FZ_CAP;
        memcpy(fz_p[i], data, L);
        memcpy(fz_orig[i], data, L);
        fz_n[i] = fz_on[i] = L;
        fz_present[i] = L > 0;
        data += L; size -= L;
    }
    memset(fz_h, 0, sizeof fz_h);
    vdi_snapshot = (cfg & 0x10) ? "S" : NULL;
    vdi_snapshot_used = 0;
    const char *top = (cfg & 1) ? fz_name[0] : fz_name[1 + (cfg >> 1 & 3)];
    static Disk d;
    memset(&d, 0, sizeof d);
    d.ssz = 512;
    if (setjmp(fz_jmp)) {   /* refused: free what vdi_open() made */
        vdi_release_all();
        return 0;
    }
    if (!vdi_open(&d, top, (cfg & 0x20) != 0)) { vdi_release_all(); return 0; }
#ifdef FZ_VERBOSE
    fprintf(stderr, "opened %s: %llu sectors, %s\n", top, (unsigned long long)d.nsec, d.vdi->mem ? "overlay" : d.ro ? "ro" : "rw");
#endif
    /* the rules: only the disk's own file open for writing, and none when
     * the guest's writes go to memory */
    for (int h = 0; h < FZ_NH; h++)
        if (fz_h[h].open && fz_h[h].rw && (h != d.h || d.vdi->mem)) abort();
    /* writable as asked unless the guest's writes go to memory (every file here can be written) */
    if ((cfg & 0x20) && !d.vdi->mem && d.ro) abort();
    int own = fz_h[d.h].file;
    while (size >= 7) {
        int wr = data[0] & 1;
        uint32_t off = (uint32_t)(data[1] | data[2] << 8 | data[3] << 16 | (uint32_t)data[4] << 24);
        uint32_t n = (uint32_t)(data[5] | data[6] << 8);
        data += 7; size -= 7;
        uint64_t lba = off / 512, cnt = (n + 511) / 512;
        if (!cnt || lba > d.nsec || cnt > d.nsec - lba || (wr && d.ro)) continue;   /* disk_rw()'s check */
        if (data[-7] & 2) {   /* TRIM of the range (disk_discard()'s VDI part), then it must read the same twice */
            if (d.ro) continue;
            vdi_discard(&d, lba * 512, cnt * 512);
            static uint8_t a2[1 << 20];
            if (vdi_rw(&d, lba * 512, fz_buf, (uint32_t)cnt * 512, 0) && vdi_rw(&d, lba * 512, a2, (uint32_t)cnt * 512, 0) &&
                memcmp(fz_buf, a2, cnt * 512)) abort();
            continue;
        }
        if (wr) for (uint32_t i = 0; i < cnt * 512; i++) fz_buf[i] = (uint8_t)(i + off);
        int okw = vdi_rw(&d, lba * 512, fz_buf, (uint32_t)cnt * 512, wr);
        if (wr && okw) {   /* a write that succeeded reads back (also into slots a TRIM freed) */
            static uint8_t rb[1 << 20];
            if (vdi_rw(&d, lba * 512, rb, (uint32_t)cnt * 512, 0))
                for (uint32_t i = 0; i < cnt * 512; i++) if (rb[i] != (uint8_t)(i + off)) abort();
        }
    }
    for (int i = 0; i < FZ_NF; i++)   /* nothing else written */
        if ((i != own || d.vdi->mem || d.ro) && (fz_n[i] != fz_on[i] || memcmp(fz_p[i], fz_orig[i], fz_n[i]))) abort();
    vdi_release_all();
    return 0;
}
