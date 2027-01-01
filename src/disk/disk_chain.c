/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_chain.c - see disk_chain.h. */
#include "disk/disk_chain.h"
#include "disk/disk_vhd.h"
#include "disk/disk_vhdx.h"
#include "disk/disk_vhdx_host.h"
#include "disk/disk_snap.h"
#include <time.h>

/* One file of a chain. The top's handle is the Disk's (own 0); parents'
 * are the chain's (own 1). */
typedef struct VxLevel {
    int kind;
    HostFile h;
    int own;
    Vhd *vhd;
    Vhdx *vhdx;
    char *path;
    struct VxLevel *parent;
} VxLevel;
struct VhdxDisk { VxLevel *lv; };   /* (levels are never moved: a format's io points at its level) */

static int vc_fail(char *err, size_t errn, const char *fmt, ...)
#if defined(__MINGW32__)
    __attribute__((format(gnu_printf, 3, 4)))
#elif defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;
static int vc_fail(char *err, size_t errn, const char *fmt, ...)
{
    va_list a;
    va_start(a, fmt);
    vsnprintf(err, errn, fmt, a);
    va_end(a);
    return 0;
}
static char *vc_dup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* ------------------------------------------------------------ a level's file */
static int lv_rd(void *c, uint64_t off, void *buf, uint32_t n) { return host_pread(((VxLevel *)c)->h, off, buf, n); }
static int lv_wr(void *c, uint64_t off, const void *buf, uint32_t n) { return host_pwrite(((VxLevel *)c)->h, off, buf, n); }
static int lv_fl(void *c) { return host_flush(((VxLevel *)c)->h); }
static int lv_rs(void *c, uint64_t size) { return host_truncate(((VxLevel *)c)->h, size); }
static int lv_rnd(void *p, size_t n) { return host_random(p, n); }

/* the disk as this level reads it (a parent read for the level above) */
static int lv_read(void *c, uint64_t off, void *buf, uint32_t n)
{
    VxLevel *L = (VxLevel *)c;
    return L->vhd ? vhd_read(L->vhd, off, (uint8_t *)buf, n) : vhdx_read(L->vhdx, off, buf, n);
}
static int lv_write(VxLevel *L, uint64_t off, const void *buf, uint32_t n)
{
    return L->vhd ? vhd_write(L->vhd, off, (const uint8_t *)buf, n) : vhdx_write(L->vhdx, off, buf, n);
}
static uint64_t lv_size(const VxLevel *L)
{
    if (L->vhd) return L->vhd->size;
    VhdxInfo in;
    vhdx_info(L->vhdx, &in);
    return in.size;
}
static int lv_is_diff(const VxLevel *L)
{
    if (L->vhd) return L->vhd->diff;
    VhdxInfo in;
    vhdx_info(L->vhdx, &in);
    return in.has_parent;
}
/* uuid: what snapshots.cfg lists; link: what a child records */
static void lv_ident(const VxLevel *L, uint8_t uuid[16], uint8_t link[16])
{
    if (L->vhd) {
        if (uuid) memcpy(uuid, L->vhd->foot + 68, 16);
        if (link) memcpy(link, L->vhd->foot + 68, 16);
        return;
    }
    VhdxInfo in;
    vhdx_info(L->vhdx, &in);
    if (uuid) memcpy(uuid, in.page83, 16);
    if (link) memcpy(link, in.data_guid, 16);
}
/* VHD: the parent's footer time stamp, which a child records */
static uint32_t lv_stamp(const VxLevel *L)
{
    const uint8_t *f = L->vhd ? L->vhd->foot + 24 : NULL;
    return f ? (uint32_t)f[0] << 24 | (uint32_t)f[1] << 16 | (uint32_t)f[2] << 8 | f[3] : 0;
}
/* what the child says of its parent */
typedef struct {
    uint8_t linkage[16], linkage2[16];
    int has2;
    const char *rel, *abs;
} VxRef;
static VhdxParent lv_vpar;   /* (only ever used by one opener at a time: the disk layer's callers serialise) */
static void lv_ref(const VxLevel *L, VxRef *r)
{
    memset(r, 0, sizeof *r);
    if (L->vhd) {
        memcpy(r->linkage, L->vhd->puid, 16);
        r->rel = L->vhd->prel;
        r->abs = L->vhd->pabs;
        return;
    }
    vhdx_parent(L->vhdx, &lv_vpar);
    memcpy(r->linkage, lv_vpar.linkage, 16);
    memcpy(r->linkage2, lv_vpar.linkage2, 16);
    r->has2 = lv_vpar.has_linkage2;
    r->rel = lv_vpar.rel;
    r->abs = lv_vpar.abs;
}
/* Open the format on L->h: rw, VHDX keep (VHDX_KEEP_DATA_GUID). Its kind
 * from the bytes; 0 with err[0] == 0 when it is neither. */
