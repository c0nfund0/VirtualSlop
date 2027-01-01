/* SPDX-License-Identifier: GPL-3.0-or-later */
/* disk_snap.c - snapshots.cfg: parse, check, write; the lookups disk_vdi.c
 * makes; -config's current state. See disk_snap.h. */
#include "disk/disk_snap.h"
#include "core/vslop_config.h"

const DsnapHost *dsnap_host;

static char *ds_strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* ------------------------------------------------------------ UUIDs */
/* As VirtualBox shows a UUID stored in a VDI header (RTUUID on x86: the
 * first three fields little-endian), so names match VirtualBox's own. */
static const uint8_t ds_uuid_order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
void dsnap_uuid_text(const uint8_t u[16], char out[40])
{
    char *p = out;
    *p++ = '{';
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) *p++ = '-';
        snprintf(p, 3, "%02x", u[ds_uuid_order[i]]);
        p += 2;
    }
    *p++ = '}';
    *p = 0;
}
static int ds_hex(char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1; }
int dsnap_uuid_parse(const char *s, uint8_t u[16])
{
    if (*s++ != '{') return 0;
    for (int i = 0; i < 16; i++) {
        if ((i == 4 || i == 6 || i == 8 || i == 10) && *s++ != '-') return 0;
        int a = ds_hex(s[0]), b = a < 0 ? -1 : ds_hex(s[1]);
        if (b < 0) return 0;
        u[ds_uuid_order[i]] = (uint8_t)(a << 4 | b);
        s += 2;
    }
    return s[0] == '}' && !s[1];
}

/* ------------------------------------------------------------ SHA-256 */
/* The raw bases' content identity (format 2): a whole-file hash, so a
 * byte-identical copy of a VM folder (new file times) passes and any
 * changed byte is refused. Self-contained (FIPS 180-4), no dependency. */
static const uint32_t ds_sha_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};
static uint32_t ds_ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static void ds_sha_block(DsSha256 *c, const uint8_t *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ds_ror(w[i - 15], 7) ^ ds_ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ds_ror(w[i - 2], 17) ^ ds_ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->st[0], b = c->st[1], cc = c->st[2], d = c->st[3], e = c->st[4], f = c->st[5], g = c->st[6], h = c->st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = ds_ror(e, 6) ^ ds_ror(e, 11) ^ ds_ror(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + s1 + ch + ds_sha_k[i] + w[i];
        uint32_t s0 = ds_ror(a, 2) ^ ds_ror(a, 13) ^ ds_ror(a, 22);
        uint32_t mj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = s0 + mj;
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->st[0] += a; c->st[1] += b; c->st[2] += cc; c->st[3] += d;
    c->st[4] += e; c->st[5] += f; c->st[6] += g; c->st[7] += h;
}
void dsnap_sha256_init(DsSha256 *c)
{
    static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(c->st, iv, sizeof iv);
    c->len = 0; c->n = 0;
}
void dsnap_sha256_update(DsSha256 *c, const void *p, size_t n)
{
    const uint8_t *q = (const uint8_t *)p;
    c->len += n;
    if (c->n) {
        size_t k = 64 - c->n < n ? 64 - c->n : n;
        memcpy(c->buf + c->n, q, k);
        c->n += k; q += k; n -= k;
        if (c->n == 64) { ds_sha_block(c, c->buf); c->n = 0; }
    }
    while (n >= 64) { ds_sha_block(c, q); q += 64; n -= 64; }
    if (n) { memcpy(c->buf, q, n); c->n = n; }
}
void dsnap_sha256_final(DsSha256 *c, uint8_t out[DSNAP_HASH_LEN])
{
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80;
    dsnap_sha256_update(c, &pad, 1);
    uint8_t z = 0;
    while (c->n != 56) dsnap_sha256_update(c, &z, 1);
    uint8_t lb[8];
    for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - i * 8));
    dsnap_sha256_update(c, lb, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(c->st[i] >> 24); out[i * 4 + 1] = (uint8_t)(c->st[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->st[i] >> 8); out[i * 4 + 3] = (uint8_t)c->st[i];
    }
}
/* The whole file, streamed through the host's pread: any short read is a
 * failure (0), never a hash of a prefix. */
int dsnap_hash_file(HostFile h, uint64_t size, uint8_t out[DSNAP_HASH_LEN])
{
    static uint8_t buf[1u << 20];
    DsSha256 c;
    dsnap_sha256_init(&c);
    for (uint64_t off = 0; off < size; ) {
        uint32_t n = size - off > sizeof buf ? (uint32_t)sizeof buf : (uint32_t)(size - off);
        if (!host_pread(h, off, buf, n)) return 0;
        dsnap_sha256_update(&c, buf, n);
        off += n;
    }
    dsnap_sha256_final(&c, out);
    return 1;
}
void dsnap_hash_text(const uint8_t in[DSNAP_HASH_LEN], char out[65])
{
    for (int i = 0; i < DSNAP_HASH_LEN; i++) snprintf(out + i * 2, 3, "%02x", in[i]);
}
int dsnap_hash_parse(const char *s, uint8_t out[DSNAP_HASH_LEN])
{
    if (strlen(s) != DSNAP_HASH_LEN * 2) return 0;
    for (int i = 0; i < DSNAP_HASH_LEN * 2; i++) {
        int v = ds_hex(s[i]);
        if (v < 0 || (s[i] >= 'A' && s[i] <= 'F')) return 0;   /* lowercase only, as written */
        if (i % 2 == 0) out[i / 2] = (uint8_t)(v << 4);
        else out[i / 2] |= (uint8_t)v;
    }
    return 1;
}

