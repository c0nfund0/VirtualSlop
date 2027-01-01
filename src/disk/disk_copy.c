/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_copy.c - see disk_copy.h. */
#include "disk/disk_copy.h"
#include "core/base.h"
#include "bios/bios_disk.h"
#include "disk/disk_vdi.h"
#include "disk/disk_snap.h"
#include "disk/vdi_diff.h"
#include "disk/disk_chain.h"
#include "disk/vhd_write.h"
#include "disk/disk_vhd.h"
#include "disk/disk_vhdx.h"
#include "disk/disk_vhdx_host.h"
#include <time.h>
#include "core/vslop_config.h"
#include "core/term_filter.h"
#include "disk/img_read.h"

#define DC_CHUNK VDI_DIFF_BLOCK   /* 1 MB: one VDI block per read */

#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 3, 4)))   /* %llu, as the codebase's vsnprintf() takes it there */
#elif defined(__GNUC__)
__attribute__((format(printf, 3, 4)))
#endif
static int dc_fail(char *err, size_t errn, const char *fmt, ...);
static int dc_fail(char *err, size_t errn, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(err, errn, fmt, a);
    va_end(a);
    return 0;
}
static char *dc_join(const char *dir, const char *name) { return dsnap_resolve(dir, name); }

/* ------------------------------------------------------------ the source */
/* The image the VM runs on for the disk vm.cfg names as src: its current
 * image when snapshots.cfg lists it, else src itself (malloc'ed). */
static char *dc_current(const char *src_dir, const DsTree *t, const char *src, char *err, size_t errn)
{
    dsnap_trust_disk(src);   /* vm.cfg names it: it may be anywhere (AUD-02) */
    for (int d = 0; t && d < t->ndisk; d++) {
        char *p = dsnap_resolve(src_dir, t->disk[d]);
        int same = p && dsnap_same_path(p, src);
        free(p);
        if (!same) continue;
        const DsImage *im = dsnap_image(t, t->top[d]);
        if (!im || !dsnap_image_allowed(src_dir, im)) {
            dc_fail(err, errn, "%s names the current image of %s outside the VM's folder; vslop does not open it (SECURITY.md AUD-02)",
                    DSNAP_FILE, src);
            return NULL;
        }
        return dsnap_resolve(src_dir, im->path);
    }
    return dsnap_resolve("", src);
}
static int dc_open(Disk *d, const char *path, char *err, size_t errn)
{
    if (!host_path_exists(path)) return dc_fail(err, errn, "the disk %s is missing", path);
    if (!disk_open(d, path, 0, 512)) return dc_fail(err, errn, "cannot open %s (in use: is the VM running?)", path);
    return 1;
}
static void dc_close(Disk *d)
{
    vhd_detach(d);
    vhdx_detach(d);
    if (!d->vdi && d->present) host_close(d->h);
    vdi_release_all();
    free(d->path);
    memset(d, 0, sizeof *d);
}
/* the bytes the copy can take: what the chain's files hold, at most the disk */
static uint64_t dc_need(const Disk *d)
{
    uint64_t n = 0, size = d->nsec * 512;
    if (!d->vdi) n = host_alloc_size(d->h);
    for (const Vdi *v = d->vdi; v; v = v->parent) {
        if (v->mem) continue;
        if (v->raw) n += v->has_h ? host_alloc_size(v->h) : size;
        else n += (uint64_t)v->nalloc * v->bsize;
    }
    return n < size ? n + (size / VDI_DIFF_BLOCK + 1) * 4 + 4096 : size + (size / VDI_DIFF_BLOCK + 1) * 4 + 4096;
}
static int dc_is_vdi(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && (!strcmp(name + n - 4, ".vdi") || !strcmp(name + n - 4, ".VDI"));
}

/* ------------------------------------------------------------ copying */
void dcopy_progress(DcProg *pg, uint64_t n)
{
    pg->done += n;
    int pct = pg->total ? (int)(pg->done * 100 / pg->total) : 100;
    if (pct > 100) pct = 100;
    if (pg->quiet || pct / 5 == pg->pct / 5) return;
    pg->pct = pct;
    /* the name can be an appliance's member name (ova.c): text from a file,
     * so through term_filter() (C1 controls, bytes 80h-9Fh dropped) */
    TermFilter tf;
    uint8_t ob[TF_SEQ_MAX + 2];
    memset(&tf, 0, sizeof tf);
    printf("%s ", pg->verb ? pg->verb : "copying");
    for (const char *s = pg->name ? pg->name : ""; *s; s++) {
        size_t k = term_filter(&tf, (uint8_t)*s, ob);
        if (k) fwrite(ob, 1, k, stdout);
    }
    printf(": %d%%\n", pct);
    fflush(stdout);
}
#define dc_progress dcopy_progress
static int dc_zero(const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) if (b[i]) return 0;
    return 1;
}