static int lv_open(VxLevel *L, int rw, int keep, char *err, size_t errn)
{
    err[0] = 0;
    uint8_t id[8];
    uint64_t size = host_size(L->h);
    int x = size >= 8 && host_pread(L->h, 0, id, 8) && vhdx_probe(id, 8);
    host_io_error();
    if (x) {
        L->kind = VXC_VHDX;
        VhdxIo io = { lv_rd, rw ? lv_wr : NULL, rw ? lv_fl : NULL, rw ? lv_rs : NULL, lv_rnd, size, L };
        char why[200];
        L->vhdx = vhdx_open(&io, rw, VHDX_ALLOW_PARENT | (keep ? VHDX_KEEP_DATA_GUID : 0u), why, sizeof why);
        if (!L->vhdx) return vc_fail(err, errn, "cannot use this VHDX: %s", why);
        return 1;
    }
    VhdIo io = { L, lv_rd, lv_wr, lv_rs, size, lv_fl };
    L->vhd = vhd_open_io2(&io, !rw, VHD_ALLOW_PARENT, err, errn);
    host_io_error();
    if (!L->vhd) return 0;
    L->kind = VXC_VHD;
    L->vhd->file = L;
    return 1;
}
/* close L's format (a VHDX's log emptied when it was written); 1 = clean */
static int lv_close_fmt(VxLevel *L)
{
    int ok = 1;
    if (L->vhdx) ok = vhdx_close(L->vhdx);
    if (L->vhd) vhd_free(L->vhd);
    L->vhdx = NULL;
    L->vhd = NULL;
    return ok;
}
/* L's parents, then L's format and handle (when its own), path; not L itself */
static void lv_release(VxLevel *L)
{
    VxLevel *p = L->parent;
    while (p) {
        VxLevel *n = p->parent;
        lv_close_fmt(p);
        if (p->own) host_close(p->h);
        free(p->path);
        free(p);
        p = n;
    }
    L->parent = NULL;
    lv_close_fmt(L);
    if (L->own) host_close(L->h);
    free(L->path);
    L->path = NULL;
}
static void lv_attach_parent(VxLevel *L, VxLevel *P)
{
    L->parent = P;
    if (L->vhd) vhd_set_parent(L->vhd, lv_read, P);
    else vhdx_set_parent(L->vhdx, lv_read, P);
}

/* ------------------------------------------------------------ parent paths */
static int vc_sep(char c) { return c == '/' || c == '\\'; }
#define VC_COMPS 256
typedef struct {
    char pre[4];                 /* "", "/", "//", "X:", "X:/" */
    int n;
    char *c[VC_COMPS];           /* into buf */
    char buf[4096];
} VcPath;
/* a path split into its root and parts ("." dropped, ".." folded where it can be) */
static int vc_split(const char *s, VcPath *p)
{
    memset(p->pre, 0, sizeof p->pre);
    p->n = 0;
    size_t k = 0;
    if (s[0] && s[1] == ':' && ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z'))) {
        p->pre[k++] = s[0];
        p->pre[k++] = ':';
        s += 2;
    }
    if (vc_sep(s[0])) {
        int unc = !k && vc_sep(s[1]);   /* "//host/share" */
        p->pre[k++] = '/';
        if (unc) p->pre[k++] = '/';
    }
    if (strlen(s) >= sizeof p->buf) return 0;
    memcpy(p->buf, s, strlen(s) + 1);
    for (char *q = p->buf; *q; ) {
        while (vc_sep(*q)) *q++ = 0;
        if (!*q) break;
        char *c = q;
        while (*q && !vc_sep(*q)) q++;
        if (*q) *q++ = 0;
        if (!strcmp(c, ".")) continue;
        if (!strcmp(c, "..") && p->n && strcmp(p->c[p->n - 1], "..")) { p->n--; continue; }
        if (p->n >= VC_COMPS) return 0;
        p->c[p->n++] = c;
    }
    return 1;
}
static char *vc_join(const VcPath *p, int upto)
{
    size_t n = strlen(p->pre) + 2;
    for (int i = 0; i < upto; i++) n += strlen(p->c[i]) + 1;
    char *o = (char *)malloc(n);
    if (!o) return NULL;
    size_t k = (size_t)snprintf(o, n, "%s", p->pre);
    for (int i = 0; i < upto; i++) k += (size_t)snprintf(o + k, n - k, "%s%s", i ? "/" : "", p->c[i]);
    if (!k) snprintf(o, n, ".");
    return o;
}
/* a file name a locator may give: not a device, no stream, no wildcard,
 * not ending in a dot or space (Windows would drop it) */
static int vc_name_ok(const char *c)
{
    size_t n = strlen(c);
    if (!n || n > 255 || c[n - 1] == '.' || c[n - 1] == ' ') return 0;
    for (const char *q = c; *q; q++)
        if (strchr(":*?\"<>|", *q) || (unsigned char)*q < 0x20) return 0;
    static const char *const dev[] = { "con", "prn", "aux", "nul", "conin$", "conout$", "clock$" };
    char base[16];
    size_t b = 0;
    while (c[b] && c[b] != '.' && b + 1 < sizeof base) { base[b] = (char)(c[b] >= 'A' && c[b] <= 'Z' ? c[b] + 32 : c[b]); b++; }
    base[b] = 0;
    for (size_t i = 0; i < sizeof dev / sizeof dev[0]; i++) if (!strcmp(base, dev[i])) return 0;
    if (b == 4 && (!strncmp(base, "com", 3) || !strncmp(base, "lpt", 3)) && base[3] >= '0' && base[3] <= '9') return 0;
    return 1;
}
static int vc_ci_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a, y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y) return 0;
    }
    return !*a && !*b;
}
/* The file at cand (inside: rootn parts of the folder it must stay in)
 * reached through no link: its real path is the folder's real path with
 * the same parts after it. Without a way to tell (no canon), yes. */
static int vc_no_links(const VcPath *cand, int rootn)
{
    if (!dsnap_host || !dsnap_host->canon) return 1;
    char *root = vc_join(cand, rootn), *full = vc_join(cand, cand->n);
    static char rc[4096], cc[4096], want[8192];
    int ok = root && full && dsnap_host->canon(root, rc, sizeof rc) && dsnap_host->canon(full, cc, sizeof cc);
    if (ok) {
        size_t k = (size_t)snprintf(want, sizeof want, "%s", rc);
        for (int i = rootn; i < cand->n && k < sizeof want; i++) k += (size_t)snprintf(want + k, sizeof want - k, "/%s", cand->c[i]);
        ok = k < sizeof want && dsnap_same_path(want, cc);
    }
    free(root);
    free(full);
    return ok;
}
/* The parent the child at child_path names (r), confined (disk_chain.h).
 * NULL with err; *why_hostile 1 when a locator was refused for where it
 * leads (not merely missing). */