/* ------------------------------------------------------------ paths */
static int ds_sep(char c) { return c == '/' || (cfg_win_paths && c == '\\'); }
char *dsnap_resolve(const char *folder, const char *path)
{
    size_t a = folder ? strlen(folder) : 0, b = strlen(path);
    if (!a || cfg_is_abs(path)) return ds_strdup(path);
    char *p = (char *)malloc(a + b + 2);
    if (!p) return NULL;
    memcpy(p, folder, a);
    if (!ds_sep(folder[a - 1])) p[a++] = '/';
    memcpy(p + a, path, b + 1);
    return p;
}
/* "a\\b/./c//d" -> "a/b/c/d", lower case on Windows; out has cap bytes */
static void ds_norm(const char *in, char *out, size_t cap)
{
    size_t k = 0;
    const char *s = in;
    while (s[0] == '.' && ds_sep(s[1])) s += 2;   /* "./x" */
    for (; *s && k + 1 < cap; s++) {
        char c = ds_sep(*s) ? '/' : *s;
        if (c == '/') {
            while (ds_sep(s[1]) || (s[1] == '.' && (ds_sep(s[2]) || !s[2]))) s += ds_sep(s[1]) ? 1 : 2 - !s[2];
            if (k && out[k - 1] == '/') continue;
        }
        if (cfg_win_paths && c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        out[k++] = c;
    }
    while (k > 1 && out[k - 1] == '/') k--;
    out[k] = 0;
}
int dsnap_same_path(const char *a, const char *b)
{
    char x[4096], y[4096];
    ds_norm(a, x, sizeof x);
    ds_norm(b, y, sizeof y);
    return !strcmp(x, y);
}

/* ------------------------------------------------------------ confinement (AUD-02, AUD-03) */
static int ds_prefix_ci(const char *s, const char *pre, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        char a = s[i], b = pre[i];
        if (cfg_win_paths) {
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a == '\\') a = '/';
            if (b == '\\') b = '/';
        }
        if (a != b) return 0;
    }
    return 1;
}
/* The real path of full (cut up here), or of the nearest folder above it
 * that is there: a file not made yet is where its folder is. */
static int ds_canon_near(char *full, char *out, size_t n)
{
    for (size_t k = strlen(full); ; ) {
        if (dsnap_host->canon(full, out, n)) return 1;
        while (k && !ds_sep(full[k - 1])) k--;
        while (k > 1 && ds_sep(full[k - 1])) k--;
        if (!k || (k == 1 && !full[1])) return 0;
        full[k] = 0;
    }
}
int dsnap_path_inside(const char *folder, const char *path)
{
    if (!path[0]) return 0;
    /* where the platform can tell, the real paths decide (links followed;
     * an absolute path into the folder is fine) */
    if (dsnap_host && dsnap_host->canon) {
        char *full = dsnap_resolve(folder, path);
        if (!full) return 0;
        static char rf[4096], rp[4096];
        int have = dsnap_host->canon(folder && folder[0] ? folder : ".", rf, sizeof rf);
        int there = have && dsnap_host->canon(full, rp, sizeof rp), near = have && !there && ds_canon_near(full, rp, sizeof rp);
        free(full);
        if (there || near) {
            size_t n = strlen(rf);
            while (n > 1 && (rf[n - 1] == '/' || rf[n - 1] == '\\')) n--;   /* "/a/" -> "/a"; "/" stays */
            int root = rf[n - 1] == '/' || rf[n - 1] == '\\';
            int in = ds_prefix_ci(rp, rf, n) && (root || rp[n] == '/' || rp[n] == '\\' || (near && !rp[n]));
            if (there || !in) return in;   /* not there yet, its folder inside: the text decides as well */
        }
    }
    /* else (no such file yet, or no way to tell) the text: relative, no
     * drive or stream (':'), no ".." part; both kinds of separator count on
     * every platform (stricter than POSIX needs) */
    if (path[0] == '/' || path[0] == '\\' || strchr(path, ':')) return 0;
    for (const char *s = path; *s; ) {
        size_t n = strcspn(s, "/\\");
        if (n == 2 && s[0] == '.' && s[1] == '.') return 0;
        s += n;
        if (*s) s++;
    }
    return 1;
}
static char *ds_trusted[32];
static int ds_ntrusted;
void dsnap_trust_disk(const char *path)
{
    for (int i = 0; i < ds_ntrusted; i++) if (dsnap_same_path(ds_trusted[i], path)) return;
    if (ds_ntrusted < (int)(sizeof ds_trusted / sizeof ds_trusted[0]) && (ds_trusted[ds_ntrusted] = ds_strdup(path))) ds_ntrusted++;
}
int dsnap_trusted(const char *path)
{
    for (int i = 0; i < ds_ntrusted; i++) if (dsnap_same_path(ds_trusted[i], path)) return 1;
    /* the same file named another way (relative, absolute): the real paths */
    static char a[4096], b[4096];
    if (!dsnap_host || !dsnap_host->canon || !dsnap_host->canon(path, a, sizeof a)) return 0;
    for (int i = 0; i < ds_ntrusted; i++)
        if (dsnap_host->canon(ds_trusted[i], b, sizeof b) && dsnap_same_path(a, b)) return 1;
    return 0;
}
int dsnap_image_allowed(const char *folder, const DsImage *im)
{
    if (dsnap_path_inside(folder, im->path)) return 1;
    if (im->parent) return 0;   /* snapshot images are always inside (dsnap_own_name()) */
    char *p = dsnap_resolve(folder, im->path);
    int ok = 0;
    for (int i = 0; p && i < ds_ntrusted && !ok; i++) ok = dsnap_same_path(ds_trusted[i], p);
    free(p);
    return ok;
}
int dsnap_own_kind(const DsImage *im)
{
    static const char *const ext[3] = { "vdi", "vhd", "vhdx" };
    char u[40], own[64];
    dsnap_uuid_text(im->uuid, u);
    for (int k = 0; k < 3 && !im->raw; k++) {
        snprintf(own, sizeof own, "%s/%s.%s", DSNAP_DIR, u, ext[k]);
        if (dsnap_same_path(own, im->path)) return k + 1;
    }
    return 0;
}
int dsnap_own_name(const DsImage *im) { return dsnap_own_kind(im) != 0; }

int dsnap_state_ok(const char *folder, const char *rel)
{
    static const char pre[] = DSNAP_DIR "/{", suf[] = "}.state";
    size_t np = sizeof pre - 1, ns = sizeof suf - 1;
    if (strlen(rel) != np + 36 + ns || memcmp(rel, pre, np) || memcmp(rel + np + 36, suf, ns)) return 0;
    for (size_t i = 0; i < 36; i++) {
        char c = rel[np + i];
        int dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? c != '-' : !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
    }
    return dsnap_path_inside(folder, rel);
}

/* the folder a path is in, without the separator ("" for a bare name) */
static char *ds_dirname(const char *path)
{
    size_t n = strlen(path);
    while (n && !ds_sep(path[n - 1])) n--;
    if (n > 1) n--;                           /* "a/b" -> "a"; "/b" -> "/" */
    if (n == 2 && path[1] == ':' && ds_sep(path[2])) n = 3;   /* "C:\b" -> "C:\" */
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, path, n);
    p[n] = 0;
    return p;
}