/* a disk opened with disk_open(), as a DcRead source */
typedef struct { Disk *d; const char *path; } DcDiskSrc;
static int dc_disk_read(void *ctx, uint64_t off, uint8_t *buf, uint32_t n, char *err, size_t errn)
{
    DcDiskSrc *s = (DcDiskSrc *)ctx;
    if (!disk_rw(s->d, off / 512, n / 512, buf, 0)) return dc_fail(err, errn, "cannot read %s at %llu", s->path, (unsigned long long)off);
    return 1;
}
static int dc_copy_disk(const char *top, const char *dst, DcProg *pg, char *err, size_t errn)
{
    Disk d;
    memset(&d, 0, sizeof d);
    if (!dc_open(&d, top, err, errn)) return 0;
    DcDiskSrc s = { &d, top };
    int ok = dcopy_write_image(dc_disk_read, &s, d.nsec * 512, dst, pg, err, errn);
    dc_close(&d);
    return ok;
}
/* A ".vhd" name: a new dynamic VHD (vhd_write_dynamic(), as -engine hcs
 * converts), so a VM on a VHD stays one both engines run. */
static int dc_ends(const char *name, const char *ext)
{
    size_t n = strlen(name), m = strlen(ext);
    if (n <= m) return 0;
    for (size_t i = 0; i < m; i++)
        if ((name[n - m + i] | 0x20) != ext[i]) return 0;
    return 1;
}
typedef struct { DcRead rd; void *ctx; DcProg *pg; uint64_t done; char why[300]; HostFile o; } DcVhd;
static int dc_vhd_rd(void *c, uint64_t off, void *buf, uint32_t n)
{
    DcVhd *s = (DcVhd *)c;
    for (uint32_t k = 0; k < n; k += DC_CHUNK) {   /* whole 1 MB pieces, as rd takes them */
        uint32_t m = n - k < DC_CHUNK ? n - k : DC_CHUNK;
        int got = s->rd(s->ctx, off + k, (uint8_t *)buf + k, m, s->why, sizeof s->why);
        if (!got) return 0;
        if (got == 2) memset((uint8_t *)buf + k, 0, m);
    }
    return 1;
}
static int dc_vhd_wr(void *c, uint64_t off, const void *buf, uint32_t n) { return host_pwrite(((DcVhd *)c)->o, off, buf, n); }
static void dc_vhd_prog(void *c, uint64_t done, uint64_t total)
{
    DcVhd *s = (DcVhd *)c;
    (void)total;
    dc_progress(s->pg, done - s->done);
    s->done = done;
}
static int dc_write_vhd(DcRead rd, void *ctx, uint64_t size, const char *dst, DcProg *pg, char *err, size_t errn)
{
    DcVhd s;
    memset(&s, 0, sizeof s);
    s.rd = rd; s.ctx = ctx; s.pg = pg;
    VhdWriteJob j;
    memset(&j, 0, sizeof j);
    j.size = size;
    j.timestamp = (uint32_t)((uint64_t)time(NULL) - 946684800ull);   /* since 2000-01-01 */
    j.rd = dc_vhd_rd; j.rd_ctx = &s; j.wr = dc_vhd_wr; j.wr_ctx = &s; j.progress = dc_vhd_prog; j.progress_ctx = &s;
    int ro = 0;
    if (!host_random(j.id, sizeof j.id)) return dc_fail(err, errn, "no random numbers from the host");
    if (!host_save_file(dst, "", 0) || !host_open(&s.o, dst, 1, &ro)) return dc_fail(err, errn, "cannot create %s", dst);
    char why[300];
    int ok = !ro && vhd_write_dynamic(&j, NULL, why, sizeof why);
    if (ok && !host_flush(s.o)) ok = dc_fail(err, errn, "cannot write %s to the drive", dst);
    else if (!ok) dc_fail(err, errn, "%s: %s", dst, ro ? "cannot be written" : s.why[0] ? s.why : why);
    host_close(s.o);
    return ok;
}
/* A ".vhdx" name: a new dynamic VHDX (disk_vhdx.h), the pieces with data
 * written into it, then closed cleanly (its log empty). */