static char *vc_parent_path(const char *child_path, const VxRef *r, char *err, size_t errn)
{
    VcPath *d = (VcPath *)malloc(sizeof *d), *cand = (VcPath *)malloc(sizeof *cand);
    char *out = NULL;
    int refused = 0;
    if (!d || !cand) { free(d); free(cand); vc_fail(err, errn, "out of memory"); return NULL; }
    if (!vc_split(child_path, d) || !d->n) { vc_fail(err, errn, "the path of the image is too long"); goto done; }
    d->n--;   /* its folder */
    int up_ok = d->n && vc_ci_eq(d->c[d->n - 1], DSNAP_DIR);   /* in a Snapshots folder: the VM folder is one up */
    for (int which = 0; which < 2 && !out; which++) {
        const char *loc = which ? r->abs : r->rel;
        if (!loc || !loc[0]) continue;
        char tmp[UTF16_PATH_MAX];
        snprintf(tmp, sizeof tmp, "%s", loc);
        if (which) {   /* only the absolute path's file name, in the child's folder */
            char *b = tmp + strlen(tmp);
            while (b > tmp && !vc_sep(b[-1])) b--;
            memmove(tmp, b, strlen(b) + 1);
        }
        /* relative only: no root, drive, stream or device path */
        if (!tmp[0] || vc_sep(tmp[0]) || strchr(tmp, ':')) { refused = 1; continue; }
        *cand = *d;
        for (int i = 0; i < cand->n; i++) cand->c[i] = d->c[i] - d->buf + cand->buf;   /* (into its own copy) */
        int lowest = cand->n, bad = 0;
        size_t used = 0;
        for (int i = 0; i < cand->n; i++) used += strlen(cand->c[i]) + 1;
        /* the locator's parts after the folder's, in the rest of buf */
        char *q = cand->buf + sizeof cand->buf - 1 - strlen(tmp) - 1;
        if (q < cand->buf + used + 8) { bad = 1; } else {
            memcpy(q, tmp, strlen(tmp) + 1);
            for (char *s = q; *s && !bad; ) {
                while (vc_sep(*s)) *s++ = 0;
                if (!*s) break;
                char *c = s;
                while (*s && !vc_sep(*s)) s++;
                if (*s) *s++ = 0;
                if (!strcmp(c, ".")) continue;
                if (!strcmp(c, "..")) {
                    if (!cand->n || !strcmp(cand->c[cand->n - 1], "..")) { bad = 1; break; }
                    cand->n--;
                    if (cand->n < lowest) lowest = cand->n;
                    continue;
                }
                if (!vc_name_ok(c) || cand->n >= VC_COMPS) { bad = 1; break; }
                cand->c[cand->n++] = c;
            }
        }
        if (bad || cand->n <= lowest) { refused = 1; continue; }
        char *p = vc_join(cand, cand->n);
        if (!p) { vc_fail(err, errn, "out of memory"); goto done; }
        int rootn = up_ok ? d->n - 1 : d->n;
        if (!host_path_exists(p)) { free(p); continue; }
        if (lowest >= rootn && vc_no_links(cand, rootn)) out = p;       /* inside the VM folder */
        else if (dsnap_trusted(p)) out = p;                              /* a disk the user named */
        else { free(p); refused = 1; }
    }
    if (!out)
        vc_fail(err, errn, refused ? "its parent locator leads outside the VM's folder, through a link, or to a name vslop does not "
                                     "open (it opens a parent only inside the VM's folder, or a disk vm.cfg names)"
                                   : "its parent image is not where its locator says (moved or deleted?)");
done:
    free(d);
    free(cand);
    return out;
}