/* ------------------------------------------------------------ the tree */
DsImage *dsnap_image(const DsTree *t, int id)
{
    for (int i = 0; i < t->nimg; i++) if (t->img[i].id == id) return &t->img[i];
    return NULL;
}
DsSnap *dsnap_snap(const DsTree *t, int id)
{
    for (int i = 0; i < t->nsnap; i++) if (t->snap[i].id == id) return &t->snap[i];
    return NULL;
}
DsSnap *dsnap_find(const DsTree *t, const char *name)
{
    for (int i = 0; i < t->nsnap; i++) if (!strcmp(t->snap[i].name, name)) return &t->snap[i];
    if (name[0] == '#') {
        char *e;
        long id = strtol(name + 1, &e, 10);
        if (!*e && e != name + 1 && id > 0 && id < 1000000) return dsnap_snap(t, (int)id);
    }
    return NULL;
}
void dsnap_free(DsTree *t)
{
    for (int i = 0; i < t->ndisk; i++) free(t->disk[i]);
    for (int i = 0; i < t->naside; i++) free(t->aside[i]);
    for (int i = 0; i < t->nimg; i++) free(t->img[i].path);
    for (int i = 0; i < t->nsnap; i++) { free(t->snap[i].name); free(t->snap[i].time); free(t->snap[i].note); free(t->snap[i].state); }
    free(t->img); free(t->snap); free(t->pending);
    memset(t, 0, sizeof *t);
}

typedef struct { DsTree *t; DsSnap *cur; int format, naside_top, aimg_seen; } DsParse;

/* "N" in 1..999999; 0 when allow0 */
static int ds_id(const char **p, int allow0)
{
    const char *s = *p;
    long v = 0;
    if (*s < '0' || *s > '9') return -1;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (*s - '0'); if (v > 999999) return -1; s++; }
    if (!v && !allow0) return -1;
    *p = s;
    return (int)v;
}
static int ds_u64(const char **p, uint64_t *out)
{
    const char *s = *p;
    uint64_t v = 0;
    if (*s < '0' || *s > '9') return 0;
    while (*s >= '0' && *s <= '9') { if (v > (UINT64_MAX - 9) / 10) return 0; v = v * 10 + (uint64_t)(*s - '0'); s++; }
    *p = s; *out = v;
    return 1;
}
/* "ID,ID,..." with exactly want entries (want 0: any count up to the max) */
static int ds_idlist(const char *v, int *out, int max, int *count)
{
    int n = 0;
    for (;;) {
        if (n >= max) return 0;
        int id = ds_id(&v, 0);
        if (id < 0) return 0;
        out[n++] = id;
        if (!*v) break;
        if (*v++ != ',') return 0;
    }
    *count = n;
    return 1;
}
/* the same with 0 allowed ("none"): a snapshot's images of the disks set aside */
static int ds_idlist0(const char *v, int *out, int max, int *count)
{
    int n = 0;
    for (;;) {
        if (n >= max) return 0;
        int id = ds_id(&v, 1);
        if (id < 0) return 0;
        out[n++] = id;
        if (!*v) break;
        if (*v++ != ',') return 0;
    }
    *count = n;
    return 1;
}
static int ds_append(char **dst, const char *line, size_t max)
{
    const char *l = strcmp(line, " ") ? line : "";   /* a blank line is written as " " */
    size_t a = *dst ? strlen(*dst) : 0, b = strlen(l);
    if (a + b + 2 > max) return 0;
    char *p = (char *)realloc(*dst, a + b + 2);
    if (!p) return 0;
    if (*dst) p[a++] = '\n';
    memcpy(p + a, l, b + 1);
    *dst = p;
    return 1;
}