typedef struct { HostFile o; } DcVhdx;
static int dc_vx_rd(void *c, uint64_t off, void *buf, uint32_t n) { return host_pread(((DcVhdx *)c)->o, off, buf, n); }
static int dc_vx_wr(void *c, uint64_t off, const void *buf, uint32_t n) { return host_pwrite(((DcVhdx *)c)->o, off, buf, n); }
static int dc_vx_fl(void *c) { return host_flush(((DcVhdx *)c)->o); }
static int dc_vx_rs(void *c, uint64_t size) { return host_truncate(((DcVhdx *)c)->o, size); }
static int dc_vx_rnd(void *p, size_t n) { return host_random(p, n); }
static int dc_write_vhdx(DcRead rd, void *ctx, uint64_t size, const char *dst, DcProg *pg, char *err, size_t errn)
{
    size = (size + 511) & ~511ull;   /* whole sectors (a raw source may end in a part one) */
    if (!vhdx_create_file(dst, size, err, errn)) return 0;
    DcVhdx s;
    int ro = 0;
    if (!host_open(&s.o, dst, 1, &ro)) return dc_fail(err, errn, "cannot open %s", dst);
    VhdxIo io = { dc_vx_rd, dc_vx_wr, dc_vx_fl, dc_vx_rs, dc_vx_rnd, host_size(s.o), &s };
    char why[200];
    Vhdx *v = ro ? NULL : vhdx_open(&io, 1, 0, why, sizeof why);
    uint8_t *buf = (uint8_t *)malloc(DC_CHUNK);
    int ok = v && buf;
    if (!ok) dc_fail(err, errn, "%s: %s", dst, ro ? "cannot be written" : !v ? why : "out of memory");
    for (uint64_t off = 0; ok && off < size; off += DC_CHUNK) {
        uint32_t n = (uint32_t)(size - off < DC_CHUNK ? size - off : DC_CHUNK);
        int got = rd(ctx, off, buf, n, err, errn);
        if (!got) ok = 0;
        else if (got != 2 && !dc_zero(buf, n) && !vhdx_write(v, off, buf, n))
            ok = dc_fail(err, errn, "cannot write %s%s", dst, host_io_error() == HOST_IO_FULL ? ": the drive is full" : "");
        dc_progress(pg, n);
    }
    if (v && !vhdx_close(v) && ok) ok = dc_fail(err, errn, "cannot write %s to the drive", dst);
    if (ok && !host_flush(s.o)) ok = dc_fail(err, errn, "cannot write %s to the drive", dst);
    host_close(s.o);
    free(buf);
    return ok;
}
int dcopy_write_image(DcRead rd, void *ctx, uint64_t size, const char *dst, DcProg *pg, char *err, size_t errn)
{
    if (vhdx_is_name(dst)) return dc_write_vhdx(rd, ctx, size, dst, pg, err, errn);
    if (dc_ends(dst, ".vhd")) return dc_write_vhd(rd, ctx, size, dst, pg, err, errn);
    uint64_t nb = (size + DC_CHUNK - 1) / DC_CHUNK;
    int vdi = dc_is_vdi(dst), ro = 0, ok = 1, have_o = 0;
    uint32_t *map = NULL, nalloc = 0;
    VdiHdr hd;
    memset(&hd, 0, sizeof hd);
    HostFile o = 0;   /* (MSVC C4703: set by host_open when have_o) */
    uint8_t *buf = (uint8_t *)malloc(DC_CHUNK);
    if (!buf) ok = dc_fail(err, errn, "out of memory");
    if (ok && vdi) {
        uint8_t u[16];
        const char *why = NULL;
        if (!vdi_uuid_new(u)) ok = dc_fail(err, errn, "no random numbers from the host");
        else if (!vdi_create_dynamic(dst, size, u, err, errn)) ok = 0;
        else if (!(have_o = host_open(&o, dst, 1, &ro)) || ro) ok = dc_fail(err, errn, "cannot open %s", dst);
        else if (!vdi_header(o, &hd, &why) || why || hd.nblocks != nb) ok = dc_fail(err, errn, "%s: the new image does not check", dst);
        else if (!(map = (uint32_t *)malloc(nb * 4 + 4))) ok = dc_fail(err, errn, "out of memory");
        else memset(map, 0xFF, nb * 4);
    } else if (ok) {
        if (!host_save_file(dst, "", 0) || !(have_o = host_open(&o, dst, 1, &ro)) || ro) ok = dc_fail(err, errn, "cannot create %s", dst);
        else if (!host_truncate(o, size)) ok = dc_fail(err, errn, "cannot make %s %llu bytes", dst, (unsigned long long)size);
    }
    for (uint64_t i = 0; ok && i < nb; i++) {
        uint64_t off = i * DC_CHUNK;
        uint32_t n = (uint32_t)(size - off < DC_CHUNK ? size - off : DC_CHUNK);
        int got = rd(ctx, off, buf, n, err, errn);
        if (!got) { ok = 0; break; }
        if (got != 2 && !dc_zero(buf, n)) {
            if (vdi) {
                memset(buf + n, 0, DC_CHUNK - n);   /* a VDI block is whole in the file */
                ok = host_pwrite(o, hd.off_data + (uint64_t)nalloc * DC_CHUNK, buf, DC_CHUNK);
                map[i] = nalloc++;
            } else {
                ok = host_pwrite(o, off, buf, n);
            }
            if (!ok) dc_fail(err, errn, "cannot write %s%s", dst, host_io_error() == HOST_IO_FULL ? ": the drive is full" : "");
        }
        dc_progress(pg, n);
    }
    if (ok && vdi) {   /* the block map and the count, then the data is the image's */
        uint8_t *mb = (uint8_t *)map;
        for (uint64_t i = 0; i < nb; i++) vdi_put32(mb + i * 4, map[i]);
        if (!host_pwrite(o, hd.off_map, mb, (uint32_t)(nb * 4)) || !vdi_pwrite32(o, 0x184, nalloc))
            ok = dc_fail(err, errn, "cannot write %s's block map", dst);
    }
    if (ok && !host_flush(o)) ok = dc_fail(err, errn, "cannot write %s to the drive", dst);
    if (have_o) host_close(o);
    free(map);
    free(buf);
    return ok;
}
static int dc_copy_file(const char *src, const char *dst, DcProg *pg, char *err, size_t errn)
{
    HostFile f;
    int ro = 0;
    if (!host_open(&f, src, 0, &ro)) return dc_fail(err, errn, "cannot open %s%s", src, host_open_why(ro));
    uint64_t n = host_size(f);
    uint8_t *b = n <= DC_FILE_MAX ? (uint8_t *)malloc((size_t)n + 1) : NULL;
    int ok = b && (!n || host_pread(f, 0, b, (uint32_t)n));
    host_close(f);
    if (!ok) { free(b); return dc_fail(err, errn, n > DC_FILE_MAX ? "%s is larger than %u MB" : "cannot read %s", src, DC_FILE_MAX >> 20); }
    ok = host_save_file(dst, b, (size_t)n);
    free(b);
    if (!ok) return dc_fail(err, errn, "cannot write %s", dst);
    dc_progress(pg, n);
    return 1;
}