/* ------------------------------------------------------------ opening a chain */
typedef struct { uint64_t id[VXC_MAX_DEPTH + 1][2]; int n; } VcSeen;
static int vc_seen(VcSeen *s, HostFile h)
{
    uint64_t id[2];
    if (!host_file_id(h, id)) return 0;   /* no way to tell: the depth bound still holds */
    for (int i = 0; i < s->n; i++) if (s->id[i][0] == id[0] && s->id[i][1] == id[1]) return 1;
    if (s->n <= VXC_MAX_DEPTH) { s->id[s->n][0] = id[0]; s->id[s->n][1] = id[1]; s->n++; }
    return 0;
}
/* L's parents (L a differencing image at path), opened and checked */
static int lv_chain(VxLevel *L, const char *path, VcSeen *seen, char *err, size_t errn)
{
    VxLevel *child = L;
    const char *cpath = path;
    char why[400];
    for (int depth = 1; lv_is_diff(child); depth++) {
        if (depth >= VXC_MAX_DEPTH) return vc_fail(err, errn, "%s: its chain of parent images is longer than %d", path, VXC_MAX_DEPTH);
        VxRef r;
        lv_ref(child, &r);
        uint8_t want[16], want2[16];
        int has2 = r.has2;
        memcpy(want, r.linkage, 16);
        memcpy(want2, r.linkage2, 16);
        char *pp = vc_parent_path(cpath, &r, why, sizeof why);
        if (!pp) return vc_fail(err, errn, "%s: %s", cpath, why);
        VxLevel *P = (VxLevel *)calloc(1, sizeof *P);
        if (!P) { free(pp); return vc_fail(err, errn, "out of memory"); }
        P->path = pp;
        int ro = 0, ok = 1;
        if (!host_open(&P->h, pp, 0, &ro)) {   /* the message first: it names pp */
            vc_fail(err, errn, "%s: cannot open its parent %s%s", cpath, pp, host_open_why(ro));
            free(pp);
            free(P);
            return 0;
        }
        P->own = 1;
        lv_attach_parent(child, P);   /* (released with L from here on) */
        if (vc_seen(seen, P->h)) ok = vc_fail(err, errn, "%s: its chain of parent images loops back to %s", cpath, pp);
        else if (!lv_open(P, 0, 0, why, sizeof why)) ok = vc_fail(err, errn, "%s: its parent %s: %s", cpath, pp, why[0] ? why : "not a VHD or VHDX");
        else if (P->kind != child->kind) ok = vc_fail(err, errn, "%s: its parent %s is a %s, not a %s", cpath, pp,
                                                      P->kind == VXC_VHD ? "VHD" : "VHDX", child->kind == VXC_VHD ? "VHD" : "VHDX");
        else if (lv_size(P) != lv_size(child)) ok = vc_fail(err, errn, "%s: its parent %s is of another size", cpath, pp);
        if (ok) {
            uint8_t link[16];
            lv_ident(P, NULL, link);
            if (memcmp(link, want, 16) && !(has2 && !memcmp(link, want2, 16)))
                ok = vc_fail(err, errn, "%s: its parent %s is not the image it was made on (changed since: its %s differs)",
                             cpath, pp, P->kind == VXC_VHD ? "unique id" : "DataWriteGuid");
        }
        if (P->vhdx && ok) {
            VhdxInfo in;
            vhdx_info(P->vhdx, &in);
            if (in.lss != 512) ok = vc_fail(err, errn, "%s: its parent %s has 4096-byte logical sectors", cpath, pp);
        }
        if (!ok) return 0;
        child = P;
        cpath = pp;
    }
    return 1;
}

/* ------------------------------------------------------------ the disk layer */
static int vc_frozen(const char *path) { return path && dsnap_near_frozen(path); }

/* Shared by vhd_attach(), vhdx_attach(): L on d->h opened, its parents. */
static int vc_attach(Disk *d, VxLevel *L, const char *path, char *err, size_t errn)
{
    L->h = d->h;
    L->own = 0;
    int rw = !d->ro && !vc_frozen(path);   /* a frozen snapshot image: read-only, and the start refuses it */
    if (!lv_open(L, rw, 0, err, errn)) return err[0] ? -1 : 0;
    if (!rw) d->ro = 1;
    VcSeen seen;
    seen.n = 0;
    vc_seen(&seen, d->h);
    if (lv_is_diff(L) && !lv_chain(L, path ? path : "the disk", &seen, err, errn)) { lv_release(L); return -1; }
    return 1;
}
int vhd_attach(Disk *d, const char *path, char *err, size_t errn)
{
    uint8_t id[8];
    int x = host_size(d->h) >= 8 && host_pread(d->h, 0, id, 8) && vhdx_probe(id, 8);
    host_io_error();
    if (x) return 0;   /* a VHDX: vhdx_attach()'s */
    VxLevel *L = (VxLevel *)calloc(1, sizeof *L);
    if (!L) return vc_fail(err, errn, "out of memory"), -1;
    int k = vc_attach(d, L, path, err, errn);
    if (k <= 0) { free(L); return k; }
    d->vhd = L->vhd;
    d->nsec = L->vhd->size / d->ssz;
    return 1;
}
void vhd_rebind(Disk *d) { if (d->vhd) ((VxLevel *)d->vhd->file)->h = d->h; }
void vhd_detach(Disk *d)
{
    if (!d->vhd) return;
    VxLevel *L = (VxLevel *)d->vhd->file;
    lv_release(L);
    free(L);
    d->vhd = NULL;
}
int vhd_rw(Disk *d, uint64_t off, uint8_t *buf, uint32_t n, int wr)
{
    Vhd *v = d->vhd;
    if (!wr) return vhd_read(v, off, buf, n);
    int ok = vhd_write(v, off, buf, n);
    d->fsize = v->foot_off + 512;   /* disk_reopen() knows the file by its size */
    return ok;
}

int vhdx_attach(Disk *d, const char *path, char *err, size_t errn)
{
    uint8_t id[8];
    int is = host_size(d->h) >= 8 && host_pread(d->h, 0, id, sizeof id) && vhdx_probe(id, sizeof id);
    host_io_error();
    if (!is) return 0;
    if (d->ssz != 512) return vc_fail(err, errn, "a VHDX image is a hard disk, not a CD image"), -1;
    struct VhdxDisk *x = (struct VhdxDisk *)calloc(1, sizeof *x);
    VxLevel *L = x ? (VxLevel *)calloc(1, sizeof *L) : NULL;
    if (!L) { free(x); return vc_fail(err, errn, "out of memory"), -1; }
    if (vc_attach(d, L, path, err, errn) <= 0) { free(L); free(x); return -1; }
    VhdxInfo in;
    vhdx_info(L->vhdx, &in);
    if (in.lss != 512) {
        lv_release(L);
        free(L);
        free(x);
        return vc_fail(err, errn, "this VHDX has 4096-byte logical sectors; vslop's disk controllers show 512-byte ones and "
                       "the guest would not find its partitions: run it with the HCS engine (engine = hcs)"), -1;
    }
    if (in.replayed) fprintf(stderr, "vslop: the VHDX was not closed cleanly: its log was replayed\n");
    x->lv = L;
    d->vhdx = x;
    d->nsec = in.size / 512;
    return 1;
}
int vhdx_rw(Disk *d, uint64_t off, uint8_t *buf, uint32_t n, int wr)
{
    Vhdx *v = d->vhdx->lv->vhdx;
    if (!wr) return vhdx_read(v, off, buf, n);
    int ok = vhdx_write(v, off, buf, n);
    d->fsize = vhdx_file_size(v);   /* disk_reopen() knows the file by its size */
    return ok;
}
void vhdx_rebind(Disk *d) { if (d->vhdx) d->vhdx->lv->h = d->h; }
void vhdx_detach(Disk *d)
{
    if (!d->vhdx) return;
    if (!lv_close_fmt(d->vhdx->lv)) fprintf(stderr, "vslop: a VHDX's log could not be emptied; its next open replays it\n");
    lv_release(d->vhdx->lv);
    free(d->vhdx->lv);
    free(d->vhdx);
    d->vhdx = NULL;
}
/* d's top level */
static VxLevel *vc_top(const Disk *d)
{
    return d->vhdx ? d->vhdx->lv : d->vhd ? (VxLevel *)d->vhd->file : NULL;
}

