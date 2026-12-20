/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_copy.c - see disk_copy.h. */
#include "disk/disk_copy.h"
#include "core/base.h"
#include "bios/bios_disk.h"
#include "disk/disk_vdi.h"
#include "disk/disk_snap.h"
#include "disk/vdi_diff.h"
#include "core/vslop_config.h"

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
typedef struct { uint64_t done, total; int pct; int quiet; const char *name; } DcProg;
static void dc_progress(DcProg *pg, uint64_t n)
{
    pg->done += n;
    int pct = pg->total ? (int)(pg->done * 100 / pg->total) : 100;
    if (pct > 100) pct = 100;
    if (pg->quiet || pct / 5 == pg->pct / 5) return;
    pg->pct = pct;
    printf("copying %s: %d%%\n", pg->name, pct);
    fflush(stdout);
}
static int dc_zero(const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) if (b[i]) return 0;
    return 1;
}

static int dc_copy_disk(const char *top, const char *dst, DcProg *pg, char *err, size_t errn)
{
    Disk d;
    memset(&d, 0, sizeof d);
    if (!dc_open(&d, top, err, errn)) return 0;
    uint64_t size = d.nsec * 512, nb = (size + DC_CHUNK - 1) / DC_CHUNK;
    int vdi = dc_is_vdi(dst), ro = 0, ok = 1, have_o = 0;
    uint32_t *map = NULL, nalloc = 0;
    VdiHdr hd;
    memset(&hd, 0, sizeof hd);
    HostFile o;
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
        if (!disk_rw(&d, off / 512, n / 512, buf, 0)) { ok = dc_fail(err, errn, "cannot read %s at %llu", top, (unsigned long long)off); break; }
        if (!dc_zero(buf, n)) {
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
    dc_close(&d);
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

/* ------------------------------------------------------------ the folder */
typedef struct { const char *dir; int bad; } DcRm;
static int dc_rm_one(void *ctx, const char *name)
{
    DcRm *r = (DcRm *)ctx;
    char *p = dc_join(r->dir, name);
    if (!p || !dsnap_host->remove(p)) r->bad = 1;
    free(p);
    return !r->bad;
}
/* tmp and the plain files in it; 1 = gone */
static int dc_rm_tmp(const char *tmp)
{
    if (!host_path_exists(tmp)) return 1;
    DcRm r = { tmp, 0 };
    if (!host_list_dir(tmp, dc_rm_one, &r) || r.bad) return 0;
    return dsnap_host->rmdir(tmp);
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
    if (ok && !dc_rm_tmp(p->tmp_dir)) ok = dc_fail(err, errn, "an interrupted clone left %s, which cannot be removed; delete it", p->tmp_dir);
    if (ok && (!dsnap_host->mkdir(p->tmp_dir) || host_path_exists(p->dst_dir))) ok = dc_fail(err, errn, "cannot create the folder %s", p->tmp_dir);
    int made = ok;
    DcProg pg = { 0, total, -5, p->quiet, "" };
    for (int i = 0; ok && i < p->njob; i++) {
        const DcJob *j = &p->job[i];
        char *dst = dc_join(p->tmp_dir, j->dst);
        pg.name = j->dst;
        if (!dst) ok = dc_fail(err, errn, "out of memory");
        else if (j->kind == DC_FILE) ok = dc_copy_file(j->src, dst, &pg, err, errn);
        else ok = dc_copy_disk(top[i], dst, &pg, err, errn);
        free(dst);
    }
    /* 3: vm.cfg, and the folder under its name */
    char *cfg = ok ? dc_join(p->tmp_dir, "vm.cfg") : NULL;
    if (ok && (!cfg || !host_save_file(cfg, p->cfg, p->ncfg))) ok = dc_fail(err, errn, "cannot write the new vm.cfg");
    free(cfg);
    if (ok && !dsnap_host->rename_dir(p->tmp_dir, p->dst_dir)) ok = dc_fail(err, errn, "cannot rename %s to %s", p->tmp_dir, p->dst_dir);
    if (!ok && made && !dc_rm_tmp(p->tmp_dir)) fprintf(stderr, "vslop: note: could not remove %s; delete it\n", p->tmp_dir);
    for (int i = 0; i < p->njob; i++) free(top[i]);
    return ok;
}
