/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_vdi.c - see disk_vdi.h. */
#include "disk/disk_vdi.h"
#include "disk/disk_vbox.h"
#include "disk/disk_snap.h"

#ifndef MAYBE_UNUSED   /* test harnesses include this file without vslop_core.h */

#endif

#define VDI_MAX_DEPTH 64              /* images in one chain */
#define VDI_MAX_CAND 4096             /* .vdi files looked at when searching for parents */
#define VDI_OVERLAY_MAX (4ull << 30)  /* guest writes kept in memory, at most */
#define VDI_VBOX_BYTES (64u << 20)    /* .vbox files read while searching for a VM's, at most (AUD-20) */

static Vdi *vdi_all;
/* -vbox-snapshot NAME: start a .vbox VM from that snapshot (set by the platform's options) */
const char *vdi_snapshot;
int vdi_snapshot_used;

#define vdi_rd32 vdi_get32
static int vdi_uuid_zero(const uint8_t *u) { for (int i = 0; i < 16; i++) if (u[i]) return 0; return 1; }
static int vdi_uuid_eq(const uint8_t *a, const uint8_t *b) { return !memcmp(a, b, 16); }
/* A UUID from a .vbox file against one from a VDI header. disk_vbox.h
 * converts the text the way VirtualBox stores it; the other byte order
 * (RFC 4122, all big-endian) is accepted too in case some tool wrote it so.
 * Both are 128 random bits: a false match is not a practical concern. */