/* ------------------------------------------------------------ snapshots */
int vxc_kind_file(HostFile f)
{
    VxLevel L;
    memset(&L, 0, sizeof L);
    L.h = f;
    uint8_t id[8];
    uint64_t size = host_size(f);
    int k = 0;
    if (size >= 8 && host_pread(f, 0, id, 8) && vhdx_probe(id, 8)) k = VXC_VHDX;
    else {
        VhdIo io = { &L, lv_rd, NULL, NULL, size, NULL };
        if (vhd_kind(&io) == 1) k = VXC_VHD;
    }
    host_io_error();
    return k;
}
/* L on f (not its own), read-only, no parents */
static int vc_single(VxLevel *L, HostFile f, int rw, int keep, char *err, size_t errn)
{
    memset(L, 0, sizeof *L);
    L->h = f;
    if (!lv_open(L, rw, keep, err, errn)) return err[0] ? 0 : vc_fail(err, errn, "not a VHD or VHDX image");
    return 1;
}
int vxc_ids(HostFile f, uint8_t uuid[16], uint8_t link[16], uint64_t *size, char *err, size_t errn)
{
    VxLevel L;
    if (!vc_single(&L, f, 0, 0, err, errn)) return 0;
    lv_ident(&L, uuid, link);
    if (size) *size = lv_size(&L);
    lv_close_fmt(&L);
    return 1;
}
int vxc_is_diff(HostFile f, const uint8_t uuid[16])
{
    VxLevel L;
    char err[300];
    if (!vc_single(&L, f, 0, 0, err, sizeof err)) return 0;
    uint8_t u[16];
    lv_ident(&L, u, NULL);
    int ok = lv_is_diff(&L) && !memcmp(u, uuid, 16);
    lv_close_fmt(&L);
    return ok;
}
/* the parent's path relative to the folder of child, with backslashes (as
 * Windows writes it); "" when there is none (another drive) */