/* ------------------------------------------------------------ export's source */
struct DcSrc {
    Disk d;                  /* raw, VDI, .vbox: the disk layer */
    int have_d;
    HostFile h;              /* a .vmdk: its file, read through img_read */
    int have_h;
    uint64_t hsize;
    Img *im;
    char *top;               /* the current image */
    uint64_t size;
    int vdi;
};
static int dc_src_pread(void *ctx, uint64_t off, void *buf, uint32_t n)
{
    DcSrc *s = (DcSrc *)ctx;
    return off <= s->hsize && n <= s->hsize - off && host_pread(s->h, off, buf, n);
}
static int dc_src_extent(void *ctx, const char *name, ImgSrc *out, char *err, size_t errn)
{
    (void)ctx; (void)out;
    return dc_fail(err, errn, "the VMDK is a descriptor naming the extent file %.80s: vslop exports one-file VMDKs "
                              "(monolithicSparse, streamOptimized); convert it first (qemu-img convert -O vmdk)", name);
}
DcSrc *dcopy_src_open(const char *src_dir, const char *disk, char *err, size_t errn)
{
    DcSrc *s = (DcSrc *)calloc(1, sizeof *s);
    if (!s) { dc_fail(err, errn, "out of memory"); return NULL; }
    DsTree t;
    char why[400];
    int got = dsnap_load(src_dir, &t, why, sizeof why);
    if (got < 0) { dc_fail(err, errn, "%s", why); free(s); return NULL; }
    if (got && t.pending) {
        dc_fail(err, errn, "a snapshot operation of the VM was interrupted (%s); run vslop -snapshot \"%s\" repair first", t.pending, src_dir);
        dsnap_free(&t);
        free(s);
        return NULL;
    }
    s->top = dc_current(src_dir, got ? &t : NULL, disk, err, errn);
    if (got) dsnap_free(&t);
    if (!s->top) { free(s); return NULL; }
    size_t l = strlen(s->top);
    int vmdk = l > 5 && (!strcmp(s->top + l - 5, ".vmdk") || !strcmp(s->top + l - 5, ".VMDK"));
    if (vmdk) {
        int ro = 0;
        if (!host_open(&s->h, s->top, 0, &ro)) { dc_fail(err, errn, "cannot open %s%s", s->top, host_open_why(ro)); dcopy_src_close(s); return NULL; }
        s->have_h = 1;
        s->hsize = host_size(s->h);
        ImgSrc src = { dc_src_pread, s, s->hsize };
        char ie[400];
        ie[0] = 0;
        s->im = img_open(&src, VDI_MAX_BLOCKS * (uint64_t)VDI_DIFF_BLOCK, 0, dc_src_extent, s, ie, sizeof ie);
        if (!s->im) { dc_fail(err, errn, "%s: %s", s->top, ie); dcopy_src_close(s); return NULL; }
        s->size = img_size(s->im);
    } else {
        if (!dc_open(&s->d, s->top, err, errn)) { dcopy_src_close(s); return NULL; }
        s->have_d = 1;
        s->size = s->d.nsec * 512;
        s->vdi = s->d.vdi ? (s->d.vdi->parent ? 2 : 1) : 0;
    }
    return s;
}
uint64_t dcopy_src_size(const DcSrc *s) { return s->size; }
const char *dcopy_src_image(const DcSrc *s) { return s->top; }
int dcopy_src_vdi(const DcSrc *s) { return s->vdi; }
int dcopy_src_read(void *ctx, uint64_t off, uint8_t *buf, uint32_t n, char *err, size_t errn)
{
    DcSrc *s = (DcSrc *)ctx;
    if (off > s->size || n > s->size - off || n % 512) return dc_fail(err, errn, "a read past the disk's end");
    if (s->im) {
        if (img_hole(s->im, off, n)) return 2;
        return img_read(s->im, off, buf, n, err, errn);
    }
    if (!disk_rw(&s->d, off / 512, n / 512, buf, 0)) return dc_fail(err, errn, "cannot read %s at %llu", s->top, (unsigned long long)off);
    return 1;
}
void dcopy_src_close(DcSrc *s)
{
    if (!s) return;
    img_close(s->im);
    if (s->have_h) host_close(s->h);
    if (s->have_d) dc_close(&s->d);
    free(s->top);
    free(s);
}

