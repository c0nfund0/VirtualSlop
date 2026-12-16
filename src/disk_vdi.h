/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * disk_vdi.h - VirtualBox disk images (.vdi), read and written in place,
 * including VMs with snapshots (chains of differencing images).
 *
 * Included by vslop_core.h; disk_open() calls vdi_open() first, and
 * disk_rw() comes here for a VDI, so a VirtualBox VM's disk boots without
 * converting it.
 *
 * Header (VDI 1.1, little-endian; offsets from the start of the file):
 *   000h  64 bytes  text ("<<< Oracle VM VirtualBox Disk Image >>>\n")
 *   040h  u32  signature BEDA107Fh        044h  u32  version (1.1 = 00010001h)
 *   048h  u32  header size, counted from 048h (180h, or 190h with LCHS geometry)
 *   04Ch  u32  image type: 1 dynamic, 2 fixed, 4 differencing (a snapshot)
 *   050h  u32  flags     054h  256 bytes comment
 *   154h  u32  block map offset            158h  u32  data offset
 *   15Ch  16 bytes legacy geometry         16Ch  u32  unused
 *   170h  u64  disk size in bytes          178h  u32  block size (normally 1 MB)
 *   17Ch  u32  extra bytes before each block's data
 *   180h  u32  blocks in the disk          184h  u32  blocks allocated in this file
 *   188h  uuid this image                  198h  uuid last modification
 *   1A8h  uuid parent image (differencing images)
 *   1B8h  uuid parent's last modification when this image was made
 * The block map has one u32 per block of the virtual disk: its index in the
 * data area (data at offset + index * (block size + extra) + extra), or
 * FFFFFFFFh (not in this file) or FFFFFFFEh (all zeros). A UUID is
 * VirtualBox's RTUUID as stored on x86: the first three fields little-endian
 * ("{01020304-0506-0708-...}" is stored 04 03 02 01 06 05 08 07 ...).
 *
 * Snapshots: when VirtualBox takes a snapshot it freezes the VM's disk image
 * and puts a new differencing image on top (in the VM's Snapshots folder);
 * the VM then writes only to the newest one. A block that is FFFFFFFFh in an
 * image is read from its parent, and so on down to the base image (dynamic
 * or fixed), where it reads as zeros; FFFFFFFEh reads as zeros and does not
 * look further. Rules kept here:
 *  - Only the top image of a chain is ever opened for writing. A first write
 *    to a block it does not have copies the block's current contents up the
 *    chain into a new block of the top image (copy on write), then writes.
 *  - Parents are opened read-only and never modified. Each parent must be
 *    the image the child was made from: its UUID is the child's parent UUID
 *    and its modification UUID is the one the child recorded (else it has
 *    been changed since, and the snapshot's data no longer fits it).
 *  - An image that has children (snapshots on top of it, found in the VM's
 *    .vbox file or by a differencing image in the nearby folders naming it as
 *    parent) is never written: writing it would change what every snapshot
 *    above it contains. The guest then gets an in-memory overlay: its writes
 *    are kept in RAM and lost when vslop exits; vslop says so.
 * Parents are found through the VM's .vbox file (given as -hda, or found in
 * the image's folder or the one above), else by reading the headers of the
 * .vdi files in the image's folder, its Snapshots subfolder and the folder
 * above. See disk_vbox.h for the .vbox file.
 *
 * Every header value, offset, block map entry and size comes from an
 * untrusted file and is checked before use (SECURITY.md SEC-012).
 */
#ifndef MAYBE_UNUSED   /* test harnesses include this file without vslop_core.h */
#define MAYBE_UNUSED __attribute__((unused))
#endif
#include "disk_vbox.h"

#define VDI_FREE 0xFFFFFFFFu
#define VDI_ZERO 0xFFFFFFFEu
#define VDI_MAX_DEPTH 64              /* images in one chain */
#define VDI_MAX_CAND 4096             /* .vdi files looked at when searching for parents */
#define VDI_OVERLAY_MAX (4ull << 30)  /* guest writes kept in memory, at most */

typedef struct {
    uint32_t type, hdr, bsize, extra, nblocks, nalloc, off_map, off_data;
    uint64_t size;
    uint8_t uuid[16], modify[16], link[16], pmodify[16];   /* zero when the header has none */
} VdiHdr;

typedef struct Vdi {
    struct Vdi *parent;    /* next older image of the chain; NULL at the base */
    struct Vdi *all_next;  /* every Vdi made, for vdi_release_all() */
    HostFile h;
    int has_h, ro;
    char *path;
    uint32_t *map;         /* block map, as in the file (file levels) */
    uint8_t **mem;         /* the in-memory overlay level: one buffer per written block */
    uint64_t size, mem_used;
    uint32_t type, nblocks, nalloc, bsize, extra, off_map, off_data;
    uint8_t uuid[16], modify[16], link[16], pmodify[16];
} Vdi;

static Vdi *vdi_all;
/* -vbox-snapshot NAME: start a .vbox VM from that snapshot (set by the platform's options) */
static const char *vdi_snapshot;
static int vdi_snapshot_used;

static uint32_t vdi_rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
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

/* One image of a chain, from its open file and checked header: reads and
 * checks the block map. Dies on a damaged one. */
static Vdi *vdi_level(HostFile f, const char *path, const VdiHdr *hd, int ro)
{
    Vdi *v = (Vdi *)calloc(1, sizeof *v);
    if (!v) die("out of memory");
    v->all_next = vdi_all; vdi_all = v;
    v->h = f; v->has_h = 1; v->ro = ro;
    v->path = vdi_strdup(path);
    v->type = hd->type; v->size = hd->size; v->bsize = hd->bsize; v->extra = hd->extra;
    v->nblocks = hd->nblocks; v->nalloc = hd->nalloc; v->off_map = hd->off_map; v->off_data = hd->off_data;
    memcpy(v->uuid, hd->uuid, 16); memcpy(v->modify, hd->modify, 16);
    memcpy(v->link, hd->link, 16); memcpy(v->pmodify, hd->pmodify, 16);
    v->map = (uint32_t *)malloc((size_t)v->nblocks * 4 + 4);
    if (!v->map || !host_pread(f, v->off_map, v->map, v->nblocks * 4)) die("%s: cannot read the VDI block map", path);
    /* each entry in range, and no data block used by two disk blocks (a
     * write to one would show up in the other) */
    uint8_t *used = (uint8_t *)calloc((size_t)v->nalloc / 8 + 1, 1);
    if (!used) die("out of memory");
    for (uint32_t i = 0; i < v->nblocks; i++) {
        uint32_t e = v->map[i];
        if (e >= VDI_ZERO) continue;
        if (e >= v->nalloc || (used[e / 8] >> (e % 8) & 1)) { free(used); die("%s: damaged VDI block map", path); }
        used[e / 8] |= (uint8_t)(1 << (e % 8));
    }
    free(used);
    return v;
}

/* Frees every image and closes every file vdi_open() made (for the test and
 * fuzz harnesses, which go on after a refused image). */
static void vdi_find_release(void);
MAYBE_UNUSED static void vdi_release_all(void)
{
    while (vdi_all) {
        Vdi *v = vdi_all;
        vdi_all = v->all_next;
        if (v->has_h) host_close(v->h);
        if (v->mem) for (uint32_t i = 0; i < v->nblocks; i++) free(v->mem[i]);
        free(v->mem); free(v->map); free(v->path); free(v);
    }
    vdi_find_release();
}

/* ------------------------------------------------- finding the chain */
typedef struct { char *path; VdiHdr h; } VdiCand;
typedef struct {
    VbMachine vb; char *vbpath, *vbdir; int have_vb;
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

/* a registry location as a path: relative ones are in the .vbox's folder */
static char *vdi_vb_path(VdiFind *f, const char *loc)
{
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
    if (err) { fprintf(stderr, "vslop: note: ignoring %s: %s\n", gp, err); free(gp); return; }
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
    const char *err = vb_load(p, &f->vb);
    if (err) {
        fprintf(stderr, "vslop: note: ignoring %s: %s\n", p, err);
        free(p);
        return 1;
    }
    f->have_vb = 1;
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

/* Open the image `want` (its UUID) read-only as the parent of child. */
static Vdi *vdi_open_parent(VdiFind *f, const Vdi *child)
{
    const uint8_t *want = child->link;
    char us[40];
    HostFile h;
    int ro;
    VdiHdr hd;
    const char *err;
    /* 1: the .vbox file's media registry */
    int i = vdi_vb_disk(f, want);
    if (i >= 0 && f->vb.disk[i].loc) {
        if (f->vb.disk[i].fmt && !vdi_ends_ci(f->vb.disk[i].fmt, "vdi"))
            die("%s: its parent %s is a %s image; vslop reads VDI images only", child->path, f->vb.disk[i].loc, f->vb.disk[i].fmt);
        char *p = vdi_vb_path(f, f->vb.disk[i].loc);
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
            fprintf(stderr, "vslop: note: cannot open %s (from %s); looking for the image in the folders\n", p, f->vbpath);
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
    if (!host_open(&h, f->c[hit].path, 0, &ro)) die("cannot open %s", f->c[hit].path);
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
    memcpy(uuid_out, u, 16);
    return vdi_vb_path(f, m->disk[d].loc);
}

/* 1 = path is a VDI image or a VirtualBox VM (.vbox) and d is set up (d->h,
 * d->ro, d->vdi, d->nsec); 0 = neither, nothing left open. Dies on an image
 * or chain it cannot use. rw = the disk is meant to be writable. */
static int vdi_open(Disk *d, const char *path, int rw)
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
    int ro;
    VdiHdr hd;
    const char *err;
    if (!host_open(&h, top_path, 0, &ro)) {
        if (vbox) die("%s: cannot open the VM's disk %s", path, top_path);
        vdi_find_release();
        return 0;
    }
    if (!vdi_hdr(h, &hd, &err)) {
        host_close(h);
        if (vbox) die("%s: the VM's disk %s is not a VDI image", path, top_path);
        vdi_find_release();
        return 0;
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
    int overlay = rw && (snap || child);
    if (rw && !overlay) {
        /* reopen for writing (after closing the read-only handle: on Windows
         * it would refuse a second handle that writes), and check it is
         * still the image just checked */
        Vdi *p = top->parent;
        host_close(top->h);
        top->has_h = 0;   /* the read-only one stays in vdi_all, unused */
        HostFile w;
        int wro;
        VdiHdr h2;
        if (!host_open(&w, top_path, 1, &wro)) die("cannot open %s again", top_path);
        if (!vdi_hdr(w, &h2, &err) || err || !vdi_uuid_eq(h2.uuid, hd.uuid) || !vdi_uuid_eq(h2.modify, hd.modify) ||
            !vdi_uuid_eq(h2.link, hd.link) || h2.nalloc != hd.nalloc || h2.size != hd.size || h2.type != hd.type) {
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
                    static int told;
                    if (!told++) fprintf(stderr, "vslop: the in-memory overlay is full (%llu MB); further writes fail\n",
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
                /* first write to this block in this image: append a new block
                 * holding the block's current contents (zeros, or copied up
                 * from the parents) with the write applied, then point the
                 * map at it, then count it */
                if (v->nalloc >= v->nblocks) return 0;   /* cannot happen: every block is allocated once */
                uint8_t *blk = (uint8_t *)calloc(1, (size_t)v->bsize + v->extra);
                if (!blk) return 0;
                if (e == VDI_FREE && v->parent && chunk < v->bsize &&
                    !vdi_read_lv(v->parent, b * v->bsize, blk + v->extra, v->bsize)) { free(blk); return 0; }
                memcpy(blk + v->extra + in, buf, chunk);
                uint32_t idx = v->nalloc;
                int ok = host_pwrite(v->h, vdi_block_at(v, idx) - v->extra, blk, v->bsize + v->extra);
                free(blk);
                if (!ok) return 0;
                v->map[b] = idx;
                v->nalloc++;
                if (!host_pwrite(v->h, v->off_map + b * 4, &v->map[b], 4) ||
                    !host_pwrite(v->h, 0x184, &v->nalloc, 4)) return 0;
            }
        }
        off += chunk; buf += chunk; n -= chunk;
    }
    return 1;
}

/* Bytes [off, off+n) of the virtual disk. */
static int vdi_rw(Disk *d, uint64_t off, uint8_t *buf, uint32_t n, int wr)
{
    return wr ? vdi_write_top(d->vdi, off, buf, n) : vdi_read_lv(d->vdi, off, buf, n);
}