static void vc_relpath(const char *child, const char *parent, char *out, size_t n)
{
    out[0] = 0;
    VcPath *a = (VcPath *)malloc(sizeof *a), *b = (VcPath *)malloc(sizeof *b);
    char *dir = NULL;
    static char ca[4096], cb[4096];
    if (!a || !b || !vc_split(child, a) || !a->n) goto done;
    a->n--;
    dir = vc_join(a, a->n);
    /* real paths where the platform tells them: both then absolute */
    const char *pa = dir, *pb = parent;
    if (dir && dsnap_host && dsnap_host->canon && dsnap_host->canon(dir, ca, sizeof ca) && dsnap_host->canon(parent, cb, sizeof cb))
        pa = ca, pb = cb;
    if (!pa || !vc_split(pa, a) || !vc_split(pb, b) || !b->n || !vc_ci_eq(a->pre, b->pre)) goto done;
    int c = 0;
    while (c < a->n && c < b->n - 1 && (dsnap_same_path(a->c[c], b->c[c]))) c++;
    size_t k = 0;
    for (int i = c; i < a->n && k + 4 < n; i++) k += (size_t)snprintf(out + k, n - k, "..\\");
    for (int i = c; i < b->n && k < n; i++) k += (size_t)snprintf(out + k, n - k, "%s%s", b->c[i], i + 1 < b->n ? "\\" : "");
    if (k >= n) out[0] = 0;
done:
    free(dir);
    free(a);
    free(b);
}
/* the parent's absolute path when it is a Windows one ("C:\...", "\\host\..."), else "" */
static void vc_winabs(const char *parent, char *out, size_t n)
{
    out[0] = 0;
    static char c[4096];
    const char *p = parent;
    if (dsnap_host && dsnap_host->canon && dsnap_host->canon(parent, c, sizeof c)) p = c;
    if (!strncmp(p, "\\\\?\\", 4) && p[5] == ':') p += 4;   /* GetFinalPathNameByHandle()'s "\\?\C:\..." */
    int drive = ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) && p[1] == ':' && vc_sep(p[2]);
    int unc = vc_sep(p[0]) && vc_sep(p[1]) && p[2] != '?';
    if (!drive && !unc) return;
    if (strlen(p) >= n) return;
    for (size_t i = 0; p[i]; i++) out[i] = p[i] == '/' ? '\\' : p[i], out[i + 1] = 0;
}
int vxc_create_diff(const char *path, HostFile parent, const char *parent_path, const uint8_t uuid[16], char *err, size_t errn)
{
    VxLevel P;
    if (!vc_single(&P, parent, 0, 0, err, errn)) return 0;
    uint8_t link[16];
    lv_ident(&P, NULL, link);
    uint64_t size = lv_size(&P);
    uint32_t ts = lv_stamp(&P);
    int kind = P.kind, lss = 512;
    if (P.vhdx) {
        VhdxInfo in;
        vhdx_info(P.vhdx, &in);
        lss = (int)in.lss;
    }
    lv_close_fmt(&P);
    if (lss != 512)   /* a child has its parent's sector size, and vslop's are 512 bytes */
        return vc_fail(err, errn, "%s has 4096-byte logical sectors: vslop makes differencing images of 512-byte ones only", parent_path);
    static char rel[UTF16_PATH_MAX], abs[UTF16_PATH_MAX];
    vc_relpath(path, parent_path, rel, sizeof rel);
    vc_winabs(parent_path, abs, sizeof abs);
    if (!rel[0] && !abs[0]) return vc_fail(err, errn, "%s: no path from it to its parent %s that a VHD or VHDX can hold", path, parent_path);
    if (host_path_exists(path)) return vc_fail(err, errn, "%s exists already", path);
    uint8_t *b = NULL;
    size_t n = 0;
    int ok;
    if (kind == VXC_VHDX) ok = vhdx_build_diff(size, 0, link, rel, abs, uuid, lv_rnd, &b, &n, err, errn);
    else {
        time_t now = time(NULL);
        uint32_t stamp = now > 946684800 ? (uint32_t)(now - 946684800) : 0;   /* seconds since 2000-01-01 */
        ok = vhd_build_diff(size, 0, link, ts, rel, abs, uuid, stamp, &b, &n, err, errn);
    }
    if (ok && !host_save_file(path, b, n))
        ok = vc_fail(err, errn, "cannot write %s%s", path, host_io_error() == HOST_IO_FULL ? " (the drive is full)" : "");
    free(b);
    return ok;
}
int vxc_relink(HostFile child, const char *child_path, HostFile parent, const char *parent_path, int check, int *changed,
               char *err, size_t errn)
{
    *changed = 0;
    VxLevel P, C;
    if (!vc_single(&P, parent, 0, 0, err, errn)) return 0;
    uint8_t link[16];
    lv_ident(&P, NULL, link);
    uint32_t ts = lv_stamp(&P);
    lv_close_fmt(&P);
    if (!vc_single(&C, child, !check, 1, err, errn)) return 0;
    static char rel[UTF16_PATH_MAX], abs[UTF16_PATH_MAX];
    vc_relpath(child_path, parent_path, rel, sizeof rel);
    vc_winabs(parent_path, abs, sizeof abs);
    VxRef r;
    lv_ref(&C, &r);
    int ok = 1;
    if (!lv_is_diff(&C)) ok = vc_fail(err, errn, "it is not a differencing image");
    else if (memcmp(r.linkage, link, 16) || strcmp(r.rel, rel) || strcmp(r.abs, abs)) {
        if (!rel[0] && !abs[0]) ok = vc_fail(err, errn, "no path from it to %s that a VHD or VHDX can hold", parent_path);
        else if (check) ok = 1;
        else if (C.vhd) ok = vhd_relink(C.vhd, link, ts, rel, abs, err, errn);
        else if (!(ok = vhdx_relink(C.vhdx, link, rel, abs))) vc_fail(err, errn, "%s", vhdx_error(C.vhdx));
        *changed = ok;
    }
    if (!lv_close_fmt(&C) && ok) ok = vc_fail(err, errn, "cannot finish writing it");
    if (ok && *changed && !check && !host_flush(child)) ok = vc_fail(err, errn, "cannot write it to the drive");
    return ok;
}
static uint64_t lv_block(const VxLevel *L)
{
    if (L->vhd) return L->vhd->dyn ? (uint64_t)L->vhd->bsize + L->vhd->bmp : 0;
    VhdxInfo in;
    vhdx_info(L->vhdx, &in);
    return in.block;
}
int vxc_merge_need(HostFile child, HostFile parent, uint64_t *bytes, char *err, size_t errn)
{
    *bytes = 0;
    VxLevel C, P;
    if (!vc_single(&C, child, 0, 0, err, errn)) return 0;
    if (!vc_single(&P, parent, 0, 0, err, errn)) { lv_close_fmt(&C); return 0; }
    uint64_t size = lv_size(&C), pb = lv_block(&P), last = UINT64_MAX, len;
    uint64_t span = P.vhd ? P.vhd->bsize : pb;
    for (uint64_t off = 0; pb && span && off < size; off += len) {
        int own = C.vhd ? vhd_extent(C.vhd, off, &len) : vhdx_extent(C.vhdx, off, &len);
        if (!len) break;
        if (!own) continue;
        for (uint64_t b = off / span; b <= (off + len - 1) / span; b++)
            if (b != last) { *bytes += pb; last = b; }
    }
    lv_close_fmt(&C);
    lv_close_fmt(&P);
    return 1;
}
int vxc_written(HostFile f)
{
    VxLevel L;
    char err[300];
    if (!vc_single(&L, f, 0, 0, err, sizeof err)) return -1;
    uint64_t size = lv_size(&L), len;
    int w = 0;
    for (uint64_t off = 0; off < size && !w; off += len) {
        w = L.vhd ? vhd_extent(L.vhd, off, &len) : vhdx_extent(L.vhdx, off, &len);
        if (!len) break;
    }
    lv_close_fmt(&L);
    return w;
}
int vxc_merge(HostFile child, HostFile parent, const char *parent_path, char *err, size_t errn)
{
    VxLevel P, C;
    memset(&P, 0, sizeof P);
    P.h = parent;
    if (!lv_open(&P, 1, 1, err, errn)) return err[0] ? 0 : vc_fail(err, errn, "%s is not a VHD or VHDX image", parent_path);
    VcSeen seen;
    seen.n = 0;
    vc_seen(&seen, parent);
    vc_seen(&seen, child);
    if (lv_is_diff(&P) && !lv_chain(&P, parent_path, &seen, err, errn)) { lv_release(&P); return 0; }
    if (!vc_single(&C, child, 0, 0, err, errn)) { lv_release(&P); return 0; }
    VxRef r;
    lv_ref(&C, &r);
    uint8_t link[16];
    lv_ident(&P, NULL, link);
    int ok = 1;
    if (!lv_is_diff(&C) || C.kind != P.kind || lv_size(&C) != lv_size(&P))
        ok = vc_fail(err, errn, "the image is not a differencing image of %s's format and size", parent_path);
    else if (memcmp(r.linkage, link, 16) && !(r.has2 && !memcmp(r.linkage2, link, 16)))
        ok = vc_fail(err, errn, "the image does not build on %s as it is now", parent_path);
    uint8_t *buf = ok ? (uint8_t *)malloc(VHDX_MB) : NULL;
    if (ok && !buf) ok = vc_fail(err, errn, "out of memory");
    if (ok) lv_attach_parent(&C, &P);
    uint64_t size = lv_size(&P), len = 0;
    for (uint64_t off = 0; ok && off < size; off += len) {
        int own = C.vhd ? vhd_extent(C.vhd, off, &len) : vhdx_extent(C.vhdx, off, &len);
        if (!len) break;
        for (uint64_t a = off; own && ok && a < off + len; a += VHDX_MB) {
            uint32_t m = (uint32_t)(off + len - a < VHDX_MB ? off + len - a : VHDX_MB);
            if (!lv_read(&C, a, buf, m)) ok = vc_fail(err, errn, "cannot read the image being merged");
            else if (!lv_write(&P, a, buf, m))
                ok = vc_fail(err, errn, "cannot write %s%s", parent_path, host_io_error() == HOST_IO_FULL ? " (the drive is full)" : "");
        }
    }
    free(buf);
    C.parent = NULL;   /* P is released below, once */
    lv_close_fmt(&C);
    if (!lv_close_fmt(&P) && ok) ok = vc_fail(err, errn, "cannot finish writing %s", parent_path);
    lv_release(&P);
    if (ok && !host_flush(parent)) ok = vc_fail(err, errn, "cannot write %s to the drive", parent_path);
    return ok;
}