/* ------------------------------------------------------------ the folder */
typedef struct { const char *dir; int bad, depth; } DcRm;
static int dc_rm_one(void *ctx, const char *name);
static int dc_rm_one(void *ctx, const char *name)
{
    DcRm *r = (DcRm *)ctx;
    char *p = dc_join(r->dir, name);
    if (p && !dsnap_host->remove(p) && !strcmp(name, DSNAP_DIR) && r->depth == 0) {   /* a linked clone's Snapshots folder: its files */
        DcRm s = { p, 0, 1 };
        if (!host_list_dir(p, dc_rm_one, &s) || s.bad || !dsnap_host->rmdir(p)) r->bad = 1;
    } else if (!p || host_path_exists(p)) r->bad = 1;
    free(p);
    return !r->bad;
}
/* tmp and the plain files in it; 1 = gone */
int dcopy_rm_tmp(const char *tmp)
{
    if (!host_path_exists(tmp)) return 1;
    DcRm r = { tmp, 0, 0 };
    if (!host_list_dir(tmp, dc_rm_one, &r) || r.bad) return 0;
    return dsnap_host->rmdir(tmp);
}

/* ------------------------------------------------------------ linked */
/* the source snapshot's image for the disk vm.cfg names as disk, in t */
static const DsImage *dc_link_image(const char *src_dir, const DsTree *t, const DsSnap *S, const char *disk, char **abs)
{
    for (int d = 0; d < t->ndisk; d++) {
        char *p = dsnap_resolve(src_dir, t->disk[d]);
        int same = p && dsnap_same_path(p, disk);
        free(p);
        if (!same) continue;
        const DsImage *I = dsnap_image(t, S->img[d]);
        dsnap_trust_disk(disk);   /* vm.cfg names it: it may be anywhere (AUD-02) */
        if (!I || !dsnap_image_allowed(src_dir, I)) return NULL;
        *abs = dsnap_resolve(src_dir, I->path);
        return *abs ? I : NULL;
    }
    return NULL;
}
static int dc_link_load(const char *src_dir, const char *snap, DsTree *t, const DsSnap **S, char *err, size_t errn)
{
    char why[400];
    int got = dsnap_load(src_dir, t, why, sizeof why);
    if (got < 0) return dc_fail(err, errn, "%s", why);
    if (!got) return dc_fail(err, errn, "the VM has no snapshots: a linked clone builds on one");
    if (t->pending) { dsnap_free(t); return dc_fail(err, errn, "a snapshot operation of the VM was interrupted (%s); run vslop -snapshot \"%s\" repair first", t->pending, src_dir); }
    if (!(*S = dsnap_find(t, snap))) { dsnap_free(t); return dc_fail(err, errn, "the VM has no snapshot named \"%s\"", snap); }
    if (!strcmp((*S)->name, DSNAP_SAVED)) {   /* the next start resumes from it and deletes it */
        dsnap_free(t);
        return dc_fail(err, errn, "\"%s\" is the VM's saved state, used up at its next start; a linked clone needs a snapshot that stays", DSNAP_SAVED);
    }
    return 1;
}
int dcopy_linked_image(const char *src_dir, const char *snap, const char *disk, char *out, size_t n, char *err, size_t errn)
{
    DsTree t;
    const DsSnap *S;
    if (!dc_link_load(src_dir, snap, &t, &S, err, errn)) return 0;
    char *abs = NULL;
    const DsImage *I = dc_link_image(src_dir, &t, S, disk, &abs);
    int ok = I && strlen(abs) < n;
    if (ok) snprintf(out, n, "%s", abs);
    else dc_fail(err, errn, "%s is not one of the disks of snapshot \"%s\" (added after it?), or its image is outside the VM's folder", disk, snap);
    free(abs);
    dsnap_free(&t);
    return ok;
}
/* the clone's differencing images and snapshots.cfg in p->tmp_dir, and the
 * source's record of it (before the rename: a clone cut off leaves a
 * stale record, ignored, never a clone without one) */