static int vdi_uuid_match(const uint8_t *xml, const uint8_t *file)
{
    static const uint8_t order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    uint8_t sw[16];
    for (int i = 0; i < 16; i++) sw[i] = xml[order[i]];
    return vdi_uuid_eq(xml, file) || vdi_uuid_eq(sw, file);
}
static const char *vdi_uuid_str(const uint8_t *u, char out[40])
{
    snprintf(out, 40, "{%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
             u[3], u[2], u[1], u[0], u[5], u[4], u[7], u[6], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
    return out;
}

static char *vdi_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (!p) die("out of memory");
    memcpy(p, s, n);
    return p;
}
static int vdi_ends_ci(const char *s, const char *suf)
{
    size_t n = strlen(s), m = strlen(suf);
    if (n < m) return 0;
    for (size_t i = 0; i < m; i++) {
        char a = s[n - m + i], b = suf[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}
static int vdi_is_sep(char c) { return c == '/' || c == '\\'; }
static int vdi_is_abs(const char *p)
{
    return vdi_is_sep(p[0]) || (((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z') && p[1] == ':');
}
/* dir + "/" + name, backslashes made forward (Windows takes both) */
static char *vdi_join(const char *dir, const char *name)
{
    size_t a = strlen(dir), b = strlen(name);
    char *p = (char *)malloc(a + b + 2);
    if (!p) die("out of memory");
    memcpy(p, dir, a);
    size_t k = a;
    if (a && !vdi_is_sep(dir[a - 1])) p[k++] = '/';
    memcpy(p + k, name, b + 1);
    for (char *q = p; *q; q++) if (*q == '\\') *q = '/';
    return p;
}
/* the folder a path is in: "a/b/c.vdi" -> "a/b", "c.vdi" -> ".", "/c" -> "/" */
static char *vdi_dirname(const char *path)
{
    size_t n = strlen(path);
    while (n && !vdi_is_sep(path[n - 1])) n--;
    if (!n) return vdi_strdup(".");
    size_t k = n - 1;
    while (k && vdi_is_sep(path[k - 1])) k--;   /* "a//b" */
    if (!k) return vdi_strdup("/");
    if (k == 2 && path[1] == ':') k = 3;          /* "C:\x" -> "C:\" */
    char *p = (char *)malloc(k + 1);
    if (!p) die("out of memory");
    memcpy(p, path, k);
    p[k] = 0;
    return p;
}
/* the folder above dir */
static char *vdi_updir(const char *dir)
{
    size_t n = strlen(dir);
    int seps = 0;
    for (size_t i = 0; i < n; i++) seps += vdi_is_sep(dir[i]);
    if (!strcmp(dir, ".")) return vdi_strdup("..");
    if (n >= 2 && !strcmp(dir + n - 2, "..")) return vdi_join(dir, "..");   /* "../.." */
    if (!seps) return vdi_strdup(".");                                      /* "VM" */
    return vdi_dirname(dir);
}

/* Read and check a VDI header. 0 = no VDI signature; else 1, with *err NULL
 * when the image is usable, or saying why not. */
static int vdi_hdr(HostFile f, VdiHdr *o, const char **err);
int vdi_header(HostFile f, VdiHdr *o, const char **err) { return vdi_hdr(f, o, err); }
static int vdi_hdr(HostFile f, VdiHdr *o, const char **err)
{
    uint8_t h[512];
    uint64_t fsize = host_size(f);
    memset(o, 0, sizeof *o);
    *err = NULL;
    if (fsize < 512 || !host_pread(f, 0, h, 512) || vdi_rd32(h + 0x40) != 0xBEDA107Fu) return 0;
    uint32_t ver = vdi_rd32(h + 0x44);
    o->hdr = vdi_rd32(h + 0x48);
    o->type = vdi_rd32(h + 0x4C);
    o->off_map = vdi_rd32(h + 0x154);
    o->off_data = vdi_rd32(h + 0x158);
    o->size = (uint64_t)vdi_rd32(h + 0x170) | (uint64_t)vdi_rd32(h + 0x174) << 32;
    o->bsize = vdi_rd32(h + 0x178);
    o->extra = vdi_rd32(h + 0x17C);
    o->nblocks = vdi_rd32(h + 0x180);
    o->nalloc = vdi_rd32(h + 0x184);
    if (ver >> 16 != 1) { *err = "VDI version is not 1.x, not supported"; return 1; }
    if (o->type != 1 && o->type != 2 && o->type != 4) { *err = "VDI image type is not supported"; return 1; }
    if (!o->bsize || (o->bsize & 511) || (o->extra & 511) || (uint64_t)o->nblocks * o->bsize < o->size) {
        *err = "damaged VDI header"; return 1;
    }
    /* SECURITY.md SEC-012: nblocks/bsize/extra come straight from the header
     * and feed 32-bit arithmetic downstream (the block map's read length,
     * the per-block stride) - caps generously above any real image (VirtualBox
     * uses 1 MiB blocks) that keep every computation far from overflow. */
    if (o->bsize > (64u << 20) || o->extra > (1u << 20) || o->nblocks > (16u << 20)) {
        *err = "VDI block size or count exceeds a sane limit"; return 1;
    }
    if (o->nalloc > o->nblocks) { *err = "damaged VDI header (more blocks allocated than the disk has)"; return 1; }
    /* header, block map and data must not overlap: a write to one would
     * otherwise change another */
    if (0x48 + (uint64_t)o->hdr > o->off_map || o->off_map + (uint64_t)o->nblocks * 4 > o->off_data) {
        *err = "damaged VDI header (header, block map and data overlap)"; return 1;
    }
    if (o->off_map + (uint64_t)o->nblocks * 4 > fsize) { *err = "VDI block map runs past the end of the file"; return 1; }
    if (o->off_data + (uint64_t)o->nalloc * ((uint64_t)o->bsize + o->extra) > fsize) {
        *err = "VDI data area runs past the end of the file"; return 1;
    }
    if (o->hdr >= 0x180) {   /* the header has the UUIDs */
        memcpy(o->uuid, h + 0x188, 16); memcpy(o->modify, h + 0x198, 16);
        memcpy(o->link, h + 0x1A8, 16); memcpy(o->pmodify, h + 0x1B8, 16);
    } else if (o->type == 4) {
        *err = "differencing image without parent UUIDs in its header"; return 1;
    }
    return 1;
}

/* Take v out of vdi_all and free it; its file is closed when close_h. */
static void vdi_free_level(Vdi *v, int close_h)
{
    for (Vdi **pp = &vdi_all; *pp; pp = &(*pp)->all_next)
        if (*pp == v) { *pp = v->all_next; break; }
    if (close_h && v->has_h) host_close(v->h);
    if (v->mem) for (uint32_t i = 0; i < v->nblocks; i++) free(v->mem[i]);
    free(v->mem); free(v->map); free(v->freel); free(v->path); free(v);
}

/* One image of a chain, from its open file and checked header: reads and
 * checks the block map. NULL = refused (err says why; f stays the
 * caller's, nothing else is left). */
static Vdi *vdi_level_chk(HostFile f, const char *path, const VdiHdr *hd, int ro, char *err, size_t errn)
{
    Vdi *v = (Vdi *)calloc(1, sizeof *v);
    char *pd = (char *)malloc(strlen(path) + 1);
    if (!v || !pd) { free(v); free(pd); snprintf(err, errn, "out of memory"); return NULL; }
    memcpy(pd, path, strlen(path) + 1);
    v->all_next = vdi_all; vdi_all = v;
    v->h = f; v->has_h = 1; v->ro = ro;
    v->path = pd;
    v->type = hd->type; v->size = hd->size; v->bsize = hd->bsize; v->extra = hd->extra;
    v->nblocks = hd->nblocks; v->nalloc = hd->nalloc; v->off_map = hd->off_map; v->off_data = hd->off_data;
    memcpy(v->uuid, hd->uuid, 16); memcpy(v->modify, hd->modify, 16);
    memcpy(v->link, hd->link, 16); memcpy(v->pmodify, hd->pmodify, 16);
    v->map = (uint32_t *)malloc((size_t)v->nblocks * 4 + 4);
    if (!v->map || !host_pread(f, v->off_map, v->map, v->nblocks * 4)) {
        snprintf(err, errn, v->map ? "%s: cannot read the VDI block map" : "out of memory", path);
        vdi_free_level(v, 0);
        return NULL;
    }
    vdi_map_swap(v->map, v->nblocks);   /* little-endian in the file */
    /* each entry in range, and no data block used by two disk blocks (a
     * write to one would show up in the other) */
    uint8_t *used = (uint8_t *)calloc((size_t)v->nalloc / 8 + 1, 1);
    if (!used) { snprintf(err, errn, "out of memory"); vdi_free_level(v, 0); return NULL; }
    for (uint32_t i = 0; i < v->nblocks; i++) {
        uint32_t e = v->map[i];
        if (e >= VDI_ZERO) continue;
        if (e >= v->nalloc || (used[e / 8] >> (e % 8) & 1)) {
            free(used);
            snprintf(err, errn, "%s: damaged VDI block map", path);
            vdi_free_level(v, 0);
            return NULL;
        }
        used[e / 8] |= (uint8_t)(1 << (e % 8));
    }
    if (!ro) {   /* slots no block uses (a TRIM, or a write that failed half-way): taken first by new blocks */
        v->freel = (uint32_t *)malloc((size_t)v->nblocks * 4 + 4);
        if (!v->freel) { free(used); snprintf(err, errn, "out of memory"); vdi_free_level(v, 0); return NULL; }
        for (uint32_t i = v->nalloc; i-- > 0;)
            if (!(used[i / 8] >> (i % 8) & 1)) v->freel[v->nfree++] = i;
    }
    free(used);
    return v;
}
/* vdi_level_chk() for vdi_open(): dies on a damaged image. */
static Vdi *vdi_level(HostFile f, const char *path, const VdiHdr *hd, int ro)
{
    char err[1200];
    Vdi *v = vdi_level_chk(f, path, hd, ro, err, sizeof err);
    if (!v) { host_close(f); die("%s", err); }
    return v;
}

/* Frees every image and closes every file vdi_open() made (for the test and
 * fuzz harnesses, which go on after a refused image). */
static void vdi_find_release(void);
void vdi_release_all(void)
{
    while (vdi_all) {
        Vdi *v = vdi_all;
        vdi_all = v->all_next;
        vdi_free_level(v, 1);
    }
    vdi_find_release();
}

/* ------------------------------------------------- finding the chain */
typedef struct { char *path; VdiHdr h; } VdiCand;
typedef struct {
    VbMachine vb; char *vbpath, *vbdir; int have_vb;
    int vb_named;          /* the .vbox is the one the user gave (-hda MyVM.vbox), not one found near the image */
    int vb_local;          /* vb.disk[0..vb_local) are from that .vbox; the rest from VirtualBox.xml (the user's own) */
    uint64_t vbox_bytes;   /* .vbox files read by vdi_find_vbox() */
    VdiCand *c; int nc, scanned, seen;
    char *dirs[3]; int ndirs;
    const char *scan_dir;
    char *top_path, *tmp;
    char *bad[8]; const char *bad_why[8]; int nbad;   /* damaged .vdi files the scan skipped */
} VdiFind;
static VdiFind *vdi_find_cur;

static void vdi_find_release(void)
{
    VdiFind *f = vdi_find_cur;
    if (!f) return;
    vb_free(&f->vb);
    free(f->vbpath); free(f->vbdir); free(f->top_path); free(f->tmp);
    for (int i = 0; i < f->nc; i++) free(f->c[i].path);
    free(f->c);
    for (int i = 0; i < f->ndirs; i++) free(f->dirs[i]);
    for (int i = 0; i < f->nbad; i++) free(f->bad[i]);
    free(f);
    vdi_find_cur = NULL;
}

/* loc (a .vbox location) inside dir, with its backslashes read as vdi_join() reads them */
static int vdi_inside(const char *dir, const char *loc)
{
    char *l = vdi_join("", loc);
    int in = dsnap_path_inside(dir, l);
    free(l);
    return in;
}
/* Registry entry i's location as a path: relative ones are in the .vbox's
 * folder. NULL when it is not to be followed (AUD-03): a .vbox found near
 * an image (not one the user gave) names files in its own folder only;
 * VirtualBox's own registry (VirtualBox.xml) and a .vbox the user gave may
 * name disks anywhere, as VirtualBox does for disks on other drives (the
 * written image of a given .vbox: vdi_vbox_pick()). */
static char *vdi_vb_path(VdiFind *f, int i)
{
    const char *loc = f->vb.disk[i].loc;
    if (!loc) return NULL;
    if (i < f->vb_local && !f->vb_named && !vdi_inside(f->vbdir, loc)) {
        vlog(LOG_NOTE, "note: %s names the image %s outside its folder; not following it (looking in the folders)", f->vbpath, loc);
        return NULL;
    }
    return vdi_is_abs(loc) ? vdi_join("", loc) : vdi_join(f->vbdir, loc);
}

static int vdi_scan_one(void *ctx, const char *name)
{
    VdiFind *f = (VdiFind *)ctx;
    if (++f->seen > 200000 || f->nc >= VDI_MAX_CAND) return 0;
    if (!vdi_ends_ci(name, ".vdi")) return 1;
    char *p = vdi_join(f->scan_dir, name);
    HostFile h;
    int ro;
    VdiHdr hd;
    const char *err;
    if (host_open(&h, p, 0, &ro)) {
        int isvdi = vdi_hdr(h, &hd, &err);
        host_close(h);
        if (isvdi && !err && !vdi_uuid_zero(hd.uuid)) { f->c[f->nc].path = p; f->c[f->nc++].h = hd; return 1; }
        if (isvdi && err && f->nbad < 8) { f->bad[f->nbad] = p; f->bad_why[f->nbad++] = err; return 1; }
    }
    free(p);
    return 1;
}
/* read the headers of the .vdi files in the folders near the image, once */
static void vdi_scan(VdiFind *f)
{
    if (f->scanned) return;
    f->scanned = 1;
    f->c = (VdiCand *)calloc(VDI_MAX_CAND, sizeof *f->c);
    if (!f->c) die("out of memory");
    for (int i = 0; i < f->ndirs; i++) {
        f->scan_dir = f->dirs[i];
        host_list_dir(f->dirs[i], vdi_scan_one, f);
    }
}

/* the folders to search, from the top image's path: its own, its Snapshots
 * subfolder, and the one above (a snapshot's VM folder) */
static void vdi_set_dirs(VdiFind *f, const char *top)
{
    char *d0 = vdi_dirname(top);
    char *cand[3] = { d0, vdi_ends_ci(d0, "snapshots") ? vdi_strdup(d0) : vdi_join(d0, "Snapshots"), vdi_updir(d0) };
    for (int i = 0; i < 3; i++) {
        int dup = 0;
        for (int k = 0; k < f->ndirs; k++) if (!strcmp(f->dirs[k], cand[i])) dup = 1;
        if (dup) free(cand[i]); else f->dirs[f->ndirs++] = cand[i];
    }
}

/* VirtualBox's global settings file, VirtualBox.xml: $VBOX_USER_HOME, else
 * %USERPROFILE%\.VirtualBox (Windows), ~/.config/VirtualBox or ~/.VirtualBox. */
static char *vdi_global_xml(void)
{
    const char *home = getenv("VBOX_USER_HOME");
    if (home && *home) return vdi_join(home, "VirtualBox.xml");
#ifdef _WIN32
    home = getenv("USERPROFILE");
    const char *sub[] = { ".VirtualBox" };
#else
    home = getenv("HOME");
    const char *sub[] = { ".config/VirtualBox", ".VirtualBox" };
#endif
    if (!home || !*home) return NULL;
    for (size_t i = 0; i < sizeof sub / sizeof sub[0]; i++) {
        char *d = vdi_join(home, sub[i]), *p = vdi_join(d, "VirtualBox.xml");
        free(d);
        HostFile h;
        int ro;
        if (host_open(&h, p, 0, &ro)) { host_close(h); return p; }
        free(p);
    }
    return NULL;
}

/* Add the global media registry to f->vb: VirtualBox keeps a VM's disks
 * there instead of in its .vbox when the VM has linked clones (and for VMs
 * made by old versions). Images already listed keep their entry; relative
 * locations are made absolute against the global file's folder. Nothing is
 * read if there is no such file; a broken one is ignored with a note. */
static void vdi_add_global(VdiFind *f)
{
    char *gp = vdi_global_xml();
    if (!gp) return;
    VbMachine g;
    const char *err = vb_load_any(gp, &g, 1);
    if (err) { vlog(LOG_NOTE, "note: ignoring %s: %s", gp, err); free(gp); return; }
    if (!g.ndisk) { vb_free(&g); free(gp); return; }
    if (!f->have_vb) {   /* no .vbox: the global registry alone */
        memset(&f->vb, 0, sizeof f->vb);
        f->vb.disk = (VbDisk *)calloc(VB_MAX_ITEMS, sizeof *f->vb.disk);
        f->vb.snap = (VbSnap *)calloc(VB_MAX_ITEMS, sizeof *f->vb.snap);
        f->vb.att = (VbAtt *)calloc(VB_MAX_ITEMS, sizeof *f->vb.att);
        if (!f->vb.disk || !f->vb.snap || !f->vb.att) die("out of memory");
        f->have_vb = 1;
        f->vbpath = vdi_strdup(gp);
        f->vbdir = vdi_dirname(gp);
    }
    char *gdir = vdi_dirname(gp);
    int *map = (int *)malloc((size_t)g.ndisk * sizeof *map);
    if (!map) die("out of memory");
    int added = 0;
    for (int j = 0; j < g.ndisk; j++) {   /* parents come before their children */
        map[j] = -1;
        for (int i = 0; i < f->vb.ndisk; i++) if (vdi_uuid_eq(f->vb.disk[i].uuid, g.disk[j].uuid)) { map[j] = i; break; }
        if (map[j] >= 0) {
            VbDisk *e = &f->vb.disk[map[j]];   /* known: keep it; take the parent from here if it has none */
            if (e->parent < 0 && g.disk[j].parent >= 0 && map[g.disk[j].parent] >= 0 && map[g.disk[j].parent] != map[j])
                e->parent = map[g.disk[j].parent];
            continue;
        }
        if (f->vb.ndisk >= VB_MAX_ITEMS) break;
        VbDisk *d = &f->vb.disk[f->vb.ndisk];
        memcpy(d->uuid, g.disk[j].uuid, 16);
        d->loc = !g.disk[j].loc ? NULL : vdi_is_abs(g.disk[j].loc) ? vdi_strdup(g.disk[j].loc) : vdi_join(gdir, g.disk[j].loc);
        d->fmt = g.disk[j].fmt ? vdi_strdup(g.disk[j].fmt) : NULL;
        d->parent = g.disk[j].parent >= 0 ? map[g.disk[j].parent] : -1;
        map[j] = f->vb.ndisk++;
        added++;
    }
    if (added) fprintf(stderr, "vslop: %d disk image%s from VirtualBox's media registry in %s\n", added, added > 1 ? "s" : "", gp);
    free(map);
    free(gdir);
    vb_free(&g);
    free(gp);
}

/* registry index of the image with this (file) UUID, or -1 */
static int vdi_vb_disk(VdiFind *f, const uint8_t *uuid)
{
    if (!f->have_vb) return -1;
    for (int i = 0; i < f->vb.ndisk; i++) if (vdi_uuid_match(f->vb.disk[i].uuid, uuid)) return i;
    return -1;
}

typedef struct { VdiFind *f; const uint8_t *uuid; } VdiVbSearch;
static int vdi_vbox_one(void *ctx, const char *name)
{
    VdiVbSearch *s = (VdiVbSearch *)ctx;
    VdiFind *f = s->f;
    if (f->have_vb || ++f->seen > 200000) return 0;
    if (!vdi_ends_ci(name, ".vbox")) return 1;
    char *p = vdi_join(f->scan_dir, name);
    /* AUD-20: each file is capped (16 MB), the bytes read for the search too */
    HostFile h;
    int ro = 0;
    if (host_open(&h, p, 0, &ro)) {
        f->vbox_bytes += host_size(h);
        host_close(h);
    }
    if (f->vbox_bytes > VDI_VBOX_BYTES) {
        vlog(LOG_NOTE, "note: more than %u MB of .vbox files near the image; not reading more of them (%s and later)", VDI_VBOX_BYTES >> 20, p);
        free(p);
        return 0;
    }
    const char *err = vb_load(p, &f->vb);
    if (err) {
        vlog(LOG_NOTE, "note: ignoring %s: %s", p, err);
        free(p);
        return 1;
    }
    f->have_vb = 1;
    f->vb_local = f->vb.ndisk;
    if (vdi_vb_disk(f, s->uuid) < 0) { vb_free(&f->vb); f->have_vb = 0; free(p); return 1; }
    f->vbpath = p;
    f->vbdir = vdi_dirname(p);
    return 0;
}
/* a .vbox in the image's folder or the one above whose registry has it */
static void vdi_find_vbox(VdiFind *f, const uint8_t *uuid)
{
    VdiVbSearch s = { f, uuid };
    for (int i = 0; i < f->ndirs && !f->have_vb; i++) {
        if (vdi_ends_ci(f->dirs[i], "snapshots")) continue;
        f->scan_dir = f->dirs[i];
        host_list_dir(f->dirs[i], vdi_vbox_one, &s);
    }
}

/* An image that has this one as parent, if any is known: a path or a
 * description to show, else NULL. */
static const char *vdi_child(VdiFind *f, const uint8_t *uuid)
{
    if (vdi_uuid_zero(uuid)) return NULL;
    if (f->have_vb)
        for (int i = 0; i < f->vb.ndisk; i++) {
            int p = f->vb.disk[i].parent;
            if (p >= 0 && vdi_uuid_match(f->vb.disk[p].uuid, uuid))
                return f->vb.disk[i].loc ? f->vb.disk[i].loc : "(an image in the .vbox file)";
        }
    vdi_scan(f);
    for (int i = 0; i < f->nc; i++)
        if (f->c[i].h.type == 4 && vdi_uuid_eq(f->c[i].h.link, uuid) && !vdi_uuid_eq(f->c[i].h.uuid, uuid))
            return f->c[i].path;
    return NULL;
}

/* A raw image as the bottom level of a chain (vslop's snapshots of a raw
 * disk, disk_snap.h): read-only, checked against what snapshots.cfg
 * recorded when it was frozen: the size, and format 2's content hash - the
 * modification time where the platform tells it is only the fast path
 * (when it still matches, the file is not read again); when it does not
 * (a VM folder copied without file times), the whole file is hashed and
 * compared, so a byte-identical copy passes and any changed byte is
 * refused. Format 1 (no hash): size and modification time, as before.
 * NULL = it does not fit (err says why). */
static Vdi *vdi_raw_chk(const char *path, const DsImage *im, const Vdi *child, char *err, size_t errn)
{
    HostFile h;
    int ro = 0;
    if (!host_open(&h, path, 0, &ro)) {
        snprintf(err, errn, "%s: its base image %s cannot be opened%s", child->path, path, host_open_why(ro));
        return NULL;
    }
    uint64_t sz = host_size(h), mt = 0;
    const char *bad = NULL;
    if (sz < child->size || (im->size && sz != im->size))
        snprintf(err, errn, "%s: its base image %s has changed size since the snapshot was taken (%llu bytes, recorded %llu);\n"
                 "  the snapshot's data no longer fits it", child->path, path, (unsigned long long)sz, (unsigned long long)im->size), bad = err;
    else if (im->have_hash && !im->size)   /* a raw base with a hash but no size is malformed; the size also bounds the hash read */
        snprintf(err, errn, "%s: its base image %s is listed with a content hash but no size; the list is damaged", child->path, path), bad = err;
    else if (im->have_hash) {
        int fast = im->mtime && dsnap_host && dsnap_host->stamp && dsnap_host->stamp(path, &mt) && mt == im->mtime;
        if (!fast) {   /* the copy case, or no time: hash the whole file */
            uint8_t got[DSNAP_HASH_LEN];
            if (!dsnap_hash_file(h, sz, got))
                snprintf(err, errn, "%s: its base image %s cannot be read to check it against the snapshot;\n"
                         "  the snapshot's data no longer fits it. Restore the original file, or delete the VM's snapshots\n"
                         "  (which needs the original) and start over", child->path, path), bad = err;
            else if (memcmp(got, im->hash, DSNAP_HASH_LEN))
                snprintf(err, errn, "%s: its base image %s has been changed since the snapshot was taken (its contents differ from the recorded hash);\n"
                         "  the snapshot's data no longer fits it. Restore the original file, or delete the VM's snapshots\n"
                         "  (which needs the original) and start over", child->path, path), bad = err;
        }
    }
    else if (im->mtime && dsnap_host && dsnap_host->stamp && dsnap_host->stamp(path, &mt) && mt != im->mtime)
        snprintf(err, errn, "%s: its base image %s has been written since the snapshot was taken (its modification time changed);\n"
                 "  the snapshot's data no longer fits it. Restore the original file, or delete the VM's snapshots\n"
                 "  (which needs the original) and start over", child->path, path), bad = err;
    Vdi *v = bad ? NULL : (Vdi *)calloc(1, sizeof *v);
    char *pd = v ? (char *)malloc(strlen(path) + 1) : NULL;
    if (!bad && !pd) snprintf(err, errn, "out of memory");
    if (!pd) { free(v); host_close(h); return NULL; }
    memcpy(pd, path, strlen(path) + 1);
    v->all_next = vdi_all; vdi_all = v;
    v->h = h; v->has_h = 1; v->ro = 1; v->raw = 1;
    v->path = pd;
    v->size = sz; v->bsize = child->bsize;
    v->nblocks = (uint32_t)((sz + child->bsize - 1) / child->bsize);
    memcpy(v->uuid, im->uuid, 16); memcpy(v->modify, im->uuid, 16);
    return v;
}
/* vdi_raw_chk() for vdi_open(): dies when it does not fit. */
static Vdi *vdi_raw_level(const char *path, const DsImage *im, const Vdi *child)
{
    char err[1500];
    Vdi *v = vdi_raw_chk(path, im, child, err, sizeof err);
    if (!v) die("%s", err);
    return v;
}

static char *vdi_vb_moved(VdiFind *f, int i);
/* Open the image `want` (its UUID) read-only as the parent of child. */
static Vdi *vdi_open_parent(VdiFind *f, const Vdi *child)
{
    const uint8_t *want = child->link;
    char us[40];
    HostFile h;
    int ro = 0;
    VdiHdr hd;
    const char *err;
    /* 0: the VM's snapshots.cfg (vslop's snapshots): raw base images, and
     * images outside the folders searched below */
    {
        DsImage im;
        char *p = dsnap_near_image(child->path, child->uuid, want, &im);
        if (p && im.raw) { Vdi *v = vdi_raw_level(p, &im, child); free(p); return v; }
        if (p && host_open(&h, p, 0, &ro)) {
            int isvdi = vdi_hdr(h, &hd, &err);
            if (isvdi && !err && vdi_uuid_eq(hd.uuid, want)) {
                Vdi *v = vdi_level(h, p, &hd, 1);
                free(p);
                return v;
            }
            host_close(h);
        }
        free(p);
    }
    /* 1: the .vbox file's media registry */
    int i = vdi_vb_disk(f, want);
    char *p = i >= 0 ? vdi_vb_moved(f, i) : NULL;
    if (!p && i >= 0) p = vdi_vb_path(f, i);
    if (p) {
        if (f->vb.disk[i].fmt && !vdi_ends_ci(f->vb.disk[i].fmt, "vdi"))
            die("%s: its parent %s is a %s image; vslop reads VDI images only", child->path, f->vb.disk[i].loc, f->vb.disk[i].fmt);
        if (host_open(&h, p, 0, &ro)) {
            int isvdi = vdi_hdr(h, &hd, &err);
            if (isvdi && err) { f->tmp = p; die("%s: %s", p, err); }   /* the VM's own image, damaged */
            if (isvdi && vdi_uuid_eq(hd.uuid, want)) {
                Vdi *v = vdi_level(h, p, &hd, 1);
                free(p);
                return v;
            }
            host_close(h);
            fprintf(stderr, "vslop: note: %s (from %s) is not the image %s; looking for it in the folders\n",
                    p, f->vbpath, vdi_uuid_str(want, us));
        } else {
            vlog(LOG_NOTE, "note: cannot open %s (from %s); looking for the image in the folders", p, f->vbpath);
        }
        free(p);
    }
    /* 2: the folders near the image */
    vdi_scan(f);
    /* the one file with this UUID; among several (copies), the one file
     * that is also unchanged since the snapshot. With one that has been
     * changed, vdi_chain() then says so. */
    int hit = -1, hitmod = -1, nhit = 0, nmod = 0;
    for (int k = 0; k < f->nc; k++) {
        if (!vdi_uuid_eq(f->c[k].h.uuid, want)) continue;
        nhit++; hit = k;
        if (vdi_uuid_eq(f->c[k].h.modify, child->pmodify)) { nmod++; hitmod = k; }
    }
    if (nmod == 1) hit = hitmod;
    if (!nhit) {
        char msg[2048];
        int k = snprintf(msg, sizeof msg, "%s is a VirtualBox snapshot image (differencing image); its parent image %s "
                         "was not found.\n  Looked in: %s%s%s", child->path, vdi_uuid_str(want, us),
                         f->have_vb ? "the media registry of " : "", f->have_vb ? f->vbpath : "", f->have_vb ? ", " : "");
        for (int j = 0; j < f->ndirs && k > 0 && k < (int)sizeof msg; j++)
            k += snprintf(msg + k, sizeof msg - (size_t)k, "%s%s", j ? ", " : "", f->dirs[j]);
        for (int j = 0; j < f->nbad && k > 0 && k < (int)sizeof msg; j++)
            k += snprintf(msg + k, sizeof msg - (size_t)k, "\n  Skipped %s: %s", f->bad[j], f->bad_why[j]);
        die("%s\n  Pass the VM's .vbox file (-hda MyVM.vbox), or keep the snapshot images in the VM's folder.", msg);
    }
    if (nmod != 1 && nhit > 1) {
        fprintf(stderr, "vslop: several files claim to be the image %s:\n", vdi_uuid_str(want, us));
        for (int k = 0; k < f->nc; k++) if (vdi_uuid_eq(f->c[k].h.uuid, want)) fprintf(stderr, "  %s\n", f->c[k].path);
        die("pass the VM's .vbox file (-hda MyVM.vbox) so that vslop knows which one the VM uses");
    }
    if (!host_open(&h, f->c[hit].path, 0, &ro)) die("cannot open %s%s", f->c[hit].path, host_open_why(ro));
    /* the header again, from this handle: the file may have changed since the scan */
    if (!vdi_hdr(h, &hd, &err) || err || !vdi_uuid_eq(hd.uuid, want) || !vdi_uuid_eq(hd.modify, f->c[hit].h.modify))
        die("%s changed while vslop was opening it", f->c[hit].path);
    return vdi_level(h, f->c[hit].path, &hd, 1);
}

/* Link top to its parents, down to the base image; dies when the chain is
 * broken, inconsistent, circular or too long. Returns the number of images. */
static int vdi_chain(VdiFind *f, Vdi *top)
{
    Vdi *v = top;
    int n = 1;
    char a[40], b[40];
    while (v->type == 4) {
        if (vdi_uuid_zero(v->link)) die("%s: differencing image with no parent recorded in its header", v->path);
        for (Vdi *u = top; u; u = u->parent)
            if (vdi_uuid_eq(u->uuid, v->link))
                die("%s: its parent chain loops back to %s (image %s); the images are damaged", v->path, u->path, vdi_uuid_str(u->uuid, a));
        if (++n > VDI_MAX_DEPTH) die("%s: more than %d images in the snapshot chain; not opening", top->path, VDI_MAX_DEPTH);
        Vdi *p = vdi_open_parent(f, v);
        if (!vdi_uuid_zero(v->pmodify) && !vdi_uuid_eq(v->pmodify, p->modify))
            die("%s: its parent %s has been changed since this snapshot was taken\n"
                "  (the parent's modification UUID is %s, the snapshot expects %s).\n"
                "  The snapshot's data no longer fits its parent; vslop will not use the chain.",
                v->path, p->path, vdi_uuid_str(p->modify, a), vdi_uuid_str(v->pmodify, b));
        if (p->size > v->size)   /* VirtualBox allows it (a resize); the disk is the newest image's size */
            fprintf(stderr, "vslop: note: %s: the disk is smaller than its parent %s (%llu bytes, the parent %llu); using the smaller size\n",
                    v->path, p->path, (unsigned long long)v->size, (unsigned long long)p->size);
        v->parent = p;
        v = p;
    }
    return n;
}

/* the in-memory overlay on top of the chain */
static Vdi *vdi_overlay(Vdi *top)
{
    Vdi *o = (Vdi *)calloc(1, sizeof *o);
    if (!o) die("out of memory");
    o->all_next = vdi_all; vdi_all = o;
    o->parent = top; o->size = top->size; o->bsize = top->bsize; o->nblocks = top->nblocks;
    o->path = vdi_strdup("(memory)");
    o->mem = (uint8_t **)calloc((size_t)o->nblocks + 1, sizeof *o->mem);
    if (!o->mem) die("out of memory");
    return o;
}

/* A raw image that is part of vslop snapshots (dsnap_near_frozen()),
 * opened for writing: read-only, the guest's writes in memory. */
static int vdi_open_frozen_raw(Disk *d, const char *path)
{
    DsImage im;
    memset(&im, 0, sizeof im);
    Vdi fake;   /* vdi_raw_level() checks against a child: the file's own size */
    memset(&fake, 0, sizeof fake);
    fake.path = (char *)path; fake.bsize = 1u << 20;
    Vdi *base = vdi_raw_level(path, &im, &fake);
    fprintf(stderr, "vslop: %s is the base of the VM's snapshots (snapshots.cfg next to it): writing to it\n"
            "  would corrupt them, so it is opened read-only; start the VM with -config vm.cfg to run its\n"
            "  current state. The guest's writes are kept in memory (up to %llu MB) and LOST when vslop exits.\n",
            path, (unsigned long long)(VDI_OVERLAY_MAX >> 20));
    d->vdi = vdi_overlay(base);
    d->h = base->h;
    d->ro = 0;
    d->nsec = base->size / d->ssz;
    return 1;
}

/* A VM folder moved or copied to another place (another drive): the
 * .vbox's media registry, or VirtualBox.xml's, still names image i by its
 * old absolute path (VirtualBox writes them so). When nothing is there,
 * the image is looked for by its file name in the .vbox's folder and its
 * Snapshots folder - inside that folder only (dsnap_path_inside(): links
 * out of it refused) - and taken only when its header's UUID is the
 * registry's. The path (malloc'd), or NULL. */
static char *vdi_vb_moved(VdiFind *f, int i)
{
    const char *loc = f->vb.disk[i].loc;
    HostFile h;
    int ro = 0;
    if (!loc || !vdi_is_abs(loc) || !f->vbdir || (!f->vb_named && !f->vb_local)) return NULL;   /* a .vbox's folder, not VirtualBox.xml's */
    char *old = vdi_join("", loc);
    int there = host_open(&h, old, 0, &ro);
    free(old);
    if (there) { host_close(h); return NULL; }
    const char *base = loc + strlen(loc);
    while (base > loc && !vdi_is_sep(base[-1])) base--;
    if (!*base || !strcmp(base, ".") || !strcmp(base, "..") || strchr(base, ':') || strlen(base) > 1024) return NULL;
    for (const char *c = base; *c; c++) if ((unsigned char)*c < 0x20 || *c == 0x7f) return NULL;   /* printed below: no control characters */
    static const char *const sub[] = { "", "Snapshots/" };
    for (int k = 0; k < 2; k++) {
        char rel[1100];
        snprintf(rel, sizeof rel, "%s%s", sub[k], base);
        if (!dsnap_path_inside(f->vbdir, rel)) continue;
        char *p = vdi_join(f->vbdir, rel);
        if (host_open(&h, p, 0, &ro)) {
            VdiHdr hd;
            const char *err = NULL;
            int ok = vdi_hdr(h, &hd, &err) && !err && vdi_uuid_match(f->vb.disk[i].uuid, hd.uuid);
            host_close(h);
            if (ok) {   /* loc itself is not printed: text from the file (AGENTS.md security rule 7) */
                char us[40];
                fprintf(stderr, "vslop: note: the image %s is not where %s says; using %s, the same image (its UUID): the VM's folder has moved\n",
                        vdi_uuid_str(f->vb.disk[i].uuid, us), i < f->vb_local ? f->vbpath : "VirtualBox's media registry", p);
                return p;
            }
        }
        free(p);
    }
    return NULL;
}

/* Choose the image a .vbox's VM uses (now, or in snapshot vdi_snapshot);
 * returns its path. */
static char *vdi_vbox_pick(VdiFind *f, const char *path, uint8_t uuid_out[16])
{
    VbMachine *m = &f->vb;
    char us[40];
    int want = -1;
    if (vdi_snapshot) {
        uint8_t su[16];
        int isu = vb_uuid(vdi_snapshot, su), hits = 0;
        for (int i = 0; i < m->nsnap; i++)
            if (!strcmp(m->snap[i].name, vdi_snapshot) || (isu && vdi_uuid_eq(m->snap[i].uuid, su))) { hits++; want = i; }
        if (!hits) {
            fprintf(stderr, "vslop: %s has no snapshot named \"%s\". Its snapshots:\n", path, vdi_snapshot);
            for (int i = 0; i < m->nsnap && i < 100; i++) fprintf(stderr, "  \"%s\"  %s\n", m->snap[i].name, vdi_uuid_str(m->snap[i].uuid, us));
            if (!m->nsnap) fprintf(stderr, "  (none)\n");
            die("give one of these names or UUIDs to -vbox-snapshot");
        }
        if (hits > 1) {
            fprintf(stderr, "vslop: %s has %d snapshots named \"%s\":\n", path, hits, vdi_snapshot);
            for (int i = 0; i < m->nsnap; i++)
                if (!strcmp(m->snap[i].name, vdi_snapshot)) fprintf(stderr, "  %s\n", vdi_uuid_str(m->snap[i].uuid, us));
            die("give -vbox-snapshot the UUID of the one to use");
        }
    }
    int first = -1, more = 0;
    for (int i = 0; i < m->natt; i++)
        if (m->att[i].snap == want) { if (first < 0) first = i; else more++; }
    if (first < 0) die("%s: no hard disk is attached to the VM%s%s%s", path, want >= 0 ? " in snapshot \"" : "",
                       want >= 0 ? m->snap[want].name : "", want >= 0 ? "\"" : "");
    if (more) fprintf(stderr, "vslop: note: %s has %d hard disks attached; vslop uses the first one only (the first in the file: controller order, then port)\n",
                      path, more + 1);
    const uint8_t *u = m->att[first].uuid;
    int d = -1;
    for (int i = 0; i < m->ndisk; i++) if (vdi_uuid_eq(m->disk[i].uuid, u)) { d = i; break; }
    if (d < 0 || !m->disk[d].loc)
        die("%s: the attached disk %s is in neither the file's media registry nor VirtualBox's (VirtualBox.xml)", path, vdi_uuid_str(u, us));
    if (m->disk[d].fmt && !vdi_ends_ci(m->disk[d].fmt, "vdi"))
        die("%s: the VM's disk %s is a %s image; vslop reads VDI images only", path, m->disk[d].loc, m->disk[d].fmt);
    char *moved = vdi_vb_moved(f, d);
    if (moved) { memcpy(uuid_out, u, 16); return moved; }
    /* AUD-03: the image vslop writes is in the .vbox's folder (VirtualBox
     * keeps a VM's disks and snapshots there; it writes such locations
     * relative), or comes from VirtualBox's own registry */
    if (d < f->vb_local && !vdi_inside(f->vbdir, m->disk[d].loc))
        die("%s: the VM's disk %s is outside the .vbox file's folder; vslop does not take a disk out of a\n"
            "  .vbox file's folder on the .vbox's word (SECURITY.md AUD-03). If the VM is yours, pass the disk itself:\n"
            "  -hda \"%s\" (or import the VM in vslop-manager, which shows its disks first)",
            path, m->disk[d].loc, m->disk[d].loc);
    memcpy(uuid_out, u, 16);
    return vdi_vb_path(f, d);
}

/* 1 = path is a VDI image or a VirtualBox VM (.vbox) and d is set up (d->h,
 * d->ro, d->vdi, d->nsec); 0 = neither, nothing left open. Dies on an image
 * or chain it cannot use. rw = the disk is meant to be writable. */
int vdi_open(Disk *d, const char *path, int rw)
{
    VdiFind *f = (VdiFind *)calloc(1, sizeof *f);
    if (!f) die("out of memory");
    vdi_find_release();
    vdi_find_cur = f;
    char *top_path;
    uint8_t want[16];
    int vbox = vdi_ends_ci(path, ".vbox"), snap = 0;
    if (vbox) {
        const char *err = vb_load(path, &f->vb);
        if (err) die("%s: %s", path, err);
        f->have_vb = 1;
        f->vb_named = 1;
        f->vb_local = f->vb.ndisk;
        f->vbpath = vdi_strdup(path);
        f->vbdir = vdi_dirname(path);
        vdi_add_global(f);
        top_path = f->top_path = vdi_vbox_pick(f, path, want);
        snap = vdi_snapshot != NULL;
        if (snap) vdi_snapshot_used = 1;
    } else {
        top_path = f->top_path = vdi_strdup(path);
    }
    HostFile h;
    int ro = 0;
    VdiHdr hd;
    const char *err;
    if (!host_open(&h, top_path, 0, &ro)) {
        if (vbox) die("%s: cannot open the VM's disk %s%s", path, top_path, host_open_why(ro));
        vdi_find_release();
        return 0;
    }
    if (!vdi_hdr(h, &hd, &err)) {
        host_close(h);
        if (vbox) die("%s: the VM's disk %s is not a VDI image", path, top_path);
        vdi_find_release();
        return rw && dsnap_near_frozen(path) ? vdi_open_frozen_raw(d, path) : 0;
    }
    if (err) die("%s: %s", top_path, err);
    if (!vbox && vdi_snapshot) die("-vbox-snapshot needs the VM's .vbox file as the disk (-hda MyVM.vbox), not %s", top_path);
    char us[40];
    if (vbox && !vdi_uuid_match(want, hd.uuid))
        die("%s: %s is not the image %s that the VM uses", path, top_path, vdi_uuid_str(want, us));
    Vdi *top = vdi_level(h, top_path, &hd, 1);
    vdi_set_dirs(f, top_path);
    if (!f->have_vb && !vdi_uuid_zero(top->uuid)) vdi_find_vbox(f, top->uuid);
    if (!vbox && !vdi_uuid_zero(top->uuid)) vdi_add_global(f);
    int depth = vdi_chain(f, top);
    const char *child = vdi_child(f, top->uuid);
    int frozen = rw && !snap && !child && dsnap_near_frozen(top_path);
    if (frozen) child = "(the VM's snapshots.cfg)";
    int overlay = rw && (snap || child);
    if (rw && !overlay) {
        /* reopen for writing (after closing the read-only handle: on Windows
         * it would refuse a second handle that writes), and check it is
         * still the image just checked */
        Vdi *p = top->parent;
        host_close(top->h);
        top->has_h = 0;   /* the read-only one stays in vdi_all, unused */
        HostFile w;
        int wro = 0;
        VdiHdr h2;
        if (!host_open(&w, top_path, 1, &wro)) die("cannot open %s again%s", top_path, host_open_why(wro));
        /* AUD-25: every field read from the header, not a few of them: the
         * chain and the block map were checked against hd (vdi_hdr()
         * zeroes the struct first, so memcmp sees no stale padding) */
        if (!vdi_hdr(w, &h2, &err) || err || memcmp(&h2, &hd, sizeof hd)) {
            host_close(w);
            die("%s changed while vslop was opening it", top_path);
        }
        top = vdi_level(w, top_path, &h2, wro);   /* the block map again, from this handle */
        top->parent = p;
        d->ro = wro;
    } else {
        d->ro = !overlay;
    }
    if (vbox)
        fprintf(stderr, "vslop: %s: %s, disk %s\n", path, snap ? "snapshot" : "current state", top_path);
    if (depth > 1) {
        Vdi *b = top;
        while (b->parent) b = b->parent;
        fprintf(stderr, "vslop: %s is a snapshot image: %d images in the chain, down to %s\n", top_path, depth, b->path);
    }
    if (overlay) {
        if (snap)
            fprintf(stderr, "vslop: starting from snapshot \"%s\". Its images are opened read-only and not changed;\n", vdi_snapshot);
        else if (frozen)
            fprintf(stderr, "vslop: %s is part of the VM's snapshots (snapshots.cfg names it): writing to it\n"
                    "  would corrupt them, so it is opened read-only; start the VM with -config vm.cfg to run\n"
                    "  its current state;\n", top_path);
        else if (vbox)
            fprintf(stderr, "vslop: %s, the VM's disk, has images on top of it (for example %s);\n"
                    "  writing to it would corrupt them, so it is opened read-only;\n", top_path, child);
        else
            fprintf(stderr, "vslop: %s has VirtualBox snapshots on top of it (for example %s);\n"
                    "  writing to it would corrupt them, so it is opened read-only. To run the VM's current\n"
                    "  state, pass the VM's .vbox file (-hda MyVM.vbox) or its newest disk image.\n", top_path, child);
        fprintf(stderr, "  the guest's writes are kept in memory (up to %llu MB) and LOST when vslop exits.\n",
                (unsigned long long)(VDI_OVERLAY_MAX >> 20));
        d->vdi = vdi_overlay(top);
    } else {
        d->vdi = top;
    }
    d->h = top->h;
    d->nsec = top->size / d->ssz;
    vdi_find_release();
    return 1;
}

static uint64_t vdi_block_at(const Vdi *v, uint32_t idx)
{
    /* (uint64_t) first: SEC-012's header-time caps make bsize+extra safe in
     * 32 bits today, but compute this in 64 bits anyway rather than rely on
     * the caps never changing. */
    return v->off_data + (uint64_t)idx * ((uint64_t)v->bsize + v->extra) + v->extra;
}

/* Read bytes [off, off+n) of the disk as image v and its parents see it.
 * Past the end of an image's blocks (a parent smaller than its child) reads
 * as zeros. */
static int vdi_read_lv(const Vdi *v, uint64_t off, uint8_t *buf, uint32_t n)
{
    if (!v) { memset(buf, 0, n); return 1; }
    if (v->raw) {   /* the file is the disk; past its end, zeros */
        uint64_t have = off < v->size ? v->size - off : 0;
        uint32_t k = have < n ? (uint32_t)have : n;
        if (k && !host_pread(v->h, off, buf, k)) return 0;
        if (k < n) memset(buf + k, 0, n - k);
        return 1;
    }
    while (n) {
        uint64_t b = off / v->bsize;
        uint32_t in = (uint32_t)(off % v->bsize);
        uint32_t chunk = v->bsize - in < n ? v->bsize - in : n;
        if (b >= v->nblocks) {
            memset(buf, 0, chunk);
        } else if (v->mem) {
            if (v->mem[b]) memcpy(buf, v->mem[b] + in, chunk);
            else if (!vdi_read_lv(v->parent, off, buf, chunk)) return 0;
        } else {
            uint32_t e = v->map[b];
            if (e < VDI_ZERO) {
                if (!host_pread(v->h, vdi_block_at(v, e) + in, buf, chunk)) return 0;
            } else if (e == VDI_ZERO || !v->parent) {
                memset(buf, 0, chunk);
            } else if (!vdi_read_lv(v->parent, off, buf, chunk)) {
                return 0;
            }
        }
        off += chunk; buf += chunk; n -= chunk;
    }
    return 1;
}

/* Write bytes [off, off+n) into the top level v (a file or the overlay). */
static int vdi_write_top(Vdi *v, uint64_t off, const uint8_t *buf, uint32_t n)
{
    if (v->ro) return 0;
    while (n) {
        uint64_t b = off / v->bsize;
        uint32_t in = (uint32_t)(off % v->bsize);
        uint32_t chunk = v->bsize - in < n ? v->bsize - in : n;
        if (b >= v->nblocks) return 0;
        if (v->mem) {
            uint8_t *p = v->mem[b];
            if (!p) {
                if (v->mem_used + v->bsize > VDI_OVERLAY_MAX) {
                    log_once(LOG_WARN, "the in-memory overlay is full (%llu MB); further writes fail",
                             (unsigned long long)(VDI_OVERLAY_MAX >> 20));
                    return 0;
                }
                if (!(p = (uint8_t *)malloc(v->bsize))) return 0;
                if (chunk < v->bsize && !vdi_read_lv(v->parent, b * v->bsize, p, v->bsize)) { free(p); return 0; }
                v->mem[b] = p;
                v->mem_used += v->bsize;
            }
            memcpy(p + in, buf, chunk);
        } else {
            uint32_t e = v->map[b];
            if (e < VDI_ZERO) {
                if (!host_pwrite(v->h, vdi_block_at(v, e) + in, buf, chunk)) return 0;
            } else {
                /* first write to this block in this image: a new block
                 * holding the block's current contents (zeros, or copied up
                 * from the parents) with the write applied, written whole
                 * into a slot no block uses (a free one, or appended); then
                 * an appended slot is counted in the header; then the map
                 * points at it. A failure at any step leaves at most an
                 * unused slot (disk_vdi.h, crash safety). */
                if (!v->nfree && v->nalloc >= v->nblocks) return 0;   /* cannot happen: every block is allocated once */
                uint8_t *blk = (uint8_t *)calloc(1, (size_t)v->bsize + v->extra);
                if (!blk) return 0;
                if (e == VDI_FREE && v->parent && chunk < v->bsize &&
                    !vdi_read_lv(v->parent, b * v->bsize, blk + v->extra, v->bsize)) { free(blk); return 0; }
                memcpy(blk + v->extra + in, buf, chunk);
                int appended = !v->nfree;
                uint32_t idx = appended ? v->nalloc : v->freel[--v->nfree];
                int ok = host_pwrite(v->h, vdi_block_at(v, idx) - v->extra, blk, v->bsize + v->extra);
                free(blk);
                if (!ok) { if (!appended) v->freel[v->nfree++] = idx; return 0; }
                if (appended) {
                    uint32_t na = v->nalloc + 1;
                    if (!vdi_pwrite32(v->h, 0x184, na)) return 0;
                    v->nalloc = na;
                }
                if (!vdi_pwrite32(v->h, v->off_map + b * 4, idx)) { v->freel[v->nfree++] = idx; return 0; }
                v->map[b] = idx;
            }
        }
        off += chunk; buf += chunk; n -= chunk;
    }
    return 1;
}

/* Bytes [off, off+n) of the virtual disk. */
int vdi_rw(Disk *d, uint64_t off, uint8_t *buf, uint32_t n, int wr)
{
    return wr ? vdi_write_top(d->vdi, off, buf, n) : vdi_read_lv(d->vdi, off, buf, n);
}

/* TRIM (disk_vdi.h). Each whole block first stops using its slot (the map
 * entry, in the file and here), then the slot's data is punched out of the
 * file and the slot goes on the free list: a failure part-way leaves a slot
 * nobody uses, never a map entry pointing at freed data. */
int vdi_discard(Disk *d, uint64_t off, uint64_t n)
{
    Vdi *v = d->vdi;
    if (!v || v->mem || v->ro || !v->freel) return 1;   /* the in-memory overlay: nothing on the host to give back */
    uint64_t b0 = (off + v->bsize - 1) / v->bsize, b1 = (off + n) / v->bsize;   /* whole blocks [b0, b1) */
    if (b1 > v->nblocks) b1 = v->nblocks;
    uint32_t gone = v->parent ? VDI_ZERO : VDI_FREE;     /* zeros, not the parent's older data */
    for (uint64_t b = b0; b < b1; b++) {
        uint32_t e = v->map[b];
        if (e == VDI_ZERO || (e == VDI_FREE && !v->parent)) continue;
        if (!vdi_pwrite32(v->h, v->off_map + b * 4, gone)) { host_io_error(); return 1; }
        v->map[b] = gone;
        if (e < VDI_ZERO) {
            host_punch(v->h, vdi_block_at(v, e) - v->extra, (uint64_t)v->bsize + v->extra);
            v->freel[v->nfree++] = e;
        }
    }
    host_io_error();
    return 1;
}

/* ------------------------------------------------- live snapshots */
#if defined(__MINGW32__)
__attribute__((format(gnu_printf, 3, 4)))
#elif defined(__GNUC__)
__attribute__((format(printf, 3, 4)))
#endif
static int vdi_refuse(char *err, size_t errn, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(err, errn, fmt, a);
    va_end(a);
    return 0;
}
/* Open path for writing as a chain's new top: a differencing image whose
 * parent is (uuid, modify), of the disk's size. NULL = refused. */
static Vdi *vdi_open_top(const char *path, const uint8_t uuid[16], const uint8_t modify[16], uint64_t size,
                         char *err, size_t errn)
{
    HostFile h;
    int ro = 0;
    VdiHdr hd;
    const char *why = NULL;
    char us[40];
    int opened = host_open(&h, path, 1, &ro);
    if (!opened || ro) {
        if (opened) host_close(h);
        snprintf(err, errn, "cannot open %s for writing%s", path, host_open_why(ro));
        return NULL;
    }
    if (!vdi_hdr(h, &hd, &why) || why) snprintf(err, errn, "%s: %s", path, why ? why : "not a VDI image");
    else if (hd.type != 4) snprintf(err, errn, "%s is not a differencing image", path);
    else if (!vdi_uuid_eq(hd.link, uuid) || (!vdi_uuid_zero(hd.pmodify) && !vdi_uuid_eq(hd.pmodify, modify)))
        snprintf(err, errn, "%s does not build on the image %s as it is now", path, vdi_uuid_str(uuid, us));
    else if (hd.size != (size & ~(uint64_t)511)) snprintf(err, errn, "%s is not the disk's size", path);   /* as vdi_create_diff() rounds */
    else {
        Vdi *v = vdi_level_chk(h, path, &hd, 0, err, errn);
        if (v) return v;
    }
    host_close(h);
    return NULL;
}
static int vdi_set_top(Disk *d, Vdi *top)
{
    char *p = (char *)malloc(strlen(top->path) + 1);
    if (!p) return 0;
    memcpy(p, top->path, strlen(top->path) + 1);
    free(d->path);
    d->path = p;
    d->vdi = top;
    d->h = top->h;
    return 1;
}

/* disk_vdi.h */
int vdi_push(Disk *d, const char *path, const uint8_t raw_uuid[16], char *err, size_t errn)
{
    Vdi *old = d->vdi;
    if (!d->present || d->ro || (old && (old->mem || old->ro || old->raw || !old->has_h)))
        return vdi_refuse(err, errn, "the disk is not one vslop writes to a file");
    if (!old && (d->off || !raw_uuid || !d->path)) return vdi_refuse(err, errn, "the disk is not a whole raw file");
    uint64_t size = old ? old->size : host_size(d->h);
    Vdi *top = vdi_open_top(path, old ? old->uuid : raw_uuid, old ? old->modify : raw_uuid, size, err, errn);
    if (!top) return 0;
    Vdi *par = old;
    if (!old) {   /* the raw file becomes the chain's base, on the handle it is open on */
        par = (Vdi *)calloc(1, sizeof *par);
        char *pd = par ? (char *)malloc(strlen(d->path) + 1) : NULL;
        if (!pd) { free(par); vdi_free_level(top, 1); return vdi_refuse(err, errn, "out of memory"); }
        memcpy(pd, d->path, strlen(d->path) + 1);
        par->all_next = vdi_all; vdi_all = par;
        par->h = d->h; par->has_h = 1; par->raw = 1; par->path = pd;
        par->size = size; par->bsize = top->bsize;
        par->nblocks = (uint32_t)((size + top->bsize - 1) / top->bsize);
        memcpy(par->uuid, raw_uuid, 16); memcpy(par->modify, raw_uuid, 16);
    }
    if (!vdi_set_top(d, top)) {
        if (!old) { par->has_h = 0; vdi_free_level(par, 0); }
        vdi_free_level(top, 1);
        return vdi_refuse(err, errn, "out of memory");
    }
    par->ro = 1;   /* frozen: only read from now on, through the new top */
    free(par->freel); par->freel = NULL; par->nfree = 0;
    top->parent = par;
    d->nsec = top->size / d->ssz;
    vdi_note_ids(d->vdi);
    return 1;
}

/* disk_vdi.h */
int vdi_switch(Disk *d, const char *const *paths, const DsImage *const *ims, int n, char *err, size_t errn)
{
    Vdi *old = d->vdi;
    if (!d->present || d->ro || !old || old->mem || old->ro || old->raw || n < 2 || n > VDI_MAX_DEPTH)
        return vdi_refuse(err, errn, "the disk is not a snapshot chain vslop writes to");
    Vdi *ol[VDI_MAX_DEPTH], *nv[VDI_MAX_DEPTH];   /* the old and the new levels, top first */
    int m = 0, k = 0, nn = 0, ok = 1;
    for (Vdi *o = old; o && m < VDI_MAX_DEPTH; o = o->parent) ol[m++] = o;
    /* k: the new chain's lowest levels the running one has already (never
     * its top); they are kept open, not opened twice */
    while (k < m - 1 && k < n - 1 && vdi_uuid_eq(ol[m - 1 - k]->uuid, ims[n - 1 - k]->uuid) &&
           !ol[m - 1 - k]->raw == !ims[n - 1 - k]->raw)
        k++;
    for (int i = 0; ok && i < n - k; i++) {
        Vdi *above = nn ? nv[nn - 1] : NULL, *v = NULL;
        if (ims[i]->raw) {
            if (!above || i != n - 1) ok = vdi_refuse(err, errn, "%s: a raw image can only be a chain's base", paths[i]);
            else ok = (v = vdi_raw_chk(paths[i], ims[i], above, err, errn)) != NULL;
        } else {
            HostFile h;
            int ro = 0;
            VdiHdr hd;
            const char *why = NULL;
            if (!host_open(&h, paths[i], !i, &ro)) {
                ok = vdi_refuse(err, errn, "cannot open %s%s", paths[i], host_open_why(ro));
            } else {
                if (!i && ro) ok = vdi_refuse(err, errn, "%s cannot be written", paths[i]);
                else if (!vdi_hdr(h, &hd, &why) || why) ok = vdi_refuse(err, errn, "%s: %s", paths[i], why ? why : "not a VDI image");
                else if (!vdi_uuid_eq(hd.uuid, ims[i]->uuid)) ok = vdi_refuse(err, errn, "%s is not the image snapshots.cfg lists", paths[i]);
                else if (i < n - 1 ? hd.type != 4 || !vdi_uuid_eq(hd.link, ims[i + 1]->uuid) : hd.type == 4)
                    ok = vdi_refuse(err, errn, "%s does not build on the image snapshots.cfg lists below it", paths[i]);
                else ok = (v = vdi_level_chk(h, paths[i], &hd, i > 0, err, errn)) != NULL;
                if (!v) host_close(h);
            }
        }
        if (v) { nv[nn++] = v; if (above) above->parent = v; }
        if (ok && above && !vdi_uuid_zero(above->pmodify) && !vdi_uuid_eq(above->pmodify, v->modify))
            ok = vdi_refuse(err, errn, "%s has been changed since %s was made on it", paths[i], above->path);
    }
    if (ok && k) {   /* the lowest new level on the kept ones */
        Vdi *lo = nv[nn - 1], *sh = ol[m - k];
        if (!vdi_uuid_zero(lo->pmodify) && !vdi_uuid_eq(lo->pmodify, sh->modify))
            ok = vdi_refuse(err, errn, "%s has been changed since %s was made on it", sh->path, lo->path);
        lo->parent = sh;
    }
    if (ok && nv[0]->size != old->size) ok = vdi_refuse(err, errn, "%s is not the disk's size", paths[0]);
    if (ok && !vdi_set_top(d, nv[0])) ok = vdi_refuse(err, errn, "out of memory");
    if (!ok) {   /* refused: d runs on as before; what was opened is closed */
        while (nn) vdi_free_level(nv[--nn], 1);
        return 0;
    }
    for (int j = 0; j < m - k; j++) vdi_free_level(ol[j], 1);   /* the old top and the levels only it used */
    d->nsec = nv[0]->size / d->ssz;
    vdi_note_ids(d->vdi);
    return 1;
}

/* One image of a chain after its drive went away (disk_reopen()). */
/* Which file each image of the chain is (for vdi_reopen(); its own file
 * only, not a parent shared with another chain - has_h). */
void vdi_note_ids(Vdi *top)
{
    for (Vdi *v = top; v; v = v->parent)
        if (v->has_h) { v->fid_ok = host_file_id(v->h, v->fid); v->fsize = host_size(v->h); }
}
/* A file found again after its drive went away: can it be read, at both
 * ends? A drive that is back but not ready (BitLocker still locked, still
 * mounting) opens or answers late; until then vslop waits (0), and only a
 * file that reads well is compared with the one that went away. */
int disk_file_readable(HostFile h)
{
    uint8_t b[512];
    uint64_t sz = host_size(h);
    int ok = sz >= 512 && host_pread(h, 0, b, 512) && host_pread(h, sz - 512, b, 512);
    host_io_error();
    return ok;
}
int vdi_reopen(Vdi *v, char *why, size_t n)
{
    uint8_t b;
    int alive = host_pread(v->h, 0, &b, 1);
    host_io_error();
    if (alive) return 1;   /* a passing failure: the same handle works again */
    HostFile h;
    int ro = 0;
    if (!v->path || !host_open(&h, v->path, !v->ro, &ro)) return 0;
    if (!disk_file_readable(h) || (ro && !v->ro)) {
        host_close(h);
        snprintf(why, n, "%s is there again but %s yet (a locked drive? unlock it): waiting", v->path,
                 ro && !v->ro ? "opens only read-only" : "cannot be read");
        return 0;
    }
    uint64_t id[2];
    int same = 1;
    if (same && v->fid_ok) same = host_file_id(h, id) && id[0] == v->fid[0] && id[1] == v->fid[1];
    if (same && v->raw) same = host_size(h) == v->fsize;
    if (same && !v->raw) {   /* a VDI: the same image, by its UUID */
        VdiHdr hd;
        const char *err = NULL;
        same = vdi_header(h, &hd, &err) == 1 && !err && !memcmp(hd.uuid, v->uuid, 16);
    }
    if (!same) {
        host_close(h);
        snprintf(why, n, "%s is there again but is not the same image: not used (put the right one back)", v->path);
        return -1;
    }
    host_close(v->h);
    v->h = h;
    fprintf(stderr, "vslop: %s opened again (its drive is back)\n", v->path);
    return 1;
}

/* vslop -compact IMAGE.vdi (VM stopped): blocks of the image that hold only
 * zeros stop being stored, and the used blocks move down into the slots no
 * block uses, so the file shrinks to the blocks it needs. In place, in an
 * order that keeps the image whole at every step (a block is copied into a
 * free slot and flushed before the map points at it; the header's count and
 * the file's end shrink last), like VBoxManage modifymedium --compact.
 * Refused for an image other images build on (snapshots) and for the
 * in-memory case. */
int vdi_compact(const char *path)
{
    Disk d;
    memset(&d, 0, sizeof d);
    d.ssz = 512;
    if (!vdi_open(&d, path, 1)) return 0;
    Vdi *v = d.vdi;
    if (v->mem) die("%s: other images (snapshots) are based on it; compacting it would corrupt them", path);
    if (d.ro || v->ro) die("%s: cannot open it for writing", path);
    uint64_t stride = (uint64_t)v->bsize + v->extra, before = host_alloc_size(v->h), fbefore = host_size(v->h);
    uint8_t *blk = (uint8_t *)malloc((size_t)stride);
    uint32_t *owner = (uint32_t *)malloc((size_t)v->nalloc * 4 + 4);   /* slot -> block, or VDI_FREE */
    if (!blk || !owner) die("out of memory");
    uint32_t zeros = 0, moved = 0;
    /* 1. blocks of zeros: unmapped (zeros in a differencing image, which
     * must not show the parent's data instead) */
    uint32_t gone = v->parent ? VDI_ZERO : VDI_FREE;
    int last_percent = -1;
    for (uint32_t b = 0; b < v->nblocks; b++) {
        int percent = (int)(100.0 * b / v->nblocks);
        if (percent != last_percent) {
            fprintf(stderr, "\rScanning VDI %d%%", percent);
            last_percent = percent;
        }
        uint32_t e = v->map[b];
        if (e >= VDI_ZERO) continue;
        if (!host_pread(v->h, vdi_block_at(v, e), blk, v->bsize)) die("%s: cannot read block %u", path, b);
        uint32_t i = 0;
        while (i < v->bsize && !blk[i]) i++;
        if (i < v->bsize) continue;
        if (!vdi_pwrite32(v->h, v->off_map + (uint64_t)b * 4, gone)) die("%s: cannot write the block map", path);
        v->map[b] = gone;
        zeros++;
    }
    fprintf(stderr, "\rScanning VDI 100%%\n");
    /* 2. the used blocks move down into unused slots, from the top */
    for (uint32_t i = 0; i < v->nalloc; i++) owner[i] = VDI_FREE;
    uint32_t live = 0;
    for (uint32_t b = 0; b < v->nblocks; b++)
        if (v->map[b] < VDI_ZERO) { owner[v->map[b]] = b; live++; }
    if (!host_flush(v->h)) die("%s: cannot flush", path);
    /* each stored block at or past slot "live" moves once, into a free slot
     * below it: the count is known now, for the progress line (owner bug
     * #7: a big image sat silent in this phase after the scan's 100%) */
    uint32_t to_move = 0;
    for (uint32_t i = live; i < v->nalloc; i++) to_move += owner[i] != VDI_FREE;
    last_percent = -1;
    uint32_t lo = 0, hi = v->nalloc;
    for (;;) {
        while (lo < hi && owner[lo] != VDI_FREE) lo++;
        while (hi > lo && owner[hi - 1] == VDI_FREE) hi--;
        if (lo >= hi) break;
        int percent = to_move ? (int)(100.0 * moved / to_move) : 100;
        if (percent != last_percent) {
            fprintf(stderr, "\rMoving blocks %d%% (%u of %u)", percent, moved, to_move);
            last_percent = percent;
        }
        uint32_t src = hi - 1, b = owner[src];
        if (!host_pread(v->h, vdi_block_at(v, src) - v->extra, blk, (uint32_t)stride) ||
            !host_pwrite(v->h, vdi_block_at(v, lo) - v->extra, blk, (uint32_t)stride) || !host_flush(v->h))
            die("%s: cannot move block %u (the image is still whole; nothing more was changed)", path, b);
        if (!vdi_pwrite32(v->h, v->off_map + (uint64_t)b * 4, lo))
            die("%s: cannot write the block map (the image is still whole)", path);
        v->map[b] = lo;
        owner[lo] = b; owner[src] = VDI_FREE;
        moved++;
    }
    if (to_move) fprintf(stderr, "\rMoving blocks 100%% (%u of %u)\n", moved, to_move);
    /* 3. the count, then the file's end */
    if (!host_flush(v->h) || !vdi_pwrite32(v->h, 0x184, live) || !host_flush(v->h))
        die("%s: cannot write the header (the image is still whole)", path);
    v->nalloc = live;
    if (!host_truncate(v->h, v->off_data + (uint64_t)live * stride) || !host_flush(v->h))
        fprintf(stderr, "vslop: %s: could not shorten the file (the image is fine; its unused end stays)\n", path);
    uint64_t after = host_alloc_size(v->h), fafter = host_size(v->h);
    printf("vslop: %s: %u blocks of zeros dropped, %u blocks moved, %u of %u blocks stored\n"
           "  file %llu -> %llu bytes, on the drive %llu -> %llu bytes\n", path, zeros, moved, live, v->nblocks,
           (unsigned long long)fbefore, (unsigned long long)fafter, (unsigned long long)before, (unsigned long long)after);
    free(blk); free(owner);
    vdi_release_all();
    free(d.path);
    return 1;
}