/* ------------------------------------------------------------ live */
int vxc_disk_uuid(const Disk *d, uint8_t uuid[16])
{
    VxLevel *L = vc_top(d);
    if (!L) return 0;
    lv_ident(L, uuid, NULL);
    return 1;
}
int vxc_disk_handle(const Disk *d, const uint8_t uuid[16], HostFile *h)
{
    for (VxLevel *L = vc_top(d); L; L = L->parent) {
        uint8_t u[16];
        lv_ident(L, u, NULL);
        if (!memcmp(u, uuid, 16)) { *h = L->h; return 1; }
    }
    return 0;
}
/* d runs on the new top N (its handle h, path), the chain below it as N has it */
static int vc_install(Disk *d, VxLevel *N, HostFile h, const char *path)
{
    char *p = vc_dup(path);
    struct VhdxDisk *x = N->vhdx ? (d->vhdx ? d->vhdx : (struct VhdxDisk *)calloc(1, sizeof *x)) : NULL;
    if (!p || (N->vhdx && !x)) { free(p); return 0; }
    N->own = 0;
    if (N->vhdx) {
        x->lv = N;
        d->vhdx = x;
        d->vhd = NULL;
    } else {
        free(d->vhdx);
        d->vhdx = NULL;
        d->vhd = N->vhd;
    }
    d->h = h;
    free(d->path);
    d->path = p;
    disk_note_ids(d);
    return 1;
}
int vxc_push(Disk *d, const char *path, char *err, size_t errn)
{
    VxLevel *T = vc_top(d);
    if (!T || d->ro) return vc_fail(err, errn, "the disk is not a VHD or VHDX written to its file");
    HostFile h;
    int ro = 0;
    if (!host_open(&h, path, 1, &ro)) return vc_fail(err, errn, "cannot open %s%s", path, host_open_why(ro));
    if (ro) { host_close(h); return vc_fail(err, errn, "%s cannot be written", path); }
    VxLevel *N = (VxLevel *)calloc(1, sizeof *N);
    if (!N) { host_close(h); return vc_fail(err, errn, "out of memory"); }
    N->h = h;
    uint8_t link[16];
    lv_ident(T, NULL, link);
    VxRef r;
    int ok = lv_open(N, 1, 0, err, errn) || (err[0] ? 0 : vc_fail(err, errn, "%s is not a VHD or VHDX", path));
    if (ok) lv_ref(N, &r);
    if (ok && (!lv_is_diff(N) || N->kind != T->kind || lv_size(N) != lv_size(T) || memcmp(r.linkage, link, 16)))
        ok = vc_fail(err, errn, "%s does not build on the disk's current image", path);
    if (!ok) { lv_close_fmt(N); free(N); host_close(h); return 0; }
    /* the old top becomes a read-only parent; its handle the chain's */
    if (T->vhdx) {
        char why[300];
        vhdx_close(T->vhdx);   /* (a failed header update leaves a log the next open replays: still consistent) */
        T->vhdx = NULL;
        if (!lv_open(T, 0, 0, why, sizeof why)) {   /* cannot read it back read-only: run on as before */
            lv_open(T, 1, 0, why, sizeof why);
            if (T->vhdx && T->parent) vhdx_set_parent(T->vhdx, lv_read, T->parent);
            lv_close_fmt(N); free(N); host_close(h);
            return vc_fail(err, errn, "the disk's image cannot be reopened read-only: %s", why);
        }
        if (T->parent) vhdx_set_parent(T->vhdx, lv_read, T->parent);
    } else {
        T->vhd->ro = 1;
    }
    T->own = 1;
    free(T->path);
    T->path = d->path ? vc_dup(d->path) : NULL;
    lv_attach_parent(N, T);
    if (!vc_install(d, N, h, path)) return vc_fail(err, errn, "out of memory");
    return 1;
}
int vxc_switch(Disk *d, const char *path, char *err, size_t errn)
{
    VxLevel *T = vc_top(d);
    if (!T) return vc_fail(err, errn, "the disk is not a VHD or VHDX");
    HostFile h;
    int ro = 0;
    if (!host_open(&h, path, 1, &ro)) return vc_fail(err, errn, "cannot open %s%s", path, host_open_why(ro));
    if (ro) { host_close(h); return vc_fail(err, errn, "%s cannot be written", path); }
    VxLevel *N = (VxLevel *)calloc(1, sizeof *N);
    if (!N) { host_close(h); return vc_fail(err, errn, "out of memory"); }
    N->h = h;
    VcSeen seen;
    seen.n = 0;
    vc_seen(&seen, h);
    int ok = lv_open(N, 1, 0, err, errn) || (err[0] ? 0 : vc_fail(err, errn, "%s is not a VHD or VHDX", path));
    if (ok && (N->kind != T->kind || lv_size(N) != lv_size(T))) ok = vc_fail(err, errn, "%s is not of the disk's format and size", path);
    if (ok && lv_is_diff(N)) ok = lv_chain(N, path, &seen, err, errn);
    if (!ok) { lv_release(N); free(N); host_close(h); return 0; }
    HostFile old = d->h;
    if (d->vhdx) vhdx_detach(d);
    else vhd_detach(d);
    host_close(old);
    if (!vc_install(d, N, h, path)) return vc_fail(err, errn, "out of memory");
    return 1;
}