static int dc_link_build(const DcPlan *p, char *err, size_t errn)
{
    DsTree t, c;
    const DsSnap *S;
    char *want = p->dst_name ? dsnap_link_dir(p->src_dir, p->dst_name) : NULL;
    int beside = want && dsnap_same_path(want, p->dst_dir);
    free(want);
    if (!beside) return dc_fail(err, errn, "a linked clone goes into the folder next to its source's (the same library)");
    if (!dc_link_load(p->src_dir, p->linked, &t, &S, err, errn)) return 0;
    static DsImage img[2 * DSNAP_MAX_DISKS];
    DsSnap snap;
    memset(&c, 0, sizeof c);
    memset(img, 0, sizeof img);
    memset(&snap, 0, sizeof snap);
    char *own[3 * DSNAP_MAX_DISKS + 4] = { NULL };
    int nown = 0, nd = 0, ok = 1;
    char *dir = dc_join(p->tmp_dir, DSNAP_DIR);
    if (!dir || !dsnap_host->mkdir(dir)) ok = dc_fail(err, errn, "cannot create %s", dir ? dir : DSNAP_DIR);
    for (int i = 0; ok && i < p->njob; i++) {
        const DcJob *j = &p->job[i];
        if (j->kind != DC_LINK) continue;
        if (nd >= DSNAP_MAX_DISKS) { ok = dc_fail(err, errn, "more than %d disks", DSNAP_MAX_DISKS); break; }
        char *abs = NULL;
        const DsImage *I = dc_link_image(p->src_dir, &t, S, j->src, &abs);
        if (!I) { free(abs); ok = dc_fail(err, errn, "%s is not an image of snapshot \"%s\"", j->src, p->linked); break; }
        own[nown++] = abs;
        uint8_t pu[16], pm[16];
        uint64_t size = I->size;
        memcpy(pu, I->uuid, 16); memcpy(pm, I->uuid, 16);
        HostFile h = 0;
        int vx = 0;   /* a VHD or VHDX: the clone's image of its format, on h (disk_chain.h) */
        if (!I->raw) {
            int ro = 0;
            char why[600];
            if (!host_open(&h, abs, 0, &ro)) { ok = dc_fail(err, errn, "cannot open %s%s", abs, host_open_why(ro)); break; }
            vx = vxc_kind_file(h);
            int got = vx ? vxc_ids(h, pu, pm, &size, why, sizeof why) : vdi_ids(h, pu, pm, &size, why, sizeof why);
            if (!vx || !got) host_close(h);
            if (!got) { ok = dc_fail(err, errn, "%s: %s", abs, why); break; }
            if (memcmp(pu, I->uuid, 16)) {
                if (vx) host_close(h);
                ok = dc_fail(err, errn, "%s is not the image %s lists (its UUID differs)", abs, DSNAP_FILE);
                break;
            }
        }
        DsImage *b = &img[2 * nd], *o = &img[2 * nd + 1];
        b->id = 2 * nd + 1; b->parent = 0; b->raw = I->raw; memcpy(b->uuid, I->uuid, 16); b->size = I->size; b->mtime = I->mtime;
        memcpy(b->hash, I->hash, DSNAP_HASH_LEN); b->have_hash = I->have_hash;   /* the clone names the source's file: same content, same identity */
        b->path = abs;
        o->id = 2 * nd + 2; o->parent = b->id;
        char u[40], rel[64];
        if (!vdi_uuid_new(o->uuid)) { if (vx) host_close(h); ok = dc_fail(err, errn, "no random numbers from the host"); break; }
        dsnap_uuid_text(o->uuid, u);
        snprintf(rel, sizeof rel, "%s/%s.%s", DSNAP_DIR, u, vx == VXC_VHD ? "vhd" : vx == VXC_VHDX ? "vhdx" : "vdi");
        char *rp = dsnap_resolve("", rel), *ap = dc_join(p->tmp_dir, rel), why[600];
        own[nown++] = rp; own[nown++] = ap;
        if (!rp || !ap) { if (vx) host_close(h); ok = dc_fail(err, errn, "out of memory"); break; }
        o->path = rp;
        /* a VHD's or VHDX's locator holds the path from the new folder's
         * Snapshots to the source's image: the new folder is renamed into
         * place beside the source's (dc_link_build()'s first check), at
         * the same depth, so the relative path stays true */
        int made = vx ? vxc_create_diff(ap, h, abs, o->uuid, why, sizeof why) : vdi_create_diff(ap, size, pu, pm, o->uuid, why, sizeof why);
        if (vx) host_close(h);
        if (!made) { ok = dc_fail(err, errn, "%s", why); break; }
        c.disk[nd] = abs;
        c.top[nd] = o->id;
        snap.img[nd] = b->id;
        nd++;
    }
    char note[300];
    snprintf(note, sizeof note, "A linked clone: its disks build on this snapshot of the VM it was cloned from, which keeps it.");
    char *text = NULL, *back = NULL;
    size_t n = 0;
    if (ok && !nd) ok = dc_fail(err, errn, "the VM has no disk it writes");
    if (ok) {
        c.ndisk = c.ntop = nd;
        c.current = 1;
        c.img = img; c.nimg = 2 * nd;
        snap.id = 1; snap.parent = 0; snap.name = S->name; snap.time = S->time; snap.note = note; snap.linked = 1;
        c.snap = &snap; c.nsnap = 1;
        text = dsnap_format(&c, &n);
        DsTree chk;
        char why[400];
        if (!text || !(back = (char *)malloc(n + 1))) ok = dc_fail(err, errn, "out of memory");
        else {
            memcpy(back, text, n);
            if (!dsnap_parse(back, n, &chk, why, sizeof why)) ok = dc_fail(err, errn, "the new %s does not read back: %s", DSNAP_FILE, why);
            else dsnap_free(&chk);
        }
    }
    char *cf = ok ? dc_join(p->tmp_dir, DSNAP_FILE) : NULL;
    if (ok && (!cf || !host_save_file(cf, text, n))) ok = dc_fail(err, errn, "cannot write the new %s", DSNAP_FILE);
    if (ok && !dsnap_link_add(p->src_dir, S->id, p->dst_name ? p->dst_name : "", err, errn)) ok = 0;
    free(cf); free(text); free(back); free(dir);
    for (int i = 0; i < nown; i++) free(own[i]);
    dsnap_free(&t);
    return ok;
}