static int ds_item(void *ctx, int line, const char *key, const char *val, char *err, size_t errn)
{
    DsParse *ps = (DsParse *)ctx;
    DsTree *t = ps->t;
    DsSnap *s = ps->cur;
    if (!val) { snprintf(err, errn, "line %d: '%s' needs a value", line, key); return 0; }
#define BAD(...) do { char m_[300]; snprintf(m_, sizeof m_, __VA_ARGS__); snprintf(err, errn, "line %d: %s", line, m_); return 0; } while (0)
    if (!strcmp(key, "format")) {
        const char *p = val;
        int f = ds_id(&p, 0);
        if (f < 0 || *p) BAD("format: a number");
        if (f > DSNAP_FORMAT) BAD("snapshots.cfg is in format %d, written by a newer vslop; this one reads format %d", f, DSNAP_FORMAT);
        ps->format = f;
    } else if (!ps->format) {
        BAD("the file must start with 'format = %d'", DSNAP_FORMAT);
    } else if (!strcmp(key, "disk")) {
        if (s) BAD("'disk' after the first snapshot");
        if (t->ndisk >= DSNAP_MAX_DISKS) BAD("more than %d disks", DSNAP_MAX_DISKS);
        if (!(t->disk[t->ndisk++] = ds_strdup(val))) BAD("out of memory");
    } else if (!strcmp(key, "aside")) {   /* 0.7: a disk set aside (detach-disk keep); older vslops stop here */
        if (s) BAD("'aside' after the first snapshot");
        if (t->naside >= DSNAP_MAX_DISKS) BAD("more than %d disks set aside", DSNAP_MAX_DISKS);
        if (!(t->aside[t->naside++] = ds_strdup(val))) BAD("out of memory");
    } else if (!strcmp(key, "aside-top")) {
        if (s) BAD("'aside-top' after the first snapshot");
        if (ps->naside_top || !ds_idlist(val, t->aside_top, DSNAP_MAX_DISKS, &ps->naside_top)) BAD("aside-top: image numbers, one per disk set aside");
    } else if (!strcmp(key, "image")) {   /* format 1: ID,PARENT,raw|vdi,{UUID},SIZE,MTIME,PATH;
                                              format 2: one more field after MTIME: the raw base's
                                              content hash (64 hex) or "-" (a VDI always "-") */
        if (s) BAD("'image' after the first snapshot");
        if (t->nimg >= DSNAP_MAX_IMAGES) BAD("more than %d images", DSNAP_MAX_IMAGES);
        DsImage im;
        memset(&im, 0, sizeof im);
        const char *p = val;
        char u[40];
        if ((im.id = ds_id(&p, 0)) < 0 || *p++ != ',' || (im.parent = ds_id(&p, 1)) < 0 || *p++ != ',') BAD("image: ID,PARENT,raw|vdi,{UUID},SIZE,MTIME[,HASH],FILE");
        if (!strncmp(p, "raw,", 4)) im.raw = 1;
        else if (strncmp(p, "vdi,", 4)) BAD("image: the kind is raw or vdi");
        p += 4;
        if (strlen(p) < 39) BAD("image: no UUID");
        memcpy(u, p, 38); u[38] = 0;
        if (!dsnap_uuid_parse(u, im.uuid) || p[38] != ',') BAD("image: a UUID is {xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx}");
        p += 39;
        if (!ds_u64(&p, &im.size) || *p++ != ',' || !ds_u64(&p, &im.mtime) || *p++ != ',') BAD("image: ID,PARENT,raw|vdi,{UUID},SIZE,MTIME[,HASH],FILE");
        if (ps->format >= 2) {
            const char *c = strchr(p, ',');
            size_t hl = c ? (size_t)(c - p) : strlen(p);
            char hs[DSNAP_HASH_LEN * 2 + 1];
            if (hl == 1 && p[0] == '-') im.have_hash = 0;
            else if (hl == DSNAP_HASH_LEN * 2) {
                memcpy(hs, p, hl); hs[hl] = 0;
                if (!dsnap_hash_parse(hs, im.hash)) BAD("image: the hash is 64 lowercase hex digits or \"-\"");
                im.have_hash = 1;
            } else BAD("image: the hash is 64 lowercase hex digits or \"-\"");
            if (!im.raw && im.have_hash) BAD("image: a VDI image has no content hash (\"-\")");
            if (!c) BAD("image: ID,PARENT,raw|vdi,{UUID},SIZE,MTIME,HASH,FILE");
            p = c + 1;
        }
        if (!*p) BAD("image: ID,PARENT,raw|vdi,{UUID},SIZE,MTIME[,HASH],FILE");
        if (dsnap_image(t, im.id)) BAD("image %d twice", im.id);
        if (!(im.path = ds_strdup(p))) BAD("out of memory");
        t->img[t->nimg++] = im;
    } else if (!strcmp(key, "drop")) {
        const char *p = val;
        int id = ds_id(&p, 0);
        DsImage *im = id > 0 && !*p ? dsnap_image(t, id) : NULL;
        if (!im) BAD("drop: an image listed above");
        im->drop = 1;
    } else if (!strcmp(key, "current")) {
        const char *p = val;
        if (s) BAD("'current' after the first snapshot");
        if ((t->current = ds_id(&p, 1)) < 0 || *p) BAD("current: a snapshot number");
    } else if (!strcmp(key, "top")) {
        if (s) BAD("'top' after the first snapshot");
        if (!ds_idlist(val, t->top, DSNAP_MAX_DISKS, &t->ntop)) BAD("top: image numbers, one per disk");
    } else if (!strcmp(key, "pending")) {
        if (s) BAD("'pending' after the first snapshot");
        if (strlen(val) > 64 || t->pending) BAD("pending: one short word");
        if (!(t->pending = ds_strdup(val))) BAD("out of memory");
    } else if (!strcmp(key, "snapshot")) {
        if (t->nsnap >= DSNAP_MAX_SNAPS) BAD("more than %d snapshots", DSNAP_MAX_SNAPS);
        const char *p = val;
        int id = ds_id(&p, 0);
        if (id < 0 || *p) BAD("snapshot: a number");
        if (dsnap_snap(t, id)) BAD("snapshot %d twice", id);
        s = ps->cur = &t->snap[t->nsnap++];
        memset(s, 0, sizeof *s);
        s->id = id;
        s->parent = -1;
        ps->aimg_seen = 0;
    } else if (!s) {
        BAD("unknown key '%s'", key);
    } else if (!strcmp(key, "parent")) {
        const char *p = val;
        if (s->parent >= 0 || (s->parent = ds_id(&p, 1)) < 0 || *p) BAD("parent: one snapshot number (0 = none)");
    } else if (!strcmp(key, "name")) {
        if (s->name || strlen(val) > DSNAP_NAME_MAX) BAD("name: one, at most %d bytes", DSNAP_NAME_MAX);
        if (!(s->name = ds_strdup(val))) BAD("out of memory");
    } else if (!strcmp(key, "time")) {
        if (s->time || strlen(val) > 40) BAD("time: one, short");
        if (!(s->time = ds_strdup(val))) BAD("out of memory");
    } else if (!strcmp(key, "state")) {
        if (s->state) BAD("state: one");
        if (!(s->state = ds_strdup(val))) BAD("out of memory");
    } else if (!strcmp(key, "linked")) {
        if (s->linked || strcmp(val, "1")) BAD("linked: 1, once");
        s->linked = 1;
    } else if (!strcmp(key, "note")) {
        if (!ds_append(&s->note, val, DSNAP_NOTE_MAX)) BAD("note: at most %d bytes", DSNAP_NOTE_MAX);
    } else if (!strcmp(key, "images")) {
        int n = 0;
        if (s->img[0] || !ds_idlist(val, s->img, DSNAP_MAX_DISKS, &n) || n != t->ndisk) BAD("images: image numbers, one per disk");
    } else if (!strcmp(key, "aside-images")) {
        int n = 0;
        if (ps->aimg_seen || !ds_idlist0(val, s->aimg, DSNAP_MAX_DISKS, &n) || n != t->naside)
            BAD("aside-images: image numbers (0: none), one per disk set aside");
        ps->aimg_seen = 1;
    } else {
        BAD("unknown key '%s'", key);
    }
    return 1;
#undef BAD
}

/* the image at the bottom of id's chain; 0 when broken or too deep */
static int ds_root(const DsTree *t, int id, int *depth)
{
    int d = 0;
    for (const DsImage *im = dsnap_image(t, id); im; im = dsnap_image(t, im->parent)) {
        if (++d > DSNAP_MAX_DEPTH) return 0;
        if (!im->parent) { if (depth) *depth = d; return im->id; }
    }
    return 0;
}

int dsnap_aside_of(const DsTree *t, int id)
{
    const DsImage *r = dsnap_image(t, ds_root(t, id, NULL));
    for (int a = 0; r && a < t->naside; a++) if (dsnap_same_path(r->path, t->aside[a])) return a;
    return -1;
}