/* ------------------------------------------------------------ growing */
static int lv_grow(VxLevel *L, uint64_t bytes, char *err, size_t errn)
{
    host_io_error();   /* forget older failures */
    int ok = L->vhd ? vhd_grow(L->vhd, bytes, err, errn) : vhdx_grow(L->vhdx, bytes) || vc_fail(err, errn, "%s", vhdx_error(L->vhdx));
    if (!ok && host_io_error() == HOST_IO_FULL) return vc_fail(err, errn, "the drive holding it is full; the disk is whole, at its old size");
    return ok;
}
int vxc_grow_file(HostFile f, uint64_t bytes, uint64_t *was, char *err, size_t errn)
{
    VxLevel L;
    if (!vc_single(&L, f, 1, 0, err, errn)) return 0;
    uint64_t now = lv_size(&L);
    if (was) *was = now;
    int ok = bytes < now ? vc_fail(err, errn, "it is %llu MB; vslop makes disks larger, never smaller", (unsigned long long)(now >> 20))
                         : lv_grow(&L, bytes, err, errn);
    if (!lv_close_fmt(&L) && ok) ok = vc_fail(err, errn, "cannot finish writing it");
    return ok;
}
int vxc_grow(Disk *d, uint64_t bytes, char *err, size_t errn)
{
    VxLevel *L = vc_top(d);
    if (!L) return vc_fail(err, errn, "the disk is not a VHD or VHDX");
    if (lv_is_diff(L) || L->parent) return vc_fail(err, errn, "the disk is a snapshot's differencing image; its size is its parent's");
    VhdxInfo in;
    memset(&in, 0, sizeof in);
    if (L->vhdx) vhdx_info(L->vhdx, &in);
    if (in.fixed || (L->vhd && !L->vhd->dyn))
        return vc_fail(err, errn, "it is a fixed-size %s: power the VM off and use vslop -resize", L->vhd ? "VHD" : "VHDX");
    int ok = lv_grow(L, bytes, err, errn);
    d->fsize = L->vhd ? L->vhd->foot_off + 512 : vhdx_file_size(L->vhdx);   /* disk_reopen() knows the file by its size */
    return ok;
}
int vxc_child_of(HostFile f, const uint8_t link[16])
{
    VxLevel L;
    char err[300];
    if (!vc_single(&L, f, 0, 0, err, sizeof err)) return 0;
    VxRef r;
    lv_ref(&L, &r);
    int is = lv_is_diff(&L) && (!memcmp(r.linkage, link, 16) || (r.has2 && !memcmp(r.linkage2, link, 16)));
    lv_close_fmt(&L);
    return is;
}

/* ------------------------------------------------------------ the HCS engine */
int vxc_chain_paths(const char *top, char **paths, int max, char *err, size_t errn)
{
    HostFile h;
    int ro = 0;
    if (max < 1) return vc_fail(err, errn, "no room"), -1;
    if (!host_open(&h, top, 0, &ro)) return vc_fail(err, errn, "cannot open %s%s", top, host_open_why(ro)), -1;
    VxLevel L;
    memset(&L, 0, sizeof L);
    L.h = h;
    VcSeen seen;
    seen.n = 0;
    vc_seen(&seen, h);
    int n = -1;
    if (!lv_open(&L, 0, 0, err, errn)) { if (!err[0]) vc_fail(err, errn, "%s is not a VHD or VHDX", top); }
    else if (!lv_is_diff(&L) || lv_chain(&L, top, &seen, err, errn)) {
        n = 0;
        paths[n++] = vc_dup(top);
        for (VxLevel *p = L.parent; p && n < max; p = p->parent) paths[n++] = vc_dup(p->path);
        for (int i = 0; i < n; i++) if (!paths[i]) n = vc_fail(err, errn, "out of memory") - 1;
    }
    lv_release(&L);
    host_close(h);
    return n;
}