int dcopy_clone(const DcPlan *p, char *err, size_t errn)
{
    if (!dsnap_host || !dsnap_host->rename_dir || !dsnap_host->rmdir) return dc_fail(err, errn, "cloning is not built in");
    if (p->njob > DC_JOBS_MAX) return dc_fail(err, errn, "more than %d files to copy", DC_JOBS_MAX);
    if (host_path_exists(p->dst_dir)) return dc_fail(err, errn, "%s exists already", p->dst_dir);
    DsTree t;
    char why[400];
    int got = dsnap_load(p->src_dir, &t, why, sizeof why);
    if (got < 0) return dc_fail(err, errn, "%s", why);
    if (got && t.pending) {
        dc_fail(err, errn, "a snapshot operation of the VM was interrupted (%s); run vslop -snapshot \"%s\" repair first",
                t.pending, p->src_dir);
        dsnap_free(&t);
        return 0;
    }
    /* 1: what each disk is now, and what the copies need */
    char *top[DC_JOBS_MAX] = { NULL };
    uint64_t need = DC_SPARE_BYTES + p->ncfg, total = 0;
    int ok = 1;
    for (int i = 0; ok && i < p->njob; i++) {
        const DcJob *j = &p->job[i];
        if (j->kind == DC_LINK) { if (!p->linked) ok = dc_fail(err, errn, "a linked disk without --linked"); continue; }
        if (j->kind == DC_FILE) {
            HostFile f;
            int ro = 0;
            if (!host_open(&f, j->src, 0, &ro)) { ok = dc_fail(err, errn, "cannot open %s%s", j->src, host_open_why(ro)); break; }
            uint64_t n = host_size(f);
            host_close(f);
            if (n > DC_FILE_MAX) { ok = dc_fail(err, errn, "%s is larger than %u MB", j->src, DC_FILE_MAX >> 20); break; }
            need += n; total += n;
            continue;
        }
        if (!(top[i] = dc_current(p->src_dir, got ? &t : NULL, j->src, err, errn))) { ok = 0; break; }
        Disk d;
        memset(&d, 0, sizeof d);
        if (!dc_open(&d, top[i], err, errn)) { ok = 0; break; }
        need += dc_need(&d);
        total += d.nsec * 512;
        dc_close(&d);
    }
    if (got) dsnap_free(&t);
    char vol[300] = "";
    uint64_t fr = ok ? host_free_space(p->src_dir, vol, sizeof vol) : 0;   /* the library: the new folder's drive */
    if (ok && fr != UINT64_MAX && fr < need)
        ok = dc_fail(err, errn, "the copy needs up to %llu MB on %s (%llu MB for the disks' data and 256 MB to spare); %llu MB are free",
                     (unsigned long long)(need >> 20), vol[0] ? vol : "the drive", (unsigned long long)((need - DC_SPARE_BYTES) >> 20),
                     (unsigned long long)(fr >> 20));
    /* 2: the files, into the temporary folder */
    if (ok && !dcopy_rm_tmp(p->tmp_dir)) ok = dc_fail(err, errn, "an interrupted clone left %s, which cannot be removed; delete it", p->tmp_dir);
    if (ok && (!dsnap_host->mkdir(p->tmp_dir) || host_path_exists(p->dst_dir))) ok = dc_fail(err, errn, "cannot create the folder %s", p->tmp_dir);
    int made = ok;
    DcProg pg = { 0, total, -5, p->quiet, "", NULL };
    for (int i = 0; ok && i < p->njob; i++) {
        const DcJob *j = &p->job[i];
        if (j->kind == DC_LINK) continue;   /* dc_link_build() */
        char *dst = dc_join(p->tmp_dir, j->dst);
        pg.name = j->dst;
        if (!dst) ok = dc_fail(err, errn, "out of memory");
        else if (j->kind == DC_FILE) ok = dc_copy_file(j->src, dst, &pg, err, errn);
        else ok = dc_copy_disk(top[i], dst, &pg, err, errn);
        free(dst);
    }
    if (ok && p->linked) ok = dc_link_build(p, err, errn);
    /* 3: vm.cfg, and the folder under its name */
    char *cfg = ok ? dc_join(p->tmp_dir, "vm.cfg") : NULL;
    if (ok && (!cfg || !host_save_file(cfg, p->cfg, p->ncfg))) ok = dc_fail(err, errn, "cannot write the new vm.cfg");
    free(cfg);
    if (ok && !dsnap_host->rename_dir(p->tmp_dir, p->dst_dir)) ok = dc_fail(err, errn, "cannot rename %s to %s", p->tmp_dir, p->dst_dir);
    if (!ok && made && !dcopy_rm_tmp(p->tmp_dir)) fprintf(stderr, "vslop: note: could not remove %s; delete it\n", p->tmp_dir);
    for (int i = 0; i < p->njob; i++) free(top[i]);
    return ok;
}