/* Everything the operations rely on, after the lines are read. */
static int ds_check(const DsTree *t, char *err, size_t errn)
{
#define BAD(...) do { snprintf(err, errn, __VA_ARGS__); return 0; } while (0)
    /* no disk in use only while the last one's merge runs (merge-disk):
     * there are no snapshots then */
    if (!t->ndisk && !t->naside) BAD("no 'disk' lines");
    if (!t->ndisk && t->nsnap) BAD("snapshots, but no 'disk' lines");
    if (t->ntop != t->ndisk) BAD("'top' must name one image per disk");
    for (int i = 0; i < t->nimg; i++) {
        const DsImage *im = &t->img[i];
        if (im->parent && !dsnap_image(t, im->parent)) BAD("image %d: its parent %d is not listed", im->id, im->parent);
        if (im->raw && im->parent) BAD("image %d: a raw image cannot have a parent", im->id);
        /* AUD-02: what vslop writes, nothing else - a snapshot image is its
         * own Snapshots/{UUID}.vdi, a raw image the base of a disk line */
        if (im->parent && !dsnap_own_name(im)) BAD("image %d: a snapshot image is %s/{its UUID}.vdi (.vhd, .vhdx), not %s", im->id, DSNAP_DIR, im->path);
        if (im->raw) {
            int on = 0;
            for (int d = 0; d < t->ndisk && !on; d++) on = dsnap_same_path(im->path, t->disk[d]);
            for (int a = 0; a < t->naside && !on; a++) on = dsnap_same_path(im->path, t->aside[a]);
            if (!on) BAD("image %d: a raw image must be one of the 'disk' lines (or 'aside'), not %s", im->id, im->path);
        }
        if (!ds_root(t, im->id, NULL)) BAD("image %d: its chain loops or is longer than %d images", im->id, DSNAP_MAX_DEPTH);
        for (int k = 0; k < i; k++)
            if (!memcmp(t->img[k].uuid, im->uuid, 16)) BAD("images %d and %d have the same UUID", t->img[k].id, im->id);
    }
    for (int d = 0; d < t->ndisk; d++) {
        const DsImage *top = dsnap_image(t, t->top[d]);
        if (!top || top->drop) BAD("top: image %d is not a usable image", t->top[d]);
        const DsImage *root = dsnap_image(t, ds_root(t, top->id, NULL));
        if (!root || !dsnap_same_path(root->path, t->disk[d])) BAD("disk %d: its current image does not build on %s", d + 1, t->disk[d]);
        for (int e = 0; e < d; e++) if (t->top[e] == t->top[d] || dsnap_same_path(t->disk[e], t->disk[d])) BAD("disks %d and %d are the same", e + 1, d + 1);
    }
    for (int a = 0; a < t->naside; a++) {   /* 0.7: the disks set aside */
        const DsImage *top = dsnap_image(t, t->aside_top[a]);
        if (!top || top->drop) BAD("aside-top: image %d is not a usable image", t->aside_top[a]);
        const DsImage *root = dsnap_image(t, ds_root(t, top->id, NULL));
        if (!root || !dsnap_same_path(root->path, t->aside[a])) BAD("disk set aside %d: its image does not build on %s", a + 1, t->aside[a]);
        for (int d = 0; d < t->ndisk; d++)
            if (t->top[d] == top->id || dsnap_same_path(t->disk[d], t->aside[a])) BAD("disk set aside %d is also a disk in use", a + 1);
        for (int e = 0; e < a; e++)
            if (t->aside_top[e] == top->id || dsnap_same_path(t->aside[e], t->aside[a])) BAD("disks set aside %d and %d are the same", e + 1, a + 1);
    }
    if (t->nsnap && !dsnap_snap(t, t->current)) BAD("current: snapshot %d is not listed", t->current);
    if (!t->nsnap && t->current) BAD("current: there are no snapshots");
    for (int i = 0; i < t->nsnap; i++) {
        const DsSnap *s = &t->snap[i];
        if (!s->name || !s->name[0]) BAD("snapshot %d has no name", s->id);
        if (s->parent < 0) BAD("snapshot %d has no 'parent' line", s->id);
        if (s->parent && !dsnap_snap(t, s->parent)) BAD("snapshot %d: its parent %d is not listed", s->id, s->parent);
        if (!s->img[0]) BAD("snapshot %d has no 'images' line", s->id);
        for (int k = 0; k < i; k++) if (!strcmp(t->snap[k].name, s->name)) BAD("two snapshots are named \"%s\"", s->name);
        int hops = 0;
        for (const DsSnap *p = s; p && p->parent; p = dsnap_snap(t, p->parent))
            if (++hops > DSNAP_MAX_SNAPS) BAD("snapshot %d: its parents loop", s->id);
        for (int d = 0; d < t->ndisk; d++) {
            const DsImage *im = dsnap_image(t, s->img[d]);
            if (!im || im->drop) BAD("snapshot %d: image %d is not a usable image", s->id, s->img[d]);
            if (ds_root(t, im->id, NULL) != ds_root(t, t->top[d], NULL)) BAD("snapshot %d: disk %d's image is not on that disk", s->id, d + 1);
            for (int e = 0; e < t->ndisk; e++) if (t->top[e] == im->id) BAD("snapshot %d: image %d is also the current state's", s->id, im->id);
        }
        for (int a = 0; a < t->naside; a++) {
            if (!s->aimg[a]) continue;
            const DsImage *im = dsnap_image(t, s->aimg[a]);
            if (!im || im->drop) BAD("snapshot %d: image %d is not a usable image", s->id, s->aimg[a]);
            if (ds_root(t, im->id, NULL) != ds_root(t, t->aside_top[a], NULL) || im->id == t->aside_top[a])
                BAD("snapshot %d: the image of disk set aside %d is not below its last one", s->id, a + 1);
        }
    }
    if (t->current) {   /* the current state builds on the current snapshot */
        const DsSnap *c = dsnap_snap(t, t->current);
        for (int d = 0; d < t->ndisk; d++)
            if (dsnap_image(t, t->top[d])->parent != c->img[d]) BAD("disk %d: the current image does not build on snapshot %d's", d + 1, c->id);
    }
    return 1;
#undef BAD
}

int dsnap_parse(char *buf, size_t n, DsTree *t, char *err, size_t errn)
{
    memset(t, 0, sizeof *t);
    t->img = (DsImage *)calloc(DSNAP_MAX_IMAGES, sizeof *t->img);
    t->snap = (DsSnap *)calloc(DSNAP_MAX_SNAPS, sizeof *t->snap);
    if (!t->img || !t->snap) { dsnap_free(t); snprintf(err, errn, "out of memory"); return 0; }
    DsParse ps = { t, NULL, 0, 0, 0 };
    if (!cfg_lex_lim(buf, n, DSNAP_MAX_FILE, DSNAP_MAX_ITEMS, ds_item, &ps, err, errn) || (!ps.format && snprintf(err, errn, "empty")) ||
        (ps.naside_top != t->naside && snprintf(err, errn, "'aside-top' must name one image per disk set aside")) ||
        !ds_check(t, err, errn)) {
        dsnap_free(t);
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------ writing */
typedef struct { char *p; size_t n, cap; int bad; } DsBuf;
static void ds_put(DsBuf *b, const char *fmt, ...)
{
    if (b->bad) return;
    va_list a;
    for (;;) {
        va_start(a, fmt);
        int k = vsnprintf(b->p ? b->p + b->n : NULL, b->cap - b->n, fmt, a);   /* no NULL + 0 (undefined) before the first allocation */
        va_end(a);
        if (k < 0) { b->bad = 1; return; }
        if ((size_t)k < b->cap - b->n) { b->n += (size_t)k; return; }
        size_t cap = b->cap * 2 + (size_t)k + 256;
        char *p = (char *)realloc(b->p, cap);
        if (!p) { b->bad = 1; return; }
        b->p = p; b->cap = cap;
    }
}
/* key = value, quoted when the lexer would otherwise trim or misread it */
static void ds_kv(DsBuf *b, const char *key, const char *v)
{
    size_t l = strlen(v);
    int q = !l || v[0] == '"' || v[0] == ' ' || v[0] == '\t' || v[l - 1] == ' ' || v[l - 1] == '\t';
    ds_put(b, q ? "%s = \"%s\"\n" : "%s = %s\n", key, v);
}
char *dsnap_format(const DsTree *t, size_t *n)
{
    DsBuf b = { NULL, 0, 0, 0 };
    char u[40], v[4200];
    /* Format 2 only when a raw base carries a content hash; a VDI-only
     * tree, or one whose raw bases have none (carried over from format 1,
     * or cleared while a delete's merge is pending), stays format 1, so a
     * 0.4 vslop reads it unchanged. */
    int f2 = 0;
    for (int i = 0; i < t->nimg; i++) if (t->img[i].raw && t->img[i].have_hash) f2 = 1;
    ds_put(&b, "# vslop disk snapshots (docs/VM_FORMAT.md \"Disk snapshots\").\n"
               "# Written by vslop -snapshot and vslop-manager: do not edit.\n");
    ds_put(&b, "format = %d\n", f2 ? DSNAP_FORMAT : 1);
    for (int d = 0; d < t->ndisk; d++) ds_kv(&b, "disk", t->disk[d]);
    for (int a = 0; a < t->naside; a++) ds_kv(&b, "aside", t->aside[a]);   /* 0.7, only when there is one */
    for (int i = 0; i < t->nimg; i++) {
        const DsImage *im = &t->img[i];
        dsnap_uuid_text(im->uuid, u);
        if (f2) {
            char hs[DSNAP_HASH_LEN * 2 + 1] = "-";
            if (im->raw && im->have_hash) dsnap_hash_text(im->hash, hs);
            snprintf(v, sizeof v, "%d,%d,%s,%s,%llu,%llu,%s,%s", im->id, im->parent, im->raw ? "raw" : "vdi", u,
                     (unsigned long long)im->size, (unsigned long long)im->mtime, hs, im->path);
        } else {
            snprintf(v, sizeof v, "%d,%d,%s,%s,%llu,%llu,%s", im->id, im->parent, im->raw ? "raw" : "vdi", u,
                     (unsigned long long)im->size, (unsigned long long)im->mtime, im->path);
        }
        ds_kv(&b, "image", v);
    }
    for (int i = 0; i < t->nimg; i++) if (t->img[i].drop) ds_put(&b, "drop = %d\n", t->img[i].id);
    ds_put(&b, "current = %d\n", t->current);
    if (t->ntop) {
        ds_put(&b, "top = ");
        for (int d = 0; d < t->ntop; d++) ds_put(&b, d ? ",%d" : "%d", t->top[d]);
        ds_put(&b, "\n");
    }
    if (t->naside) {
        ds_put(&b, "aside-top = ");
        for (int a = 0; a < t->naside; a++) ds_put(&b, a ? ",%d" : "%d", t->aside_top[a]);
        ds_put(&b, "\n");
    }
    if (t->pending) ds_kv(&b, "pending", t->pending);
    for (int i = 0; i < t->nsnap; i++) {
        const DsSnap *s = &t->snap[i];
        ds_put(&b, "\nsnapshot = %d\nparent = %d\n", s->id, s->parent);
        ds_kv(&b, "name", s->name);
        if (s->time) ds_kv(&b, "time", s->time);
        for (const char *p = s->note; p && *p; ) {
            size_t l = strcspn(p, "\n");
            snprintf(v, sizeof v, "%.*s", (int)l, p);
            ds_kv(&b, "note", l ? v : " ");
            p += l + (p[l] == '\n');
        }
        if (s->state) ds_kv(&b, "state", s->state);
        if (s->linked) ds_put(&b, "linked = 1\n");
        ds_put(&b, "images = ");
        for (int d = 0; d < t->ndisk; d++) ds_put(&b, d ? ",%d" : "%d", s->img[d]);
        ds_put(&b, "\n");
        if (t->naside) {
            ds_put(&b, "aside-images = ");
            for (int a = 0; a < t->naside; a++) ds_put(&b, a ? ",%d" : "%d", s->aimg[a]);
            ds_put(&b, "\n");
        }
    }
    if (b.bad) { free(b.p); return NULL; }
    *n = b.n;
    return b.p;
}

int dsnap_load(const char *folder, DsTree *t, char *err, size_t errn)
{
    memset(t, 0, sizeof *t);
    char *p = dsnap_resolve(folder, DSNAP_FILE);
    if (!p) { snprintf(err, errn, "out of memory"); return -1; }
    HostFile h;
    int ro = 0;
    if (!host_open(&h, p, 0, &ro)) {
        int there = host_path_exists(p);
        free(p);
        if (!there) return 0;
        snprintf(err, errn, "%s cannot be read%s", DSNAP_FILE, host_open_why(ro));
        return -1;
    }
    free(p);
    uint64_t sz = host_size(h);
    if (sz > DSNAP_MAX_FILE) { host_close(h); snprintf(err, errn, "%s is larger than %u KB", DSNAP_FILE, DSNAP_MAX_FILE >> 10); return -1; }
    char *buf = (char *)malloc((size_t)sz + 1);
    int ok = buf && (!sz || host_pread(h, 0, buf, (uint32_t)sz));
    host_close(h);
    if (!ok) { free(buf); snprintf(err, errn, "%s cannot be read", DSNAP_FILE); return -1; }
    char why[300];
    ok = dsnap_parse(buf, (size_t)sz, t, why, sizeof why);
    free(buf);
    if (!ok) { snprintf(err, errn, "%s: %s", DSNAP_FILE, why); return -1; }
    return 1;
}

/* ------------------------------------------------------------ linked clones */
char *dsnap_link_dir(const char *folder, const char *name)
{
    size_t n = strlen(folder);
    while (n > 1 && ds_sep(folder[n - 1])) n--;
    char *f = (char *)malloc(n + 1);
    if (!f) return NULL;
    memcpy(f, folder, n);
    f[n] = 0;
    char *up = ds_dirname(f), *dir = up && strcmp(up, f) ? dsnap_resolve(up, name) : NULL;
    free(f); free(up);
    return dir;
}
/* the clone's folder still has its vm.cfg */
static int ds_link_live(const char *folder, const char *name)
{
    char *dir = dsnap_link_dir(folder, name), *cfg = dir ? dsnap_resolve(dir, "vm.cfg") : NULL;
    int live = cfg && host_path_exists(cfg);
    free(dir); free(cfg);
    return live;
}
int dsnap_links(const char *folder, DsLink *out, int max, int all, char *err, size_t errn)
{
    char *p = dsnap_resolve(folder, DSNAP_LINKS);
    if (!p) { snprintf(err, errn, "out of memory"); return -1; }
    HostFile h;
    int ro = 0;
    if (!host_open(&h, p, 0, &ro)) {
        int there = host_path_exists(p);
        free(p);
        if (!there) return 0;
        snprintf(err, errn, "%s cannot be read%s", DSNAP_LINKS, host_open_why(ro));
        return -1;
    }
    free(p);
    uint64_t sz = host_size(h);
    if (sz > DSNAP_LINKS_FILE) { host_close(h); snprintf(err, errn, "%s is larger than %u KB", DSNAP_LINKS, DSNAP_LINKS_FILE >> 10); return -1; }
    char *buf = (char *)malloc((size_t)sz + 1);
    int ok = buf && (!sz || host_pread(h, 0, buf, (uint32_t)sz));
    host_close(h);
    if (!ok) { free(buf); snprintf(err, errn, "%s cannot be read", DSNAP_LINKS); return -1; }
    static DsLink all_[DSNAP_LINKS_MAX];
    int recs = dsnap_links_parse(buf, (size_t)sz, all_, err, errn), n = 0;
    free(buf);
    for (int i = 0; i < recs; i++) {
        if (!all && !ds_link_live(folder, all_[i].name)) continue;
        if (n < max) out[n] = all_[i];
        n++;
    }
    return recs < 0 ? -1 : n < max ? n : max;
}
/* ------------------------------------------------------------ for disk_vdi.c */
static struct { char *folder; DsTree t; int state; } ds_near;   /* the last one read; state: 1 loaded, 0 none */

/* the tree in folder (cached); NULL when it has none or a broken one */
static const DsTree *ds_near_in(const char *folder)
{
    /* read again each time: a snapshot operation may have changed it since */
    if (ds_near.state > 0) dsnap_free(&ds_near.t);
    free(ds_near.folder);
    ds_near.folder = ds_strdup(folder);
    char err[400];
    ds_near.state = dsnap_load(folder, &ds_near.t, err, sizeof err);
    if (ds_near.state < 0) vlog(LOG_NOTE, "note: ignoring %s in %s: %s", DSNAP_FILE, folder[0] ? folder : ".", err);
    return ds_near.state > 0 ? &ds_near.t : NULL;
}
/* the folder above d ("" is the current one); NULL at a root */
static char *ds_updir(const char *d)
{
    size_t n = strlen(d);
    if (!n || !strcmp(d, ".")) return ds_strdup("..");
    if (!strcmp(d, "/") || (n == 3 && d[1] == ':')) return NULL;
    if (!strcmp(d, "..") || (n >= 3 && ds_sep(d[n - 3]) && !strcmp(d + n - 2, ".."))) return dsnap_resolve(d, "..");
    return ds_dirname(d);
}
/* the tree next to path or one folder up; *folder_out the folder it is in (malloc'ed) */
static const DsTree *ds_near_tree(const char *path, char **folder_out)
{
    char *d = ds_dirname(path);
    if (!d) return NULL;
    const DsTree *t = ds_near_in(d);
    if (!t) {
        char *u = ds_updir(d);
        free(d);
        d = u;
        t = d ? ds_near_in(d) : NULL;
    }
    if (t) *folder_out = d; else free(d);
    return t;
}
char *dsnap_near_image(const char *near_path, const uint8_t child[16], const uint8_t uuid[16], DsImage *info)
{
    char *folder = NULL;
    const DsTree *t = ds_near_tree(near_path, &folder);
    const DsImage *c = NULL, *w = NULL;
    for (int i = 0; t && i < t->nimg && !c; i++) if (!memcmp(t->img[i].uuid, child, 16)) c = &t->img[i];
    /* AUD-02: the parent the child's header names must be its ancestor in
     * the list - or, for an image being dropped by an interrupted delete
     * (its header is the truth until repair), any image the list has */
    if (c && c->drop) {
        for (int i = 0; i < t->nimg && !w; i++) if (!memcmp(t->img[i].uuid, uuid, 16)) w = &t->img[i];
    } else if (c) {
        int hops = 0;
        for (const DsImage *a = dsnap_image(t, c->parent); a && !w && hops++ <= DSNAP_MAX_DEPTH; a = dsnap_image(t, a->parent))
            if (!memcmp(a->uuid, uuid, 16)) w = a;
    }
    char *r = NULL;
    if (w) {
        if (!dsnap_image_allowed(folder, w))
            die("%s: %s in %s names its parent image as %s, outside the VM's folder; vslop opens a disk\n"
                "  outside the folder only when vm.cfg names it. Start the VM with -config vm.cfg, or pass that disk\n"
                "  itself", near_path, DSNAP_FILE, folder[0] ? folder : ".", w->path);
        *info = *w;
        info->path = NULL;
        r = dsnap_resolve(folder, w->path);
    }
    free(folder);
    return r;
}
/* a and b name one file */
static int ds_same_file(const char *a, const char *b)
{
    char x[4096], y[4096];
    if (dsnap_same_path(a, b)) return 1;
    /* one named through a link or a junction: the real paths */
    return dsnap_host && dsnap_host->canon && dsnap_host->canon(a, x, sizeof x) && dsnap_host->canon(b, y, sizeof y) && dsnap_same_path(x, y);
}
/* path is an image of t (in folder) that no disk's current state uses */
static int ds_tree_frozen(const DsTree *t, const char *folder, const char *path)
{
    int frozen = 0;
    for (int i = 0; t && i < t->nimg && !frozen; i++) {
        int top = 0;
        for (int d = 0; d < t->ndisk; d++) top |= t->top[d] == t->img[i].id;
        char *p = top ? NULL : dsnap_resolve(folder, t->img[i].path);
        frozen = p && ds_same_file(p, path);
        free(p);
    }
    return frozen;
}
int dsnap_near_frozen(const char *path)
{
    char *folder = NULL;
    const DsTree *t = ds_near_tree(path, &folder);
    int frozen = ds_tree_frozen(t, folder, path);
    free(folder);
    return frozen;
}
int dsnap_size_free(const char *path, char *err, size_t errn)
{
    char *dir = ds_dirname(path), *up = dir ? ds_updir(dir) : NULL, why[400];
    int ok = dir != NULL, have = 0;
    if (!ok) snprintf(err, errn, "out of memory");
    for (int i = 0; ok && i < 2 && !have; i++) {   /* as ds_near_tree(): its folder, else the one above */
        const char *folder = i ? up : dir;
        DsTree t;
        int got = folder ? dsnap_load(folder, &t, why, sizeof why) : 0;
        if (got < 0) { ok = 0; snprintf(err, errn, "%s near it cannot be read (%s), so whether a snapshot needs the disk is not known", DSNAP_FILE, why); }
        if (got <= 0) continue;
        have = 1;
        if (ds_tree_frozen(&t, folder, path)) {
            ok = 0;
            snprintf(err, errn, "it has snapshots (%s next to it lists it); delete them first, or the snapshots (and linked clones built on them) no longer match it", DSNAP_FILE);
        }
        dsnap_free(&t);
    }
    if (ok && !have) {   /* clones recorded, but no list that says on what */
        DsLink l[1];
        int n = dsnap_links(dir, l, 1, 0, why, sizeof why);
        if (n) {
            ok = 0;
            snprintf(err, errn, n < 0 ? "%s next to it cannot be read, so whether a linked clone needs the disk is not known"
                                      : "%s next to it lists a linked clone that may be built on it", DSNAP_LINKS);
        }
    }
    free(dir);
    free(up);
    return ok;
}
int dsnap_frozen_in(const char *folder, const char *path)
{
    return ds_tree_frozen(ds_near_in(folder), folder, path);
}

/* ------------------------------------------------------------ -config */
/* the file in a -drive value made by vslop_config.c ("opts,file=PATH": the
 * file last); NULL for a CD or a read-only disk, or another form */
static const char *ds_drive_file(const char *v)
{
    const char *f = !strncmp(v, "file=", 5) ? v : strstr(v, ",file=");
    if (!f) return NULL;
    for (const char *p = v; p < f; ) {
        size_t n = strcspn(p, ",");
        if ((n == 2 && !strncmp(p, "ro", 2)) || (n == 11 && !strncmp(p, "media=cdrom", 11))) return NULL;
        p += n + (p[n] == ',');
    }
    return f + (f[0] == ',' ? 6 : 5);
}
void dsnap_cfg_apply(const char *cfg_path, int argc, char **argv)
{
    if (!cfg_path) return;
    char *folder = ds_dirname(cfg_path), err[500];
    if (!folder) die("out of memory");
    DsTree t;
    int got = dsnap_load(folder, &t, err, sizeof err);
    if (got < 0) die("%s: %s\n  (the VM's disk snapshots; vslop -snapshot \"%s\" list shows them)", cfg_path, err, folder);
    if (!got) { free(folder); return; }
    int used[DSNAP_MAX_DISKS] = { 0 };
    for (int i = 1; i + 1 < argc; i++) {
        int hda = !strcmp(argv[i], "-hda");
        if (!hda && strcmp(argv[i], "-drive")) continue;
        const char *f = hda ? argv[i + 1] : ds_drive_file(argv[i + 1]);
        i++;
        if (!f) continue;
        int d = 0;
        for (; d < t.ndisk; d++) {
            char *p = dsnap_resolve(folder, t.disk[d]);
            int same = p && dsnap_same_path(p, f);
            free(p);
            if (same) break;
        }
        if (d == t.ndisk) {
            int aside = 0;
            for (int a = 0; a < t.naside && !aside; a++) {
                char *p = dsnap_resolve(folder, t.aside[a]);
                aside = p && dsnap_same_path(p, f);
                free(p);
            }
            if (aside)   /* 0.7: detach-disk keep; its base stays frozen (opened read-only, disk_vdi.c) */
                fprintf(stderr, "vslop: note: %s was set aside with its snapshots (vslop -snapshot VM detach-disk ... keep);\n"
                        "  to use it again, merge them into it first: vslop -snapshot \"%s\" detach-disk \"%s\" merge\n", f, folder, f);
            else fprintf(stderr, "vslop: note: %s is not in the VM's disk snapshots (added after them): it runs as it is\n", f);
            continue;
        }
        if (used[d]++) die("%s: the disk %s is named twice", cfg_path, f);
        dsnap_trust_disk(f);   /* vm.cfg names it: it may be anywhere (AUD-02) */
        const DsImage *im = dsnap_image(&t, t.top[d]);
        if (!dsnap_image_allowed(folder, im))
            die("%s: %s names the current image of %s as %s, outside the VM's folder; vslop does not\n"
                "  open it (SECURITY.md AUD-02)", cfg_path, DSNAP_FILE, t.disk[d], im->path);
        char *top = dsnap_resolve(folder, im->path);
        if (!top) die("out of memory");
        if (!host_path_exists(top))
            die("%s: the VM's current disk image %s is missing (%s names it as the current state of %s).\n"
                "  The VM cannot start without it; restore it from a backup, or restore a snapshot.", cfg_path, top, DSNAP_FILE, t.disk[d]);
        size_t pre = (size_t)(f - argv[i]);
        char *nv = (char *)malloc(pre + strlen(top) + 1);
        if (!nv) die("out of memory");
        memcpy(nv, argv[i], pre);
        strcpy(nv + pre, top);
        argv[i] = nv;   /* lives as long as the process, like the rest of the expanded argv */
        free(top);
    }
    for (int d = 0; d < t.ndisk; d++)
        if (!used[d]) fprintf(stderr, "vslop: note: %s lists the disk %s, which the VM no longer has (vslop -snapshot VM\n"
                              "  detach-disk %d merge|keep: its snapshots merged into it, or set aside)\n", DSNAP_FILE, t.disk[d], d + 1);
    const DsSnap *c = dsnap_snap(&t, t.current);
    fprintf(stderr, "vslop: disk snapshots: %d; the current state builds on \"%s\"\n", t.nsnap, c ? c->name : "(none)");
    if (t.pending)
        fprintf(stderr, "vslop: note: a snapshot operation was interrupted (%s); the disks are usable, and\n"
                "  vslop -snapshot \"%s\" repair (or the manager's next snapshot action) finishes it\n", t.pending, folder);
    dsnap_free(&t);
    free(folder);
}
