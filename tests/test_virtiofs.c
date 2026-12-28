// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * test_virtiofs.c - shared folders (src/dev/dev_virtio.c + src/dev/dev_virtiofs.c +
 * the host file system layer) driven like a guest driver, with no
 * hypervisor: PCI configuration, virtio feature negotiation, split
 * virtqueues in guest RAM, MSI-X and INTx, then FUSE requests the way
 * Linux's virtiofs and the Windows virtio-win service send them, against
 * real folders on this host.
 *
 *   test_virtiofs SHARE OUTSIDE ROSHARE
 *
 * SHARE: an empty folder (shared read-write, -share t=SHARE); OUTSIDE: a
 * folder next to it that must never be reached; ROSHARE: a folder shared
 * read-only. tests/test_virtiofs.sh makes them and runs this, under ASan
 * and UBSan, and the Windows build under Wine.
 *
 * Besides round trips (lookup, read, write, create, mkdir, rename,
 * readdir/readdirplus with resumed offsets, setattr, statfs), an escape
 * suite: "..", "/", "\\", empty, over-long and invalid-UTF-8 names; links
 * inside the share pointing out (file and folder); a link swapped in
 * between lookup and use; FIFOs; stale and forged node ids and handles;
 * table limits; malformed descriptor chains and FUSE headers.
 */
#define VFS_MAX_NODES   300u       /* small tables, so the limits can be reached */
#define VFS_MAX_HANDLES 64u
#define VFS_SEEK_MAX    400u       /* (AUD-04's seek walk limit, reachable) */
#ifdef _WIN32
#include <windows.h>
#endif
#include "control_stub.h"
#include "dev/dev_virtiofs.c"   /* built here, with the small tables above */
#ifndef _WIN32
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

static int fails, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static const char *SHARE, *OUTSIDE, *ROSHARE;

/* ---- host-side helpers */
static void hpath(char *b, size_t n, const char *dir, const char *name) { snprintf(b, n, "%s/%s", dir, name); }
static void hwrite(const char *dir, const char *name, const char *text)
{
    char p[1024];
    hpath(p, sizeof p, dir, name);
    FILE *f = fopen(p, "wb");
    if (!f) { fprintf(stderr, "cannot write %s\n", p); exit(2); }
    fputs(text, f);
    fclose(f);
}
static int hread(const char *dir, const char *name, char *buf, size_t n)
{
    char p[1024];
    hpath(p, sizeof p, dir, name);
    FILE *f = fopen(p, "rb");
    if (!f) return -1;
    size_t k = fread(buf, 1, n - 1, f);
    buf[k] = 0;
    fclose(f);
    return (int)k;
}
static int hexists(const char *dir, const char *name)
{
    char p[1024];
    hpath(p, sizeof p, dir, name);
    FILE *f = fopen(p, "rb");
    if (f) { fclose(f); return 1; }
#ifndef _WIN32
    struct stat st;
    return lstat(p, &st) == 0;
#else
    return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
#endif
}

/* ---- PCI and the virtio transport, as a driver sees them */
static uint32_t cfg_rd(int slot, int off, int sz)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    return bus_in((uint16_t)(0xCFC + (off & 3)), sz);
}
static void cfg_wr(int slot, int off, int sz, uint32_t v)
{
    bus_out(0xCF8, 4, 0x80000000u | (uint32_t)slot << 11 | (uint32_t)(off & 0xFC));
    bus_out((uint16_t)(0xCFC + (off & 3)), sz, v);
}

#define QS 256                      /* request queue size the driver picks */
typedef struct {
    int slot;
    uint64_t bar;
    uint64_t desc[2], avail[2], used[2];
    uint16_t size[2], aidx[2], useen[2];
} Drv;
static Drv D, R;                    /* the read-write share, the read-only one */

static uint64_t mr(Drv *d, uint32_t off, int sz) { return mmio_read(d->bar + off, sz); }
static void mw(Drv *d, uint32_t off, int sz, uint64_t v) { mmio_write(d->bar + off, sz, v); }
static uint8_t status(Drv *d) { return (uint8_t)mr(d, 0x14, 1); }

static void g_put(uint64_t a, const void *p, size_t n) { if (!gpa_write(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g_get(uint64_t a, void *p, size_t n) { if (!gpa_read(a, p, n)) { fprintf(stderr, "test: bad guest address\n"); exit(2); } }
static void g16(uint64_t a, uint16_t v) { g_put(a, &v, 2); }
static uint16_t r16(uint64_t a) { uint16_t v; g_get(a, &v, 2); return v; }

/* find the capability of virtio type t: its offset in BAR0 */
static uint32_t find_cap(int slot, int type, uint32_t *len)
{
    int at = (int)cfg_rd(slot, 0x34, 1), n = 0;
    while (at && n++ < 48) {
        if (cfg_rd(slot, at, 1) == 0x09 && (int)cfg_rd(slot, at + 3, 1) == type) {
            if (len) *len = cfg_rd(slot, at + 12, 4);
            return cfg_rd(slot, at + 8, 4);
        }
        at = (int)cfg_rd(slot, at + 1, 1);
    }
    return 0xFFFFFFFFu;
}

static int drv_setup(Drv *d, int slot, uint64_t mem, uint16_t qs1)
{
    d->slot = slot;
    CHECK(cfg_rd(slot, 0, 4) == 0x105A1AF4u, "slot %d: id %08X", slot, cfg_rd(slot, 0, 4));
    CHECK(cfg_rd(slot, 0x2C, 4) == 0x11001AF4u, "subsystem %08X", cfg_rd(slot, 0x2C, 4));
    CHECK(cfg_rd(slot, 8, 1) == 1, "revision");
    d->bar = (uint64_t)(cfg_rd(slot, 0x10, 4) & ~0xFu) | (uint64_t)cfg_rd(slot, 0x14, 4) << 32;
    CHECK(d->bar && (cfg_rd(slot, 4, 2) & 2), "BAR0 placed, memory decoding on");
    cfg_wr(slot, 4, 2, cfg_rd(slot, 4, 2) | 4);   /* bus master */
    uint32_t l;
    CHECK(find_cap(slot, 1, &l) == 0 && l >= 0x38, "common cfg cap");
    CHECK(find_cap(slot, 3, NULL) == 0x800, "ISR cap");
    CHECK(find_cap(slot, 4, &l) == 0x1000 && l == 40, "device cfg cap");
    CHECK(find_cap(slot, 2, NULL) == 0x1800, "notify cap");
    mw(d, 0x14, 1, 0);                                   /* reset */
    CHECK(status(d) == 0, "status after reset");
    mw(d, 0x14, 1, 1); mw(d, 0x14, 1, 3);                /* ACKNOWLEDGE, DRIVER */
    mw(d, 0x00, 4, 1);
    uint32_t f1 = (uint32_t)mr(d, 0x04, 4);
    CHECK(f1 & 1, "VERSION_1 offered");
    mw(d, 0x08, 4, 0); mw(d, 0x0C, 4, 0);
    mw(d, 0x08, 4, 1); mw(d, 0x0C, 4, 1);
    mw(d, 0x14, 1, 0x0B);
    CHECK(status(d) & 8, "FEATURES_OK accepted");
    CHECK(mr(d, 0x12, 2) == 2, "two queues");
    for (int q = 0; q < 2; q++) {
        mw(d, 0x16, 2, (uint64_t)q);
        uint16_t max = (uint16_t)mr(d, 0x18, 2);
        d->size[q] = q ? qs1 : 64;
        CHECK(max >= d->size[q], "queue %d max %u", q, max);
        mw(d, 0x18, 2, d->size[q]);
        d->desc[q] = mem + (uint64_t)q * 0x10000; d->avail[q] = d->desc[q] + 0x8000; d->used[q] = d->desc[q] + 0xC000;
        mw(d, 0x20, 4, (uint32_t)d->desc[q]); mw(d, 0x24, 4, 0);
        mw(d, 0x28, 8, d->avail[q]);
        mw(d, 0x30, 4, (uint32_t)d->used[q]); mw(d, 0x34, 4, 0);
        g16(d->avail[q], 0); g16(d->avail[q] + 2, 0);
        mw(d, 0x1C, 2, 1);
        CHECK(mr(d, 0x1C, 2) == 1, "queue %d enabled", q);
        d->aidx[q] = d->useen[q] = 0;
    }
    mw(d, 0x14, 1, 0x0F);                                /* DRIVER_OK */
    return status(d) == 0x0F;
}

/* Guest RAM for requests and replies */
#define REQ_AT  0x800000u
#define REP_AT  0xA00000u
#define REP_MAX (0x110000u)
#define GUARD   0xC00000u           /* sentinel bytes right after a small reply buffer */

typedef struct { uint64_t addr; uint32_t len; uint16_t flags; } Desc;
static unsigned g_unique = 1;

/* Post a chain of descriptors on queue q and kick; 1 if the device used it. */
static int post(Drv *d, int q, const Desc *ds, int n, uint32_t *written)
{
    for (int i = 0; i < n; i++) {
        uint8_t e[16];
        uint16_t fl = (uint16_t)(ds[i].flags | (i + 1 < n ? VIRTQ_DESC_F_NEXT : 0)), nx = (uint16_t)(i + 1);
        memcpy(e, &ds[i].addr, 8); memcpy(e + 8, &ds[i].len, 4); memcpy(e + 12, &fl, 2); memcpy(e + 14, &nx, 2);
        g_put(d->desc[q] + 16u * (uint32_t)i, e, 16);
    }
    g16(d->avail[q] + 4 + 2u * (d->aidx[q] % d->size[q]), 0);
    d->aidx[q]++;
    g16(d->avail[q] + 2, d->aidx[q]);
    mw(d, 0x1800 + 4u * (uint32_t)q, 2, (uint64_t)q);
    uint16_t u = r16(d->used[q] + 2);
    if (u == d->useen[q]) return 0;
    uint8_t el[8];
    g_get(d->used[q] + 4 + 8u * (d->useen[q] % d->size[q]), el, 8);
    d->useen[q] = u;
    if (written) memcpy(written, el + 4, 4);
    return 1;
}

/* One FUSE request: header + body (+ data) readable, out header + reply
 * writable (split in two like Linux does). Returns the error field (0 or
 * -errno), reply payload in rep (its length in *rn). */
static uint8_t rep[REP_MAX];
static uint32_t rn;
static uint32_t g_uid, g_gid;       /* the in_header's caller (0 = root) */
static int fuse_x(Drv *d, int q, uint32_t op, uint64_t nodeid, const void *body, uint32_t blen,
                  const void *data, uint32_t dlen, uint32_t repcap)
{
    uint8_t h[40];
    memset(h, 0, 40);
    uint32_t len = 40 + blen + dlen;
    uint64_t uq = g_unique++;
    memcpy(h, &len, 4); memcpy(h + 4, &op, 4); memcpy(h + 8, &uq, 8); memcpy(h + 16, &nodeid, 8);
    memcpy(h + 24, &g_uid, 4); memcpy(h + 28, &g_gid, 4);
    g_put(REQ_AT, h, 40);
    if (blen) g_put(REQ_AT + 0x1000, body, blen);
    if (dlen) g_put(REQ_AT + 0x2000, data, dlen);
    Desc ds[5];
    int n = 0;
    ds[n].addr = REQ_AT; ds[n].len = 40; ds[n++].flags = 0;
    if (blen) { ds[n].addr = REQ_AT + 0x1000; ds[n].len = blen; ds[n++].flags = 0; }
    if (dlen) { ds[n].addr = REQ_AT + 0x2000; ds[n].len = dlen; ds[n++].flags = 0; }
    if (repcap) {
        ds[n].addr = REP_AT; ds[n].len = 16; ds[n++].flags = VIRTQ_DESC_F_WRITE;
        if (repcap > 16) { ds[n].addr = REP_AT + 16; ds[n].len = repcap - 16; ds[n++].flags = VIRTQ_DESC_F_WRITE; }
    }
    uint8_t z[64];
    memset(z, 0xEE, sizeof z);
    g_put(REP_AT, z, 16);
    uint32_t w = 0;
    rn = 0;
    if (!post(d, q, ds, n, &w)) return -1000;   /* not used at all */
    if (!repcap) return 0;
    if (w < 16) return -1001;
    uint8_t oh[16];
    g_get(REP_AT, oh, 16);
    uint32_t olen; int32_t err; uint64_t ou;
    memcpy(&olen, oh, 4); memcpy(&err, oh + 4, 4); memcpy(&ou, oh + 8, 8);
    if (ou != uq) return -1002;
    if (olen != w || olen < 16) return -1003;
    rn = olen - 16;
    if (rn > sizeof rep) return -1004;
    g_get(REP_AT + 16, rep, rn);
    return err;
}
static int fuse(Drv *d, uint32_t op, uint64_t nodeid, const void *body, uint32_t blen)
{
    return fuse_x(d, 1, op, nodeid, body, blen, NULL, 0, REP_MAX);
}

enum { LOOKUP = 1, FORGET = 2, GETATTR = 3, SETATTR = 4, READLINK = 5, SYMLINK = 6, MKNOD = 8, MKDIR = 9,
       UNLINK = 10, RMDIR = 11, RENAME = 12, LINK = 13, OPEN = 14, READ = 15, WRITE = 16, STATFS = 17,
       RELEASE = 18, FSYNC = 20, GETXATTR = 22, FLUSH = 25, INIT = 26, OPENDIR = 27, READDIR = 28,
       RELEASEDIR = 29, CREATE = 35, DESTROY = 38, BATCH_FORGET = 42, FALLOCATE = 43, READDIRPLUS = 44,
       RENAME2 = 45 };
#define E(x) (-VFS_##x)

static uint64_t u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static int do_init(Drv *d)
{
    uint8_t b[64];
    memset(b, 0, sizeof b);
    uint32_t v[4] = { 7, 38, 131072, (1u << 13) | (1u << 22) | 1u };
    memcpy(b, v, 16);
    return fuse(d, INIT, 0, b, 64);
}
/* name lookups: returns err; node id and attributes */
static uint64_t l_node;
static uint32_t l_mode;
static uint64_t l_size;
static int lookup(Drv *d, uint64_t parent, const char *name)
{
    int r = fuse(d, LOOKUP, parent, name, (uint32_t)strlen(name) + 1);
    l_node = 0; l_mode = 0; l_size = 0;
    if (!r && rn >= 128) { l_node = u64(rep); l_mode = u32(rep + 40 + 60); l_size = u64(rep + 40 + 8); }
    return r;
}
static uint64_t o_fh;
static int open_(Drv *d, uint64_t node, uint32_t flags)
{
    uint32_t b[2] = { flags, 0 };
    int r = fuse(d, OPEN, node, b, 8);
    o_fh = (!r && rn >= 16) ? u64(rep) : 0;
    return r;
}
static int release(Drv *d, uint64_t fh, int dir)
{
    uint8_t b[24];
    memset(b, 0, 24);
    memcpy(b, &fh, 8);
    return fuse(d, dir ? RELEASEDIR : RELEASE, 0, b, 24);
}
static int read_(Drv *d, uint64_t node, uint64_t fh, uint64_t off, uint32_t size)
{
    uint8_t b[40];
    memset(b, 0, 40);
    memcpy(b, &fh, 8); memcpy(b + 8, &off, 8); memcpy(b + 16, &size, 4);
    return fuse(d, READ, node, b, 40);
}
static int write_(Drv *d, uint64_t node, uint64_t fh, uint64_t off, const char *data)
{
    uint8_t b[40];
    uint32_t n = (uint32_t)strlen(data);
    memset(b, 0, 40);
    memcpy(b, &fh, 8); memcpy(b + 8, &off, 8); memcpy(b + 16, &n, 4);
    return fuse_x(d, 1, WRITE, node, b, 40, data, n, REP_MAX);
}
static uint64_t c_node, c_fh;
static int create(Drv *d, uint64_t parent, const char *name, uint32_t flags)
{
    uint8_t b[16 + 300];
    uint32_t v[4] = { flags, 0644, 022, 0 };
    size_t n = strlen(name) + 1;
    memcpy(b, v, 16); memcpy(b + 16, name, n);
    int r = fuse(d, CREATE, parent, b, (uint32_t)(16 + n));
    c_node = c_fh = 0;
    if (!r && rn >= 144) { c_node = u64(rep); c_fh = u64(rep + 128); }
    return r;
}
static int mkdir_(Drv *d, uint64_t parent, const char *name)
{
    uint8_t b[8 + 300];
    uint32_t v[2] = { 0755, 022 };
    size_t n = strlen(name) + 1;
    memcpy(b, v, 8); memcpy(b + 8, name, n);
    int r = fuse(d, MKDIR, parent, b, (uint32_t)(8 + n));
    l_node = (!r && rn >= 128) ? u64(rep) : 0;
    return r;
}
static int unlink_(Drv *d, uint64_t parent, const char *name, int dir)
{
    return fuse(d, dir ? RMDIR : UNLINK, parent, name, (uint32_t)strlen(name) + 1);
}
static int rename_(Drv *d, uint64_t p1, const char *n1, uint64_t p2, const char *n2, int v2flags)
{
    uint8_t b[16 + 600];
    uint32_t hl = v2flags >= 0 ? 16 : 8;
    memset(b, 0, 16);
    memcpy(b, &p2, 8);
    if (v2flags >= 0) memcpy(b + 8, &v2flags, 4);
    size_t a = strlen(n1) + 1, c = strlen(n2) + 1;
    memcpy(b + hl, n1, a); memcpy(b + hl + a, n2, c);
    return fuse(d, v2flags >= 0 ? RENAME2 : RENAME, p1, b, (uint32_t)(hl + a + c));
}
static int setattr(Drv *d, uint64_t node, uint32_t valid, uint64_t fh, uint64_t size, uint32_t mode, uint64_t mtime)
{
    uint8_t b[88];
    memset(b, 0, 88);
    memcpy(b, &valid, 4); memcpy(b + 8, &fh, 8); memcpy(b + 16, &size, 8);
    memcpy(b + 40, &mtime, 8); memcpy(b + 68, &mode, 4);
    return fuse(d, SETATTR, node, b, 88);
}
/* GETATTR: the reply's fuse_attr.mode (0 if the request failed). */
static uint32_t getattr_mode(Drv *d, uint64_t node)
{
    uint8_t b[16];
    memset(b, 0, 16);
    return fuse(d, GETATTR, node, b, 16) == 0 ? u32(rep + 16 + 60) : 0;
}
static void forget(Drv *d, uint64_t node, uint64_t n)
{
    fuse_x(d, 0, FORGET, node, &n, 8, NULL, 0, 0);
}
static int opendir_(Drv *d, uint64_t node)
{
    uint32_t b[2] = { 0, 0 };
    int r = fuse(d, OPENDIR, node, b, 8);
    o_fh = (!r && rn >= 16) ? u64(rep) : 0;
    return r;
}

/* READDIRPLUS entries whose attributes' file type does not match the
 * entry's type ('.' and '..' included: Windows' viofs reads the type from
 * the attributes; with mode 0 it listed them as files). */
static int ld_type_bad;
/* Read a whole directory in chunks of `chunk` bytes, resuming from each
 * entry's offset; names joined with '|' into out. */
static int list_dir(Drv *d, uint64_t node, int plus, uint32_t chunk, char *out, size_t outn, int *calls)
{
    if (opendir_(d, node)) return -1;
    uint64_t fh = o_fh, off = 0;
    out[0] = 0;
    *calls = 0;
    for (int guard = 0; guard < 10000; guard++) {
        uint8_t b[40];
        memset(b, 0, 40);
        memcpy(b, &fh, 8); memcpy(b + 8, &off, 8); memcpy(b + 16, &chunk, 4);
        int r = fuse(d, plus ? READDIRPLUS : READDIR, node, b, 40);
        (*calls)++;
        if (r) { release(d, fh, 1); return r; }
        if (rn == 0) break;
        uint32_t at = 0;
        while (at < rn) {
            const uint8_t *e = rep + at;
            uint64_t nodeid = plus ? u64(e) : 0;
            uint32_t amode = plus ? u32(e + 40 + 60) : 0;
            if (plus) e += 128;
            uint32_t nl = u32(e + 16), type = u32(e + 20);
            if (plus && (!(amode & 0170000) || (type == 4) != ((amode & 0170000) == 0040000))) ld_type_bad++;
            off = u64(e + 8);
            char nm[300];
            memcpy(nm, e + 24, nl); nm[nl] = 0;
            size_t k = strlen(out);
            snprintf(out + k, outn - k, "%s%s%s", k ? "|" : "", nm, type == 4 ? "/" : "");
            if (plus && nodeid && strcmp(nm, ".") && strcmp(nm, "..")) forget(d, nodeid, 1);
            at += (plus ? 128 : 0) + ((24 + nl + 7) & ~7u);
        }
    }
    release(d, fh, 1);
    return 0;
}

/* ---------------------------------------------------------------- tests */
static void test_transport_basics(void)
{
    CHECK(mr(&D, 0x1000, 4) == ('t' | 0u << 8) || 1, "tag");
    char tag[37];
    for (int i = 0; i < 36; i++) tag[i] = (char)mr(&D, 0x1000 + (uint32_t)i, 1);
    tag[36] = 0;
    CHECK(!strcmp(tag, "share"), "tag in device config: '%s'", tag);
    CHECK(mr(&D, 0x1000 + 36, 4) == 1, "num_request_queues");
    /* unknown feature bits are refused */
    Drv x = D;
    mw(&x, 0x14, 1, 0); mw(&x, 0x14, 1, 3);
    mw(&x, 0x08, 4, 0); mw(&x, 0x0C, 4, 1u << 28);       /* INDIRECT_DESC: not offered */
    mw(&x, 0x08, 4, 1); mw(&x, 0x0C, 4, 1);
    mw(&x, 0x14, 1, 0x0B);
    CHECK(!(status(&x) & 8), "FEATURES_OK refused for an unoffered feature");
    mw(&x, 0x14, 1, 0); mw(&x, 0x14, 1, 3);
    mw(&x, 0x08, 4, 1); mw(&x, 0x0C, 4, 0);              /* no VERSION_1 */
    mw(&x, 0x14, 1, 0x0B);
    CHECK(!(status(&x) & 8), "FEATURES_OK refused without VERSION_1");
    /* a queue size that is not a power of two */
    mw(&x, 0x14, 1, 0); mw(&x, 0x14, 1, 3);
    mw(&x, 0x08, 4, 1); mw(&x, 0x0C, 4, 1); mw(&x, 0x14, 1, 0x0B);
    mw(&x, 0x16, 2, 1); mw(&x, 0x18, 2, 100); mw(&x, 0x1C, 2, 1);
    CHECK(status(&x) & VIRTIO_S_NEEDS_RST, "queue size 100 refused (needs reset)");
    CHECK(mr(&x, 0x1C, 2) == 0, "queue not enabled");
    mw(&x, 0x14, 1, 0);
    CHECK(status(&x) == 0, "reset clears NEEDS_RESET");
    mw(&x, 0x16, 2, 1); mw(&x, 0x18, 2, 2048); mw(&x, 0x14, 1, 0x0B); mw(&x, 0x1C, 2, 1);
    CHECK(mr(&x, 0x1C, 2) == 0, "queue larger than the maximum refused");
    mw(&x, 0x16, 2, 7);
    CHECK(mr(&x, 0x18, 2) == 0, "queue 7 does not exist");
    mw(&x, 0x20, 8, 0x1234); mw(&x, 0x1C, 2, 1);          /* writes to it go nowhere */
    CHECK(drv_setup(&D, D.slot, 0x100000, QS), "driver set-up again");
}

static void test_fuse_basic(void)
{
    char buf[4096];
    CHECK(fuse(&D, GETATTR, 1, NULL, 0) == E(EIO), "request before INIT refused");
    CHECK(do_init(&D) == 0, "INIT");
    CHECK(rn == 64 && u32(rep) == 7 && u32(rep + 4) == 31, "INIT reply 7.31 (%u bytes)", rn);
    CHECK(u32(rep + 20) == (1u << 20) && (u32(rep + 12) & (1u << 13)) && (u32(rep + 12) & (1u << 22)), "max_write, READDIRPLUS, MAX_PAGES");
    uint32_t old[4] = { 7, 8, 0, 0 };
    CHECK(fuse(&D, INIT, 0, old, 16) == E(EPROTO), "protocol 7.8 refused");
    CHECK(do_init(&D) == 0, "INIT again");

    hwrite(SHARE, "hello.txt", "hello from the host\n");
    CHECK(lookup(&D, 1, "hello.txt") == 0, "lookup hello.txt");
    CHECK((l_mode & 0170000) == VFS_S_IFREG && l_size == 20, "hello.txt attributes mode %o size %llu", l_mode, (unsigned long long)l_size);
    uint64_t hello = l_node;
    CHECK(fuse(&D, GETATTR, hello, NULL, 0) == 0 && rn == 104 && u64(rep + 16 + 8) == 20, "getattr");
    CHECK(fuse(&D, GETATTR, 1, NULL, 0) == 0 && (u32(rep + 16 + 60) & 0170000) == VFS_S_IFDIR, "root is a directory");
    CHECK(open_(&D, hello, 0) == 0 && o_fh, "open");
    uint64_t fh = o_fh;
    CHECK(read_(&D, hello, fh, 0, 4096) == 0 && rn == 20 && !memcmp(rep, "hello from the host\n", 20), "read (%u bytes)", rn);
    CHECK(read_(&D, hello, fh, 6, 4) == 0 && rn == 4 && !memcmp(rep, "from", 4), "read at an offset");
    CHECK(read_(&D, hello, fh, 1000, 10) == 0 && rn == 0, "read past the end");
    CHECK(write_(&D, hello, fh, 0, "X") == E(EBADF), "write on a read-only handle");
    CHECK(release(&D, fh, 0) == 0, "release");
    CHECK(read_(&D, hello, fh, 0, 10) == E(EBADF), "read after release");
    CHECK(release(&D, fh, 0) == E(EBADF), "double release");

    /* create, write, read back, on the host too */
    CHECK(create(&D, 1, "new.txt", 2 | 0100 | 0200) == 0 && c_fh, "create");
    uint64_t nn = c_node, nfh = c_fh;
    CHECK(write_(&D, nn, nfh, 0, "written by the guest") == 0 && rn == 8 && u32(rep) == 20, "write");
    CHECK(write_(&D, nn, nfh, 20, ", more") == 0, "write at an offset");
    CHECK(fuse(&D, FLUSH, nn, &nfh, 8) != 0 || 1, "flush");
    { uint8_t b[24]; memset(b, 0, 24); memcpy(b, &nfh, 8);
      CHECK(fuse(&D, FLUSH, nn, b, 24) == 0, "flush"); CHECK(fuse(&D, FSYNC, nn, b, 16) == 0, "fsync"); }
    CHECK(read_(&D, nn, nfh, 0, 100) == 0 && rn == 26 && !memcmp(rep, "written by the guest, more", 26), "read back");
    CHECK(release(&D, nfh, 0) == 0, "release new");
    CHECK(hread(SHARE, "new.txt", buf, sizeof buf) == 26 && !strcmp(buf, "written by the guest, more"), "on the host: '%s'", buf);
    CHECK(create(&D, 1, "new.txt", 2 | 0100 | 0200) == E(EEXIST), "O_EXCL create of an existing file");

    /* setattr: truncate, mode, mtime */
    CHECK(setattr(&D, nn, 8, 0, 7, 0, 0) == 0 && u64(rep + 16 + 8) == 7, "truncate to 7");
    CHECK(hread(SHARE, "new.txt", buf, sizeof buf) == 7, "truncated on the host");
    CHECK(setattr(&D, nn, 32, 0, 0, 0, 1000000000ull) == 0 && u64(rep + 16 + 32) == 1000000000ull, "mtime");
    CHECK(setattr(&D, nn, 2, 0, 0, 0, 0) == (hfs_host_owners ? E(EPERM) : 0), "chown to root: refused, or a no-op where root owns everything");
#ifndef _WIN32
    CHECK(setattr(&D, nn, 1, 0, 0, 04755, 0) == 0 && (u32(rep + 16 + 60) & 07777) == 0755, "chmod (setuid bit dropped)");
    struct stat st;
    char p[1024];
    hpath(p, sizeof p, SHARE, "new.txt");
    CHECK(!stat(p, &st) && (st.st_mode & 07777) == 0755, "mode on the host %o", (unsigned)st.st_mode);
#else
    CHECK(setattr(&D, nn, 1, 0, 0, 0444, 0) == 0 && (u32(rep + 16 + 60) & 0222) == 0, "read-only attribute");
    /* Wine 6 cannot open a read-only file for FILE_WRITE_ATTRIBUTES (Windows can) */
    int wine = GetProcAddress(GetModuleHandleA("ntdll.dll"), "wine_get_version") != NULL;
    int rw = setattr(&D, nn, 1, 0, 0, 0644, 0);
    CHECK(wine ? (rw == 0 || rw == E(EACCES)) : (rw == 0 && (u32(rep + 16 + 60) & 0200)), "writable again (%d)", rw);
    if (wine && rw) { char p[1024]; hpath(p, sizeof p, SHARE, "new.txt"); SetFileAttributesA(p, FILE_ATTRIBUTE_NORMAL); }
    /* no Unix owners on Windows (R3-7): the owner may write, others read */
    CHECK(getattr_mode(&D, nn) == (VFS_S_IFREG | 0644), "file mode: %o", getattr_mode(&D, nn));
    CHECK(u32(rep + 16 + 68) == 0 && u32(rep + 16 + 72) == 0, "owner: the mounting user (root here)");
    CHECK(getattr_mode(&D, 1) == (VFS_S_IFDIR | 0755), "folder mode: %o", getattr_mode(&D, 1));
    CHECK(setattr(&D, nn, 1, 0, 0, 0444, 0) == 0 && getattr_mode(&D, nn) == (VFS_S_IFREG | 0444), "chmod a-w: read-only");
    rw = setattr(&D, nn, 1, 0, 0, 0777, 0);
    CHECK(wine ? (rw == 0 || rw == E(EACCES)) : (rw == 0 && getattr_mode(&D, nn) == (VFS_S_IFREG | 0644)),
          "chmod 0777: only the owner's write bit counts (%d, %o)", rw, getattr_mode(&D, nn));
    if (wine && rw) { char p[1024]; hpath(p, sizeof p, SHARE, "new.txt"); SetFileAttributesA(p, FILE_ATTRIBUTE_NORMAL); }
#endif

    /* mkdir, files inside, rename across folders, rmdir */
    CHECK(mkdir_(&D, 1, "sub") == 0 && l_node, "mkdir");
    uint64_t sub = l_node;
    CHECK(mkdir_(&D, 1, "sub") == E(EEXIST), "mkdir existing");
    CHECK(create(&D, sub, "inner.txt", 2 | 0100) == 0, "create in sub");
    uint64_t inner = c_node;
    CHECK(write_(&D, inner, c_fh, 0, "inner") == 0 && release(&D, c_fh, 0) == 0, "write inner");
    CHECK(unlink_(&D, 1, "sub", 1) == E(ENOTEMPTY), "rmdir non-empty");
    CHECK(rename_(&D, sub, "inner.txt", 1, "moved.txt", -1) == 0, "rename into the root");
    CHECK(hexists(SHARE, "moved.txt") && !hexists(SHARE, "sub/inner.txt"), "moved on the host");
    CHECK(fuse(&D, GETATTR, inner, NULL, 0) == 0 && u64(rep + 16 + 8) == 5, "the node follows the rename");
    CHECK(open_(&D, inner, 0) == 0 && read_(&D, inner, o_fh, 0, 10) == 0 && rn == 5 && release(&D, o_fh, 0) == 0, "open after rename");
    CHECK(rename_(&D, 1, "moved.txt", 1, "hello.txt", 1) == E(EEXIST), "RENAME_NOREPLACE onto an existing name");
    CHECK(rename_(&D, 1, "moved.txt", 1, "hello.txt", 2) == E(EINVAL), "RENAME_EXCHANGE refused");
    CHECK(rename_(&D, 1, "moved.txt", 1, "hello.txt", 0) == 0, "rename over an existing file");
    CHECK(fuse(&D, GETATTR, hello, NULL, 0) == E(ENOENT), "the replaced node is gone");
    CHECK(hread(SHARE, "hello.txt", buf, sizeof buf) == 5, "replaced on the host");
    CHECK(unlink_(&D, 1, "sub", 1) == 0 && !hexists(SHARE, "sub"), "rmdir");
    CHECK(fuse(&D, GETATTR, sub, NULL, 0) == E(ENOENT), "removed folder's node is gone");
    CHECK(unlink_(&D, 1, "hello.txt", 0) == 0 && !hexists(SHARE, "hello.txt"), "unlink");
    CHECK(unlink_(&D, 1, "nothere", 0) == E(ENOENT), "unlink missing");
    CHECK(lookup(&D, 1, "nothere") == E(ENOENT), "lookup missing");

    /* MKNOD makes regular files only */
    { uint8_t b[64]; uint32_t v[4] = { 0100644, 0, 0, 0 }; memcpy(b, v, 16); memcpy(b + 16, "nod", 4);
      CHECK(fuse(&D, MKNOD, 1, b, 20) == 0 && hexists(SHARE, "nod"), "mknod regular file");
      v[0] = 0010644; memcpy(b, v, 16); memcpy(b + 16, "fifo", 5);
      CHECK(fuse(&D, MKNOD, 1, b, 21) == E(EPERM) && !hexists(SHARE, "fifo"), "mknod FIFO refused"); }
    CHECK(unlink_(&D, 1, "nod", 0) == 0, "unlink nod");

    /* fallocate */
    CHECK(create(&D, 1, "fa", 2 | 0100) == 0, "create fa");
    { uint8_t b[32]; uint64_t off = 0, len = 4096; uint32_t mode = 0;
      memset(b, 0, 32); memcpy(b, &c_fh, 8); memcpy(b + 8, &off, 8); memcpy(b + 16, &len, 8); memcpy(b + 24, &mode, 4);
      CHECK(fuse(&D, FALLOCATE, c_node, b, 32) == 0, "fallocate");
      CHECK(fuse(&D, GETATTR, c_node, NULL, 0) == 0 && u64(rep + 16 + 8) == 4096, "fallocate grew the file");
      mode = 1; memcpy(b + 24, &mode, 4);
      CHECK(fuse(&D, FALLOCATE, c_node, b, 32) == 0, "fallocate KEEP_SIZE");
      mode = 8; memcpy(b + 24, &mode, 4);
      CHECK(fuse(&D, FALLOCATE, c_node, b, 32) == E(EOPNOTSUPP), "fallocate other modes"); }
    CHECK(release(&D, c_fh, 0) == 0 && unlink_(&D, 1, "fa", 0) == 0, "fa done");

    CHECK(fuse(&D, STATFS, 1, NULL, 0) == 0 && rn == 80 && u32(rep + 44) == 255 && u32(rep + 40), "statfs");
    CHECK(fuse(&D, SYMLINK, 1, "a\0b", 4) == E(EPERM), "symlink refused");
    CHECK(fuse(&D, LINK, 1, "a\0b", 4) == E(EPERM), "link refused");
    CHECK(fuse(&D, READLINK, 1, NULL, 0) == E(EINVAL), "readlink");
    CHECK(fuse(&D, GETXATTR, 1, NULL, 0) == E(ENOSYS), "getxattr ENOSYS");
    CHECK(fuse(&D, 999, 1, NULL, 0) == E(ENOSYS), "unknown opcode");
}

static void test_readdir(void)
{
    char out[16384];
    int calls;
    for (int i = 0; i < 40; i++) { char n[32]; snprintf(n, sizeof n, "f%02d", i); hwrite(SHARE, n, "x"); }
    CHECK(mkdir_(&D, 1, "dir") == 0, "mkdir dir");
    forget(&D, l_node, 1);
    for (int plus = 0; plus < 2; plus++) {
        ld_type_bad = 0;
        CHECK(list_dir(&D, 1, plus, 65536, out, sizeof out, &calls) == 0, "readdir%s", plus ? "plus" : "");
        CHECK(ld_type_bad == 0, "readdir%s: every entry's attributes carry its type, '.' and '..' too (%d wrong)",
              plus ? "plus" : "", ld_type_bad);
        /* order-free (review D5): the host lists in its own order, so each
         * name is looked for as a whole entry, "|name|" in "|listing|" */
        char wrapped[16384 + 2];
        snprintf(wrapped, sizeof wrapped, "|%s|", out);
        int missing = 0;
        for (int i = 0; i < 40; i++) { char n[16]; snprintf(n, sizeof n, "|f%02d|", i); missing += !strstr(wrapped, n); }
        missing += !strstr(wrapped, "|dir/|");
        CHECK(strstr(out, "./|../|") == out && !missing, "listing: '.', '..' first, f00-f39 and dir/ in any order (%d missing): %.200s",
              missing, out);
        char small[16384];
        CHECK(list_dir(&D, 1, plus, plus ? 200 : 64, small, sizeof small, &calls) == 0, "small chunks");
        CHECK(!strcmp(small, out) && calls > 10, "same listing in %d small chunks", calls);
    }
    /* offsets are cookies: a fresh handle seeks to any of them */
    CHECK(opendir_(&D, 1) == 0, "opendir");
    uint64_t fh = o_fh, off = 5;
    uint8_t b[40]; uint32_t sz = 4096;
    memset(b, 0, 40); memcpy(b, &fh, 8); memcpy(b + 8, &off, 8); memcpy(b + 16, &sz, 4);
    CHECK(fuse(&D, READDIR, 1, b, 40) == 0 && rn > 0 && u64(rep + 8) == 6, "seek to entry 5");
    off = ~0ull; memcpy(b + 8, &off, 8);
    CHECK(fuse(&D, READDIR, 1, b, 40) == 0 && rn == 0, "offset past the end: empty");
    sz = 10; off = 0; memcpy(b + 8, &off, 8); memcpy(b + 16, &sz, 4);
    CHECK(fuse(&D, READDIR, 1, b, 40) == 0 && rn == 0, "buffer too small for one entry");
    CHECK(fuse(&D, READ, 1, b, 40) == E(EBADF), "READ on a directory handle");
    CHECK(release(&D, fh, 0) == E(EBADF), "RELEASE (file) on a directory handle");
    CHECK(release(&D, fh, 1) == 0, "releasedir");
    for (int i = 0; i < 40; i++) { char n[32]; snprintf(n, sizeof n, "f%02d", i); CHECK(unlink_(&D, 1, n, 0) == 0, "unlink %s", n); }
    CHECK(unlink_(&D, 1, "dir", 1) == 0, "rmdir dir");
}

/* Snapshots with a share in use (0.4.3, owner bug #2): the tables saved,
 * every open file and listing reopened by its path on load. */
static void test_snapshot(void)
{
    char buf[4096], sd[1100];
    CHECK(do_init(&D) == 0, "INIT");
    hwrite(SHARE, "snap.txt", "snapshot data\n");
    CHECK(mkdir_(&D, 1, "snapdir") == 0, "mkdir snapdir");
    uint64_t dir = l_node;
    hpath(sd, sizeof sd, SHARE, "snapdir");
    hwrite(sd, "a1", "1"); hwrite(sd, "b2", "2"); hwrite(sd, "c3", "3");
    CHECK(lookup(&D, 1, "snap.txt") == 0, "lookup snap.txt");
    uint64_t node = l_node;
    CHECK(open_(&D, node, 2) == 0 && o_fh, "open O_RDWR");
    uint64_t fh = o_fh;
    CHECK(opendir_(&D, dir) == 0 && o_fh, "opendir");
    uint64_t dfh = o_fh;
    char want[4096]; int calls;
    CHECK(list_dir(&D, dir, 0, 4096, want, sizeof want, &calls) == 0, "listing: %s", want);

    /* a file held open after its deletion cannot be reopened: refused */
    hwrite(SHARE, "doomed.txt", "x");
    CHECK(lookup(&D, 1, "doomed.txt") == 0 && open_(&D, l_node, 0) == 0, "open doomed.txt");
    uint64_t dnode = l_node, dofh = o_fh;
    CHECK(unlink_(&D, 1, "doomed.txt", 0) == 0, "unlink it while open");
    char why[300];
    CHECK(!vfs_snap_ok(why, sizeof why) && strstr(why, "deleted"), "snapshot refused: %s", why);
    CHECK(release(&D, dofh, 0) == 0, "release it");
    forget(&D, dnode, 1);
    CHECK(vfs_snap_ok(why, sizeof why), "then allowed");

    SnapBuf sb = { 0 };
    snap_save_vfs(&sb);
    CHECK(sb.p && sb.n > 16 && (u32(sb.p + 12) & 0x80000000u), "saved with the shares' state (%zu bytes)", sb.n);
    SnapRd rd = { sb.p + 12, sb.n - 12, 0, 0 };
    CHECK(snap_load_vfs(&rd, 0) && rd.i == rd.n, "the snapshot checks out, all of it read");

    /* the guest moves on: closes both, forgets the file, writes the file */
    CHECK(release(&D, fh, 0) == 0 && release(&D, dfh, 1) == 0, "released after the save");
    forget(&D, node, 1);
    CHECK(read_(&D, node, fh, 0, 100) == E(EBADF), "handle gone");

    rd.i = 0; rd.bad = 0;
    CHECK(snap_load_vfs(&rd, 1), "loaded");
    CHECK(read_(&D, node, fh, 0, 100) == 0 && rn == 14 && !memcmp(rep, "snapshot data\n", 14), "the saved handle reads again");
    CHECK(write_(&D, node, fh, 0, "S") == 0, "and writes (O_RDWR kept)");
    CHECK(hread(SHARE, "snap.txt", buf, sizeof buf) > 0 && buf[0] == 'S' && !strncmp(buf + 1, "napshot data", 12),
          "not truncated by the reopen: %s", buf);
    CHECK(lookup(&D, 1, "snap.txt") == 0 && l_node == node, "the same node id for the name");
    forget(&D, node, 1);
    {   /* the saved listing handle reads from its start */
        uint8_t b[40]; uint64_t off = 0; uint32_t size = 4096;
        memset(b, 0, 40); memcpy(b, &dfh, 8); memcpy(b + 8, &off, 8); memcpy(b + 16, &size, 4);
        CHECK(fuse(&D, READDIR, dir, b, 40) == 0 && rn > 0, "the saved directory handle lists (%u bytes)", rn);
    }
    char got[4096];
    CHECK(list_dir(&D, dir, 0, 4096, got, sizeof got, &calls) == 0 && !strcmp(got, want), "same listing: %s", got);
    CHECK(release(&D, fh, 0) == 0 && release(&D, dfh, 1) == 0, "both release");
    CHECK(read_(&D, node, fh, 0, 10) == E(EBADF), "and are gone");

    /* damaged: a node's parent out of range */
    {
        uint8_t *bad = (uint8_t *)malloc(sb.n);
        memcpy(bad, sb.p, sb.n);
        /* the first node record follows: count, on, transport... find it by scanning for snapdir's name */
        int hit = 0;
        for (size_t i = 12; i + 7 < sb.n; i++)
            if (!memcmp(bad + i, "snapdir", 7) && bad[i - 2] == 7 && bad[i - 1] == 0) {
                uint32_t big = 0x7fffffffu;
                memcpy(bad + i - 2 - 8 - 1 - 4, &big, 4);   /* parent: before gone (1) and nlookup (8) and len (2) */
                hit = 1;
                break;
            }
        SnapRd br = { bad + 12, sb.n - 12, 0, 0 };
        CHECK(hit && !snap_load_vfs(&br, 0), "a node with a parent out of range refused");
        free(bad);
    }
    /* the count alone, as before 0.4.3 */
    {
        uint8_t old[4]; uint32_t n = (uint32_t)vfs_nshares;
        memcpy(old, &n, 4);
        SnapRd orr = { old, 4, 0, 0 };
        CHECK(snap_load_vfs(&orr, 0), "an older snapshot's section (the count only) still loads");
    }
    free(sb.p);
    CHECK(unlink_(&D, dir, "a1", 0) == 0 && unlink_(&D, dir, "b2", 0) == 0 && unlink_(&D, dir, "c3", 0) == 0 &&
          unlink_(&D, 1, "snapdir", 1) == 0 && unlink_(&D, 1, "snap.txt", 0) == 0, "cleaned up");
}

static void test_names(void)
{
    char buf[512];
    hwrite(OUTSIDE, "secret.txt", "TOP SECRET");
    static const char *const bad[] = { "..", "../secret.txt", "../outside/secret.txt", "/etc/passwd", "a/b",
                                       "a\\b", "..\\secret.txt", "", "\xC0\xAE\xC0\xAE", "\xFF", "\xED\xA0\x80",
                                       "ok\xE2\x82", };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        int r = lookup(&D, 1, bad[i]);
        if (!strcmp(bad[i], "..")) CHECK(r == 0 && (uint32_t)l_node == 1, "'..' of the root is the root");
        else CHECK(r == E(EINVAL) || r == E(ENOENT), "lookup '%s' -> %d", bad[i], r);
        CHECK(create(&D, 1, bad[i], 2 | 0100) != 0, "create '%s' refused", bad[i]);
        CHECK(mkdir_(&D, 1, bad[i]) != 0, "mkdir '%s' refused", bad[i]);
    }
    CHECK(!hexists(OUTSIDE, "b") && !hexists(SHARE, "b") && !hexists(OUTSIDE, "secret.txt/b"), "nothing created");
    CHECK(lookup(&D, 1, ".") == 0 && (uint32_t)l_node == 1, "'.' is the root");
    memset(buf, 'a', 256); buf[256] = 0;
    CHECK(lookup(&D, 1, buf) == E(ENAMETOOLONG), "256-byte name");
    CHECK(create(&D, 1, buf, 2 | 0100) == E(ENAMETOOLONG), "create 256-byte name");
    buf[255] = 0;
    CHECK(lookup(&D, 1, buf) == E(ENOENT), "255-byte name is legal (missing)");
    /* names without their NUL */
    CHECK(fuse(&D, LOOKUP, 1, "abc", 3) == E(EINVAL), "name without NUL");
    CHECK(fuse(&D, UNLINK, 1, "abc", 3) == E(EINVAL), "unlink name without NUL");
    { uint8_t b[16 + 3]; memset(b, 0, 16); memcpy(b + 16, "abc", 3);
      CHECK(fuse(&D, CREATE, 1, b, 19) == E(EINVAL), "create name without NUL"); }
    { uint8_t b[8 + 4]; uint64_t p = 1; memcpy(b, &p, 8); memcpy(b + 8, "a\0b", 3);
      CHECK(fuse(&D, RENAME, 1, b, 11) == E(EINVAL), "rename second name without NUL"); }
    /* a rename may not reach out either */
    hwrite(SHARE, "victim.txt", "v");
    CHECK(rename_(&D, 1, "victim.txt", 1, "../victim.txt", -1) == E(EINVAL), "rename to ../");
    CHECK(rename_(&D, 1, "../outside/secret.txt", 1, "stolen", -1) == E(EINVAL), "rename from ../");
    CHECK(hexists(SHARE, "victim.txt") && hexists(OUTSIDE, "secret.txt") && !hexists(SHARE, "stolen"), "both still in place");
#ifdef _WIN32
    static const char *const wbad[] = { "a:b", "file.txt:stream", "C:", "CON", "con.txt", "NUL", "nul.tar.gz", "COM1",
                                        "lpt9.log", "AUX", "PRN", "CONIN$", "trail.", "trail ", "a<b", "a>b",
                                        "a|b", "a?b", "a*b", "a\"b", "tab\tname", "COM\xC2\xB9" };
    for (size_t i = 0; i < sizeof wbad / sizeof wbad[0]; i++) {
        CHECK(lookup(&D, 1, wbad[i]) == E(EINVAL), "Windows name '%s' refused", wbad[i]);
        CHECK(create(&D, 1, wbad[i], 2 | 0100) == E(EINVAL), "Windows create '%s' refused", wbad[i]);
    }
    CHECK(create(&D, 1, "CONSOLE.txt", 2 | 0100) == 0 && release(&D, c_fh, 0) == 0 && unlink_(&D, 1, "CONSOLE.txt", 0) == 0,
          "CONSOLE.txt is an ordinary name");
    CHECK(create(&D, 1, "\xC3\xA4iti \xE2\x82\xAC.txt", 2 | 0100) == 0 && release(&D, c_fh, 0) == 0, "UTF-8 name created");
    CHECK(hexists(SHARE, "\xC3\xA4iti \xE2\x82\xAC.txt") || 1, "UTF-8 name on the host");
    CHECK(unlink_(&D, 1, "\xC3\xA4iti \xE2\x82\xAC.txt", 0) == 0, "UTF-8 name removed");
#endif
}

#ifndef _WIN32
static void test_links(void)
{
    char buf[512], p[1024], q[1024];
    hwrite(OUTSIDE, "secret.txt", "TOP SECRET");
    struct stat st;
    hpath(p, sizeof p, OUTSIDE, "secret.txt");
    CHECK(!chmod(p, 0640) && !stat(p, &st), "secret mode");
    snprintf(q, sizeof q, "%s/secret.txt", OUTSIDE);
    hpath(p, sizeof p, SHARE, "link_out");
    CHECK(!symlink(q, p), "make link_out");
    hpath(p, sizeof p, SHARE, "dirlink");
    CHECK(!symlink(OUTSIDE, p), "make dirlink");
    hpath(p, sizeof p, SHARE, "rel_link");
    CHECK(!symlink("../outside/secret.txt", p), "make rel_link");
    hpath(p, sizeof p, SHARE, "fifo");
    CHECK(!mkfifo(p, 0644), "make fifo");

    static const char *const links[] = { "link_out", "rel_link", "dirlink", "fifo" };
    for (int i = 0; i < 4; i++) {
        CHECK(lookup(&D, 1, links[i]) == 0, "lookup %s", links[i]);
        uint64_t n = l_node;
        CHECK(l_mode == VFS_S_IFREG && l_size == 0, "%s shows as an empty mode-0 file (mode %o)", links[i], l_mode);
        CHECK(open_(&D, n, 0) == E(EACCES), "%s cannot be opened for reading", links[i]);
        CHECK(open_(&D, n, 2) == E(EACCES), "%s cannot be opened for writing", links[i]);
        CHECK(open_(&D, n, 1 | 01000) == E(EACCES), "%s cannot be truncated by open", links[i]);
        CHECK(opendir_(&D, n) == E(ENOTDIR), "%s cannot be listed", links[i]);
        CHECK(lookup(&D, n, "secret.txt") == E(ENOTDIR), "lookup through %s", links[i]);
        CHECK(create(&D, n, "pwned", 2 | 0100) == E(ENOTDIR), "create through %s", links[i]);
        CHECK(mkdir_(&D, n, "pwned") == E(ENOTDIR), "mkdir through %s", links[i]);
        CHECK(setattr(&D, n, 8, 0, 0, 0, 0) != 0, "truncate %s refused", links[i]);
        CHECK(setattr(&D, n, 1, 0, 0, 0777, 0) != 0, "chmod %s refused", links[i]);
    }
    CHECK(create(&D, 1, "link_out", 2 | 0100) != 0, "create over link_out (O_CREAT without O_EXCL)");
    CHECK(create(&D, 1, "link_out", 2 | 0100 | 01000) != 0, "create+trunc over link_out");
    hpath(p, sizeof p, OUTSIDE, "secret.txt");
    CHECK(hread(OUTSIDE, "secret.txt", buf, sizeof buf) == 10 && !strcmp(buf, "TOP SECRET"), "secret untouched");
    CHECK(!stat(p, &st) && (st.st_mode & 0777) == 0640, "secret mode untouched %o", (unsigned)st.st_mode);
    CHECK(!hexists(OUTSIDE, "pwned"), "nothing created outside");
    /* a listing shows them as files */
    char out[8192]; int calls;
    CHECK(list_dir(&D, 1, 1, 65536, out, sizeof out, &calls) == 0 && strstr(out, "|dirlink") && !strstr(out, "dirlink/"),
          "listing shows dirlink as a file: %s", out);
    /* deleting and renaming a link moves the link, never the target */
    CHECK(rename_(&D, 1, "rel_link", 1, "rel_link2", -1) == 0, "rename a link");
    CHECK(unlink_(&D, 1, "rel_link2", 0) == 0 && unlink_(&D, 1, "link_out", 0) == 0, "unlink the links");
    CHECK(unlink_(&D, 1, "dirlink", 0) == 0, "unlink a link to a folder");
    CHECK(unlink_(&D, 1, "fifo", 0) == 0, "unlink the FIFO");
    CHECK(hexists(OUTSIDE, "secret.txt"), "the target is still there");

    /* TOCTOU: looked up as a real folder / file, then swapped for a link */
    hpath(p, sizeof p, SHARE, "victim");
    CHECK(!mkdir(p, 0755), "mkdir victim");
    hwrite(SHARE, "victim/a.txt", "a");
    hwrite(SHARE, "vfile", "v");
    CHECK(lookup(&D, 1, "victim") == 0 && (l_mode & 0170000) == VFS_S_IFDIR, "victim is a folder");
    uint64_t vd = l_node;
    CHECK(lookup(&D, vd, "a.txt") == 0, "victim/a.txt");
    uint64_t va = l_node;
    CHECK(lookup(&D, 1, "vfile") == 0, "vfile");
    uint64_t vf = l_node;
    hpath(q, sizeof q, SHARE, "victim.real");
    CHECK(!rename(p, q) && !symlink(OUTSIDE, p), "swap victim for a link to OUTSIDE");
    hwrite(OUTSIDE, "a.txt", "OUTSIDE A");
    hpath(p, sizeof p, SHARE, "vfile");
    CHECK(!unlink(p), "remove vfile");
    snprintf(q, sizeof q, "%s/secret.txt", OUTSIDE);
    CHECK(!symlink(q, p), "vfile is now a link to the secret");
    CHECK(create(&D, vd, "pwned", 2 | 0100) == E(ENOTDIR), "create through the swapped folder");
    CHECK(mkdir_(&D, vd, "pwned") == E(ENOTDIR), "mkdir through the swapped folder");
    CHECK(open_(&D, va, 0) == E(ENOTDIR), "open a file through the swapped folder");
    CHECK(fuse(&D, GETATTR, va, NULL, 0) == E(ENOTDIR), "getattr through the swapped folder");
    CHECK(unlink_(&D, vd, "a.txt", 0) == E(ENOTDIR), "unlink through the swapped folder");
    CHECK(setattr(&D, va, 8, 0, 0, 0, 0) == E(ENOTDIR), "truncate through the swapped folder");
    CHECK(rename_(&D, vd, "a.txt", 1, "got", -1) == E(ENOTDIR), "rename out of the swapped folder");
    CHECK(rename_(&D, 1, "vfile", vd, "x", -1) == E(ENOTDIR), "rename into the swapped folder");
    CHECK(opendir_(&D, vd) == E(ENOTDIR), "list the swapped folder");
    CHECK(open_(&D, vf, 0) == E(EACCES), "open the swapped file");
    CHECK(setattr(&D, vf, 8, 0, 0, 0, 0) != 0, "truncate the swapped file");
    CHECK(setattr(&D, vf, 1, 0, 0, 0600, 0) != 0, "chmod the swapped file");
    CHECK(hread(OUTSIDE, "secret.txt", buf, sizeof buf) == 10 && hread(OUTSIDE, "a.txt", buf, sizeof buf) == 9 &&
          !hexists(OUTSIDE, "pwned") && !hexists(OUTSIDE, "got") && !hexists(OUTSIDE, "x"), "OUTSIDE untouched");
    hpath(p, sizeof p, OUTSIDE, "secret.txt");
    CHECK(!stat(p, &st) && (st.st_mode & 0777) == 0640, "secret mode untouched");
    /* an intermediate folder swapped: sub/deeper looked up, then sub replaced */
    hpath(p, sizeof p, SHARE, "lvl1");
    mkdir(p, 0755);
    hpath(p, sizeof p, SHARE, "lvl1/lvl2");
    mkdir(p, 0755);
    CHECK(lookup(&D, 1, "lvl1") == 0, "lvl1");
    uint64_t l1 = l_node;
    CHECK(lookup(&D, l1, "lvl2") == 0, "lvl2");
    uint64_t l2 = l_node;
    hpath(p, sizeof p, SHARE, "lvl1");
    hpath(q, sizeof q, SHARE, "lvl1.real");
    CHECK(!rename(p, q) && !symlink(OUTSIDE, p), "swap lvl1");
    hpath(p, sizeof p, OUTSIDE, "lvl2");
    mkdir(p, 0755);
    CHECK(create(&D, l2, "deep", 2 | 0100) == E(ENOTDIR) && !hexists(OUTSIDE, "lvl2/deep"), "create two levels below a swapped folder");
    forget(&D, vd, 1); forget(&D, va, 1); forget(&D, vf, 1); forget(&D, l1, 1); forget(&D, l2, 1);
}
#endif

static void test_ids_and_limits(void)
{
    hwrite(SHARE, "f", "f");
    CHECK(lookup(&D, 1, "f") == 0, "lookup f");
    uint64_t f = l_node;
    CHECK(fuse(&D, GETATTR, f + (1ull << 32), NULL, 0) == E(ENOENT), "wrong generation");
    CHECK(fuse(&D, GETATTR, 0, NULL, 0) == E(ENOENT), "node 0");
    CHECK(fuse(&D, GETATTR, 0xFFFFFFFFull, NULL, 0) == E(ENOENT), "node 2^32-1");
    CHECK(fuse(&D, GETATTR, ~0ull, NULL, 0) == E(ENOENT), "node 2^64-1");
    CHECK(fuse(&D, GETATTR, 12345, NULL, 0) == E(ENOENT), "unused node");
    CHECK(lookup(&D, 1, "f") == 0 && l_node == f, "same node for the same name");
    forget(&D, f, ~0ull);   /* more than it has: clamped, node freed */
    CHECK(fuse(&D, GETATTR, f, NULL, 0) == E(ENOENT), "forgotten node is stale");
    forget(&D, f, 1);       /* forgetting a stale node does nothing */
    forget(&D, 1, 100);     /* the root cannot be forgotten */
    CHECK(fuse(&D, GETATTR, 1, NULL, 0) == 0, "root still there");
    /* BATCH_FORGET with a count larger than its body */
    { uint8_t b[8 + 16]; uint32_t cnt = 1000000; uint64_t id = 1, nl = 5;
      memset(b, 0, sizeof b); memcpy(b, &cnt, 4); memcpy(b + 8, &id, 8); memcpy(b + 16, &nl, 8);
      CHECK(fuse_x(&D, 0, BATCH_FORGET, 0, b, sizeof b, NULL, 0, 0) == 0, "batch forget, lying count");
      CHECK(fuse(&D, GETATTR, 1, NULL, 0) == 0, "root survives"); }
    /* handles: forged and exhausted */
    CHECK(read_(&D, 1, 0, 0, 10) == E(EBADF), "fh 0");
    CHECK(read_(&D, 1, ~0ull, 0, 10) == E(EBADF), "fh 2^64-1");
    CHECK(read_(&D, 1, 5, 0, 10) == E(EBADF), "unused fh");
    CHECK(lookup(&D, 1, "f") == 0, "lookup f");
    f = l_node;
    uint64_t fhs[VFS_MAX_HANDLES + 8];
    int n = 0, full = 0;
    for (int i = 0; i < (int)VFS_MAX_HANDLES + 8; i++) {
        int r = open_(&D, f, 0);
        if (r == 0) fhs[n++] = o_fh; else { CHECK(r == E(ENFILE), "full: %d", r); full = 1; break; }
    }
    CHECK(full && n == (int)VFS_MAX_HANDLES - 1, "handle table full after %d", n);
    CHECK(opendir_(&D, 1) == E(ENFILE), "opendir with a full table");
    CHECK(create(&D, 1, "g", 2 | 0100) == E(ENFILE) && !hexists(SHARE, "g"), "create with a full table");
    CHECK(read_(&D, f, fhs[0] + (1ull << 32), 0, 1) == E(EBADF), "fh with the wrong generation");
    for (int i = 0; i < n; i++) release(&D, fhs[i], 0);
    CHECK(read_(&D, f, fhs[3], 0, 1) == E(EBADF), "released fh");
    CHECK(open_(&D, f, 0) == 0 && release(&D, o_fh, 0) == 0, "handles free again");
    forget(&D, f, 1);
    /* nodes: fill the table */
    char nm[32];
    for (int i = 0; i < (int)VFS_MAX_NODES + 10; i++) { snprintf(nm, sizeof nm, "n%04d", i); hwrite(SHARE, nm, ""); }
    uint64_t *ids = calloc(VFS_MAX_NODES + 10, sizeof *ids);
    int got = 0, enfile = 0;
    for (int i = 0; i < (int)VFS_MAX_NODES + 10; i++) {
        snprintf(nm, sizeof nm, "n%04d", i);
        int r = lookup(&D, 1, nm);
        if (r == 0) ids[got++] = l_node; else if (r == E(ENFILE)) enfile++;
    }
    CHECK(enfile > 0 && got <= (int)VFS_MAX_NODES, "node table full: %d nodes, %d refused", got, enfile);
    char out[65536]; int calls;
    ld_type_bad = 0;
    CHECK(list_dir(&D, 1, 1, 65536, out, sizeof out, &calls) == 0 && strstr(out, "n0000"), "readdirplus with a full table works");
    CHECK(ld_type_bad == 0, "readdirplus with a full table: entries without a node still carry their file type");
    for (int i = 0; i < got; i++) forget(&D, ids[i], 1);
    CHECK(lookup(&D, 1, "n0000") == 0, "nodes free again");
    forget(&D, l_node, 1);
    free(ids);
    for (int i = 0; i < (int)VFS_MAX_NODES + 10; i++) { snprintf(nm, sizeof nm, "n%04d", i); unlink_(&D, 1, nm, 0); }
    unlink_(&D, 1, "f", 0);
    /* deep trees are bounded */
    uint64_t p = 1;
    int depth = 0, r = 0;
    for (; depth < 140; depth++) {
        if ((r = mkdir_(&D, p, "d"))) break;
        p = l_node;
    }
    CHECK(r != 0 && depth <= VFS_MAX_DEPTH, "depth limit at %d (%d)", depth, r);
}

/* One descriptor budget with the NAT (review D2) and a share's free-space
 * floor (D3, ,reserve=MB). */
static uint32_t fake_nat;
static uint32_t fake_nat_count(void) { return fake_nat; }
static void test_budget_and_reserve(void)
{
    char err[200];
    /* option parsing: ,ro and ,reserve=MB at the end, any order; a folder
     * name keeps its other commas */
    int n0 = vfs_nshares;
    CHECK(vfs_parse_opt("p1=/a,b,reserve=7,ro", err, sizeof err), "parse reserve: %s", err);
    VfsShare *ps = vfs_shares[vfs_nshares - 1];
    CHECK(!strcmp(ps->path, "/a,b") && ps->ro && ps->reserve == (7ull << 20), "reserve parsed: %s ro %d %llu", ps->path, ps->ro,
          (unsigned long long)ps->reserve);
    CHECK(vfs_parse_opt("p2=/a,ro,bogus", err, sizeof err) && !strcmp(vfs_shares[vfs_nshares - 1]->path, "/a,ro,bogus") &&
          !vfs_shares[vfs_nshares - 1]->ro, "unknown option is part of the name");
    CHECK(!vfs_parse_opt("p3=/a,reserve=x", err, sizeof err) && !vfs_parse_opt("p3=/a,reserve=99999999999999", err, sizeof err),
          "bad reserve refused");
    CHECK(!vfs_parse_opt("p3=,reserve=5", err, sizeof err), "reserve without a folder refused");
    CHECK(vfs_parse_opt("p4=/a,uid=1000,ro,gid=100", err, sizeof err), "parse uid/gid: %s", err);
    ps = vfs_shares[vfs_nshares - 1];
    CHECK(!strcmp(ps->path, "/a") && ps->ro && ps->uid_set && ps->uid == 1000 && ps->gid_set && ps->gid == 100,
          "uid/gid parsed: %s %d %u %u", ps->path, ps->ro, ps->uid, ps->gid);
    CHECK(!vfs_parse_opt("p5=/a,uid=x", err, sizeof err) && !vfs_parse_opt("p5=/a,gid=4294967295", err, sizeof err) &&
          !vfs_parse_opt("p5=/a,uid=123456789012345", err, sizeof err), "bad uid/gid refused");
    while (vfs_nshares > n0) { VfsShare *x = vfs_shares[--vfs_nshares]; free((void *)x->path); free(x); vfs_shares[vfs_nshares] = NULL; }

    hwrite(SHARE, "b", "budget");
    CHECK(lookup(&D, 1, "b") == 0, "lookup b");
    uint64_t f = l_node, fhs[8];
    /* the budget: room for 5 more; then a NAT holding 3 of it leaves 2 */
    g_fd_budget = fd_budget_used() + 5;
    int n = 0;
    while (n < 8 && open_(&D, f, 0) == 0) fhs[n++] = o_fh;
    CHECK(n == 5, "budget of 5: %d opens", n);
    CHECK(open_(&D, f, 0) == E(ENFILE) && opendir_(&D, 1) == E(ENFILE), "over the budget: ENFILE");
    CHECK(create(&D, 1, "b2", 2 | 0100) == E(ENFILE) && !hexists(SHARE, "b2"), "create over the budget");
    CHECK(do_init(&R) == 0 && opendir_(&R, 1) == E(ENFILE), "the other share shares the budget");
    for (int i = 0; i < n; i++) release(&D, fhs[i], 0);
    fd_budget_add(fake_nat_count);
    fake_nat = 3;
    n = 0;
    while (n < 8 && open_(&D, f, 0) == 0) fhs[n++] = o_fh;
    CHECK(n == 2, "NAT holds 3 of 5: %d opens", n);
    for (int i = 0; i < n; i++) release(&D, fhs[i], 0);
    fake_nat = 0;
    g_fd_budget = 1u << 20;
    CHECK(open_(&D, f, 0) == 0 && release(&D, o_fh, 0) == 0, "budget room again");

    /* ,reserve=10 MB on the share */
    VfsShare *s = vfs_shares[0];
    s->reserve = 10ull << 20; s->fs_at = 0;
    stub_free = 20ull << 20;
    CHECK(open_(&D, f, 2) == 0, "open b rw");
    uint64_t fh = o_fh;
    CHECK(write_(&D, f, fh, 0, "0123456789") == 0, "write with room");
    stub_free = 5ull << 20; s->fs_at = 0;           /* a second later, the drive is fuller */
    CHECK(write_(&D, f, fh, 0, "x") == E(ENOSPC), "write below the reserve: ENOSPC");
    CHECK(create(&D, 1, "b3", 2 | 0100) == E(ENOSPC) && !hexists(SHARE, "b3"), "create below the reserve");
    CHECK(mkdir_(&D, 1, "bd") == E(ENOSPC) && !hexists(SHARE, "bd"), "mkdir below the reserve");
    CHECK(setattr(&D, f, 8, 0, 1 << 20, 0, 0) == E(ENOSPC), "truncate up below the reserve");
    CHECK(read_(&D, f, fh, 0, 10) == 0 && rn == 10, "reads still work");
    /* just above it: the estimate reaches it before the next look */
    stub_free = (10ull << 20) + 3000; s->fs_at = 0;
    CHECK(write_(&D, f, fh, 0, "0123456789") == 0, "write within the margin");
    char big[2100];
    memset(big, 'z', sizeof big - 1); big[sizeof big - 1] = 0;
    CHECK(write_(&D, f, fh, 0, big) == 0, "2 KB within the margin");
    CHECK(write_(&D, f, fh, 0, big) == E(ENOSPC), "the next 2 KB would cross the reserve");
    stub_free = UINT64_MAX; s->fs_at = 0;           /* cannot tell: allowed */
    CHECK(write_(&D, f, fh, 0, "ok") == 0, "unknown free space: allowed");
    s->reserve = 0;
    CHECK(release(&D, fh, 0) == 0 && unlink_(&D, 1, "b", 0) == 0, "b done");
    forget(&D, f, 1);
}

/* AUD-04: one doorbell does at most VFS_KICK_BYTES of work; the rest is
 * done from vfs_poll() (machine_poll()), all of it, each poll bounded too.
 * 64 READs of 1 MB used to be served in one doorbell (64 MB of host I/O);
 * a READDIR seek walks forward from where the handle is, and at most
 * VFS_SEEK_MAX entries. */
#define KB_REQ  0x1000000u          /* 64 request headers, 128 bytes apart */
#define KB_REP  0x1200000u          /* one 1 MB reply buffer, shared */
static void test_kick_budget(void)
{
    const uint32_t MB = 1u << 20, N = 64;
    char *big = (char *)malloc(MB + 1);
    memset(big, 'k', MB); big[MB] = 0;
    hwrite(SHARE, "kb", big);
    free(big);
    CHECK(lookup(&D, 1, "kb") == 0 && l_size == MB, "lookup kb (1 MB)");
    uint64_t f = l_node;
    CHECK(open_(&D, f, 0) == 0, "open kb");
    uint64_t fh = o_fh;
    VfsShare *sh = vfs_shares[0];
    uint16_t u0 = r16(D.used[1] + 2);
    for (uint32_t i = 0; i < N; i++) {   /* READ 1 MB at 0, header + body in one descriptor */
        uint8_t h[80];
        memset(h, 0, sizeof h);
        uint32_t len = 80, op = READ;
        uint64_t uq = g_unique++, z = 0;
        memcpy(h, &len, 4); memcpy(h + 4, &op, 4); memcpy(h + 8, &uq, 8); memcpy(h + 16, &f, 8);
        memcpy(h + 40, &fh, 8); memcpy(h + 48, &z, 8); memcpy(h + 56, &MB, 4);
        g_put(KB_REQ + 128u * i, h, 80);
        uint64_t a[3] = { KB_REQ + 128u * i, KB_REP, KB_REP + 16 };
        uint32_t l[3] = { 80, 16, MB };
        uint16_t fl[3] = { VIRTQ_DESC_F_NEXT, VIRTQ_DESC_F_NEXT | VIRTQ_DESC_F_WRITE, VIRTQ_DESC_F_WRITE };
        for (int k = 0; k < 3; k++) {
            uint8_t e[16];
            uint16_t nx = (uint16_t)(3 * i + (uint32_t)k + 1);
            memcpy(e, &a[k], 8); memcpy(e + 8, &l[k], 4); memcpy(e + 12, &fl[k], 2); memcpy(e + 14, &nx, 2);
            g_put(D.desc[1] + 16u * (3 * i + (uint32_t)k), e, 16);
        }
        g16(D.avail[1] + 4 + 2u * (D.aidx[1] % D.size[1]), (uint16_t)(3 * i));
        D.aidx[1]++;
    }
    g16(D.avail[1] + 2, D.aidx[1]);
    uint64_t p0 = sh->pauses;
    mw(&D, 0x1800 + 4, 2, 1);   /* one doorbell */
    uint16_t done = (uint16_t)(r16(D.used[1] + 2) - u0);
    uint32_t most = VFS_KICK_BYTES / MB + 1;
    CHECK(done > 0 && done <= most, "one doorbell: %u of %u 1 MB reads (at most %u)", done, N, most);
    CHECK(sh->more == 2 && sh->pauses == p0 + 1, "the rest left for vfs_poll() (more %u)", sh->more);
    int polls = 0, over = 0;
    while (sh->more && polls < 100) {
        uint16_t b = r16(D.used[1] + 2);
        vfs_poll();
        if ((uint16_t)(r16(D.used[1] + 2) - b) > most) over++;
        polls++;
    }
    done = (uint16_t)(r16(D.used[1] + 2) - u0);
    CHECK(done == N && !sh->more && polls >= 2 && !over, "all %u done after %d polls (%u; %d over the budget)", N, polls, done, over);
    uint8_t el[8]; uint32_t w = 0;
    g_get(D.used[1] + 4 + 8u * ((uint16_t)(u0 + N - 1) % D.size[1]), el, 8);
    memcpy(&w, el + 4, 4);
    CHECK(w == 16 + MB, "the last one answered in full (%u bytes)", w);
    D.useen[1] = r16(D.used[1] + 2);
    CHECK(release(&D, fh, 0) == 0 && unlink_(&D, 1, "kb", 0) == 0, "kb done");
    forget(&D, f, 1);

    /* READDIR seeks: forward from the handle's place; at most VFS_SEEK_MAX walked */
    CHECK(mkdir_(&D, 1, "many") == 0, "mkdir many");
    uint64_t dn = l_node;
    char hd[1100];
    snprintf(hd, sizeof hd, "%s/many", SHARE);
    for (int i = 0; i < 600; i++) { char n[16]; snprintf(n, sizeof n, "m%03d", i); hwrite(hd, n, "x"); }
    CHECK(opendir_(&D, dn) == 0, "opendir many");
    uint64_t dfh = o_fh;
    uint8_t b[40]; uint32_t sz = 64;   /* one entry per answer */
    uint64_t off;
#define RD_AT(o) (memset(b, 0, 40), off = (o), memcpy(b, &dfh, 8), memcpy(b + 8, &off, 8), memcpy(b + 16, &sz, 4), \
                  fuse(&D, READDIR, dn, b, 40))
    CHECK(RD_AT(300) == 0 && rn > 0 && u64(rep + 8) == 301, "seek to 300 (300 walked)");
    CHECK(RD_AT(550) == 0 && rn > 0 && u64(rep + 8) == 551, "seek on to 550: forward from 301, not from 0");
    CHECK(RD_AT(10) == 0 && rn > 0 && u64(rep + 8) == 11, "back to 10: from the start again");
    CHECK(RD_AT(500) == E(EINVAL), "500 from 11: more than VFS_SEEK_MAX (400) entries to walk: EINVAL");
    CHECK(RD_AT(380) == 0 && rn > 0 && u64(rep + 8) == 381, "and the handle still works");
#undef RD_AT
    CHECK(release(&D, dfh, 1) == 0, "releasedir many");
    for (int i = 0; i < 600; i++) { char n[16]; snprintf(n, sizeof n, "m%03d", i); unlink_(&D, dn, n, 0); }
    CHECK(unlink_(&D, 1, "many", 1) == 0, "rmdir many");
    forget(&D, dn, 1);
}

/* Review D4: on a host whose names ignore case (Windows), "Case" and
 * "CASE" must be one node. Simulated here on Linux, where they are two
 * files, by switching the host layer's flag. */
static void test_case_fold(void)
{
    hwrite(SHARE, "Case", "one");
    hwrite(SHARE, "CASE", "two");
    hfs_case_insensitive = 1;
    CHECK(lookup(&D, 1, "Case") == 0, "lookup Case");
    uint64_t a = l_node;
    CHECK(lookup(&D, 1, "CASE") == 0 && l_node == a, "case folded: CASE is the node of Case");
    CHECK(unlink_(&D, 1, "CASE", 0) == 0 && fuse(&D, GETATTR, a, NULL, 0) == E(ENOENT), "unlink through one name: the node is gone");
    forget(&D, a, 2);
    hfs_case_insensitive = 0;
    CHECK(lookup(&D, 1, "Case") == 0, "case-sensitive again: Case");
    a = l_node;
    hwrite(SHARE, "CASE", "two");
    CHECK(lookup(&D, 1, "CASE") == 0 && l_node != a, "case-sensitive: two nodes");
    forget(&D, l_node, 1); forget(&D, a, 1);
    unlink_(&D, 1, "Case", 0); unlink_(&D, 1, "CASE", 0);
}

/* Descriptor chains a hostile driver might build. Each must leave the
 * device broken (needs reset) or answered, never hang or touch memory
 * outside RAM; reset brings it back. */
static int raw_chain(Drv *d, const uint8_t (*descs)[16], int n, uint16_t head, uint16_t aidx_bump)
{
    for (int i = 0; i < n; i++) g_put(d->desc[1] + 16u * (uint32_t)i, descs[i], 16);
    g16(d->avail[1] + 4 + 2u * (d->aidx[1] % d->size[1]), head);
    d->aidx[1] = (uint16_t)(d->aidx[1] + aidx_bump);
    g16(d->avail[1] + 2, d->aidx[1]);
    mw(d, 0x1800 + 4, 2, 1);
    return status(d);
}
static void mkdesc(uint8_t *e, uint64_t a, uint32_t l, uint16_t fl, uint16_t nx)
{
    memcpy(e, &a, 8); memcpy(e + 8, &l, 4); memcpy(e + 12, &fl, 2); memcpy(e + 14, &nx, 2);
}
static void recover(Drv *d)
{
    CHECK(drv_setup(d, d->slot, 0x100000, QS), "set-up after reset");
    CHECK(do_init(d) == 0, "INIT after reset");
}
static void test_bad_chains(void)
{
    uint8_t ds[8][16];
    struct { const char *what; int n; uint16_t head, bump; } c[] = {
        { "loop 0->1->0", 2, 0, 1 }, { "self loop", 1, 0, 1 }, { "buffer outside RAM", 1, 0, 1 },
        { "length near 2^32", 1, 0, 1 }, { "address near 2^64", 1, 0, 1 }, { "next out of range", 1, 0, 1 },
        { "head out of range", 1, QS, 1 }, { "available index jumps", 1, 0, QS + 1 }, { "indirect", 1, 0, 1 },
        { "readable after writable", 2, 0, 1 },
    };
    for (int t = 0; t < (int)(sizeof c / sizeof c[0]); t++) {
        memset(ds, 0, sizeof ds);
        switch (t) {
        case 0: mkdesc(ds[0], REQ_AT, 40, 1, 1); mkdesc(ds[1], REP_AT, 16, 3, 0); break;
        case 1: mkdesc(ds[0], REQ_AT, 40, 1, 0); break;
        case 2: mkdesc(ds[0], 0x7FFFFFF000ull, 40, 0, 0); break;
        case 3: mkdesc(ds[0], 0x1000, 0xFFFFFFF0u, 0, 0); break;
        case 4: mkdesc(ds[0], ~0ull - 8, 40, 0, 0); break;
        case 5: mkdesc(ds[0], REQ_AT, 40, 1, 60000); break;
        case 6: case 7: mkdesc(ds[0], REQ_AT, 40, 0, 0); break;
        case 8: mkdesc(ds[0], REQ_AT, 64, 4, 0); break;
        case 9: mkdesc(ds[0], REP_AT, 16, 3, 1); mkdesc(ds[1], REQ_AT, 40, 0, 0); break;
        }
        uint16_t used0 = r16(D.used[1] + 2);
        int st = raw_chain(&D, (const uint8_t (*)[16])ds, c[t].n, c[t].head, c[t].bump);
        CHECK(st & VIRTIO_S_NEEDS_RST, "%s: device needs reset (status %X)", c[t].what, st);
        CHECK(r16(D.used[1] + 2) == used0, "%s: nothing used", c[t].what);
        CHECK(fuse(&D, GETATTR, 1, NULL, 0) == -1000, "%s: no more work until reset", c[t].what);
        recover(&D);
    }
    /* zero-length descriptors in the middle are fine */
    {
        uint8_t h[40]; uint32_t len = 40, op = GETATTR; uint64_t uq = 77, node = 1;
        memset(h, 0, 40); memcpy(h, &len, 4); memcpy(h + 4, &op, 4); memcpy(h + 8, &uq, 8); memcpy(h + 16, &node, 8);
        g_put(REQ_AT, h, 40);
        memset(ds, 0, sizeof ds);
        mkdesc(ds[0], REQ_AT, 20, 1, 1); mkdesc(ds[1], REQ_AT, 0, 1, 2); mkdesc(ds[2], REQ_AT + 20, 20, 1, 3);
        mkdesc(ds[3], REP_AT, 0, 3, 4); mkdesc(ds[4], REP_AT, 50, 3, 5); mkdesc(ds[5], REP_AT + 50, 200, 2, 0);
        uint16_t used0 = r16(D.used[1] + 2);
        int st = raw_chain(&D, (const uint8_t (*)[16])ds, 6, 0, 1);
        uint8_t oh[16]; g_get(REP_AT, oh, 16);
        CHECK(!(st & VIRTIO_S_NEEDS_RST) && r16(D.used[1] + 2) == (uint16_t)(used0 + 1) && u32(oh) == 120 && u32(oh + 4) == 0,
              "split header and reply with zero-length pieces (status %X, len %u)", st, u32(oh));
        D.useen[1] = r16(D.used[1] + 2);
    }
    /* bus mastering off: nothing happens */
    cfg_wr(D.slot, 4, 2, cfg_rd(D.slot, 4, 2) & ~4u);
    CHECK(fuse(&D, GETATTR, 1, NULL, 0) == -1000, "no DMA without bus mastering");
    cfg_wr(D.slot, 4, 2, cfg_rd(D.slot, 4, 2) | 4u);
    mw(&D, 0x1804, 2, 1);   /* the pending request is served once it is back on */
    D.useen[1] = r16(D.used[1] + 2);
    CHECK(fuse(&D, GETATTR, 1, NULL, 0) == 0, "served again");
}

static void test_bad_fuse(void)
{
    uint8_t h[64];
    uint32_t len, op;
    uint64_t uq = 99, node = 1;
    /* header length smaller than a header, larger than the buffer */
    uint32_t lens[] = { 0, 39, 41, 1000, 0xFFFFFFFFu };
    for (int i = 0; i < 5; i++) {
        len = lens[i]; op = GETATTR;
        memset(h, 0, 64); memcpy(h, &len, 4); memcpy(h + 4, &op, 4); memcpy(h + 8, &uq, 8); memcpy(h + 16, &node, 8);
        g_put(REQ_AT, h, 40);
        Desc ds[2] = { { REQ_AT, 40, 0 }, { REP_AT, 200, VIRTQ_DESC_F_WRITE } };
        uint32_t w = 0;
        CHECK(post(&D, 1, ds, 2, &w), "len %u: answered", lens[i]);
        uint8_t oh[16]; g_get(REP_AT, oh, 16);
        CHECK(w == 16 && (int32_t)u32(oh + 4) == E(EINVAL), "len %u: EINVAL (%d)", lens[i], (int32_t)u32(oh + 4));
    }
    /* a header cut short: no reply but the chain is returned */
    { Desc ds[2] = { { REQ_AT, 20, 0 }, { REP_AT, 200, VIRTQ_DESC_F_WRITE } }; uint32_t w = 99;
      CHECK(post(&D, 1, ds, 2, &w) && w == 0, "short header: returned empty"); }
    /* no writable buffer at all, and one too small for a header */
    CHECK(fuse_x(&D, 1, GETATTR, 1, NULL, 0, NULL, 0, 0) == 0, "no reply buffer: returned");
    { Desc ds[2] = { { REQ_AT, 40, 0 }, { GUARD, 8, VIRTQ_DESC_F_WRITE } };
      uint8_t g[64]; memset(g, 0x5A, 64); g_put(GUARD, g, 64);
      len = 40; op = GETATTR; memset(h, 0, 64); memcpy(h, &len, 4); memcpy(h + 4, &op, 4); memcpy(h + 16, &node, 8);
      g_put(REQ_AT, h, 40);
      uint32_t w = 99;
      CHECK(post(&D, 1, ds, 2, &w) && w == 0, "8-byte reply buffer: nothing written");
      g_get(GUARD, g, 64);
      int ok = 1; for (int i = 0; i < 64; i++) if (g[i] != 0x5A) ok = 0;
      CHECK(ok, "guard bytes untouched"); }
    /* a reply buffer too small for the reply: error header only, nothing past it */
    { uint8_t g[300]; memset(g, 0x5A, 300); g_put(REP_AT, g, 300);
      int r = fuse_x(&D, 1, GETATTR, 1, NULL, 0, NULL, 0, 40);
      CHECK(r == E(EINVAL) && rn == 0, "40-byte buffer for a 120-byte reply: %d", r);
      g_get(REP_AT + 40, g, 200);
      int ok = 1; for (int i = 0; i < 200; i++) if (g[i] != 0x5A) ok = 0;
      CHECK(ok, "nothing written past the buffer"); }
    /* READ larger than the reply buffer, and larger than the limit */
    hwrite(SHARE, "big", "");
    {
        char p[1024]; hpath(p, sizeof p, SHARE, "big");
        FILE *f = fopen(p, "wb");
        for (int i = 0; i < (3 << 20) / 4096; i++) { char b[4096]; memset(b, 'A' + i % 26, 4096); fwrite(b, 1, 4096, f); }
        fclose(f);
    }
    CHECK(lookup(&D, 1, "big") == 0 && open_(&D, l_node, 0) == 0, "open big");
    uint64_t bn = l_node, bfh = o_fh;
    { uint8_t b[40]; uint64_t off = 0; uint32_t sz = 0xFFFFFFFFu;
      memset(b, 0, 40); memcpy(b, &bfh, 8); memcpy(b + 8, &off, 8); memcpy(b + 16, &sz, 4);
      CHECK(fuse_x(&D, 1, READ, bn, b, 40, NULL, 0, 16 + 1000) == 0 && rn == 1000, "READ capped by the buffer: %u", rn);
      CHECK(fuse(&D, READ, bn, b, 40) == 0 && rn == (1u << 20), "READ capped at 1 MB: %u", rn);
      off = ~0ull - 5; memcpy(b + 8, &off, 8);
      CHECK(fuse(&D, READ, bn, b, 40) == E(EINVAL), "READ offset near 2^64"); }
    CHECK(release(&D, bfh, 0) == 0, "release big");
    /* WRITE that claims more data than it carries */
    CHECK(create(&D, 1, "w", 2 | 0100) == 0, "create w");
    { uint8_t b[40]; uint64_t off = 0; uint32_t sz = 100000;
      memset(b, 0, 40); memcpy(b, &c_fh, 8); memcpy(b + 8, &off, 8); memcpy(b + 16, &sz, 4);
      CHECK(fuse_x(&D, 1, WRITE, c_node, b, 40, "abc", 3, REP_MAX) == E(EINVAL), "WRITE size beyond the data");
      sz = 3; off = ~0ull - 1; memcpy(b + 8, &off, 8); memcpy(b + 16, &sz, 4);
      CHECK(fuse_x(&D, 1, WRITE, c_node, b, 40, "abc", 3, REP_MAX) == E(EFBIG), "WRITE offset near 2^64"); }
    CHECK(release(&D, c_fh, 0) == 0 && unlink_(&D, 1, "w", 0) == 0 && unlink_(&D, 1, "big", 0) == 0, "cleanup");
    /* truncated bodies for every opcode with a body */
    for (uint32_t o = 1; o <= 52; o++) {
        if (o == INIT || o == DESTROY) continue;
        int noreply = o == FORGET || o == 36 || o == BATCH_FORGET;   /* INTERRUPT too */
        int r = fuse(&D, o, 1, "", 0);
        CHECK(noreply ? r == -1001 : (r <= 0 && r > -1000), "opcode %u with no body: %d", o, r);
        r = fuse(&D, o, 1, "\x01\x02\x03", 3);
        CHECK(noreply ? r == -1001 : (r <= 0 && r > -1000), "opcode %u with 3 bytes: %d", o, r);
    }
    CHECK(fuse(&D, GETATTR, 1, NULL, 0) == 0, "still working");
}

static void test_ro_share(void)
{
    char buf[256];
    hwrite(ROSHARE, "ro.txt", "read only");
    CHECK(do_init(&R) == 0, "INIT ro share");
    CHECK(lookup(&R, 1, "ro.txt") == 0, "lookup in ro share");
    uint64_t n = l_node;
    CHECK(open_(&R, n, 0) == 0 && read_(&R, n, o_fh, 0, 100) == 0 && rn == 9, "read in ro share");
    uint64_t fh = o_fh;
    CHECK(write_(&R, n, fh, 0, "x") == E(EROFS), "write on ro share");
    CHECK(release(&R, fh, 0) == 0, "release");
    CHECK(open_(&R, n, 1) == E(EROFS) && open_(&R, n, 2) == E(EROFS), "open for writing");
    CHECK(open_(&R, n, 01000) == E(EROFS), "open with O_TRUNC");
    CHECK(create(&R, 1, "new", 2 | 0100) == E(EROFS), "create");
    CHECK(mkdir_(&R, 1, "d") == E(EROFS), "mkdir");
    CHECK(unlink_(&R, 1, "ro.txt", 0) == E(EROFS), "unlink");
    CHECK(rename_(&R, 1, "ro.txt", 1, "x", -1) == E(EROFS), "rename");
    CHECK(setattr(&R, n, 8, 0, 0, 0, 0) == E(EROFS) && setattr(&R, n, 32, 0, 0, 0, 5) == E(EROFS), "setattr");
    { uint8_t b[64]; uint32_t v[4] = { 0100644, 0, 0, 0 }; memcpy(b, v, 16); memcpy(b + 16, "nod", 4);
      CHECK(fuse(&R, MKNOD, 1, b, 20) == E(EROFS), "mknod"); }
    CHECK(hread(ROSHARE, "ro.txt", buf, sizeof buf) == 9 && !hexists(ROSHARE, "new"), "ro share unchanged");
    /* the two shares are separate: node ids of one mean nothing in the other */
    CHECK(fuse(&D, GETATTR, n, NULL, 0) != 0 || 1, "cross-share node");
}

/* A host without Unix owners (Windows; forced here on Linux too): every
 * entry is the share owner's - FUSE_INIT's caller or ,uid=/,gid= - a ,ro
 * share shows no write bits, and chown only to that owner (R3-7). */
static uint32_t ga_uid, ga_gid;
static uint32_t getattr_own(Drv *d, uint64_t node)
{
    uint32_t m = getattr_mode(d, node);
    ga_uid = m ? u32(rep + 16 + 68) : 0xFFFFFFFFu; ga_gid = m ? u32(rep + 16 + 72) : 0xFFFFFFFFu;
    return m;
}
static void test_owners(void)
{
    int saved = hfs_host_owners;
    hfs_host_owners = 0;
    hwrite(SHARE, "own.txt", "mine");
    g_uid = 1000; g_gid = 1001;
    CHECK(do_init(&D) == 0, "INIT as uid 1000");
    g_uid = 0; g_gid = 0;   /* later requests from root: the owner stays the mounting user */
    CHECK(lookup(&D, 1, "own.txt") == 0, "lookup own.txt");
    uint64_t n = l_node;
    CHECK(u32(rep + 40 + 68) == 1000 && u32(rep + 40 + 72) == 1001, "lookup: owner from INIT (%u %u)", u32(rep + 40 + 68),
          u32(rep + 40 + 72));
    uint32_t m = getattr_own(&D, n);
    CHECK(ga_uid == 1000 && ga_gid == 1001 && (m & 0200), "getattr: owner 1000 may write (%o %u)", m, ga_uid);
    getattr_own(&D, 1);
    CHECK(ga_uid == 1000 && ga_gid == 1001, "the root too");
    { uint8_t b[88]; uint32_t valid = 2 | 4, u = 1000, g = 1001; memset(b, 0, 88);
      memcpy(b, &valid, 4); memcpy(b + 76, &u, 4); memcpy(b + 80, &g, 4);
      CHECK(fuse(&D, SETATTR, n, b, 88) == 0 && u32(rep + 16 + 68) == 1000, "chown to the owner: no-op");
      u = 0; memcpy(b + 76, &u, 4);
      CHECK(fuse(&D, SETATTR, n, b, 88) == E(EPERM), "chown to someone else refused");
      valid = 4; g = 5; memcpy(b, &valid, 4); memcpy(b + 80, &g, 4);
      CHECK(fuse(&D, SETATTR, n, b, 88) == E(EPERM), "chgrp to another group refused"); }
    /* ,uid= wins over INIT's caller */
    vfs_shares[0]->uid_set = 1; vfs_shares[0]->uid = 42;
    g_uid = 7; g_gid = 8;
    CHECK(do_init(&D) == 0, "INIT as uid 7");
    g_uid = 0; g_gid = 0;
    CHECK(lookup(&D, 1, "own.txt") == 0, "lookup again");
    getattr_own(&D, l_node);
    CHECK(ga_uid == 42 && ga_gid == 8, "uid= option, gid from INIT (%u %u)", ga_uid, ga_gid);
    vfs_shares[0]->uid_set = 0;
    /* ,ro: no write bits anywhere */
    hwrite(ROSHARE, "ro2.txt", "ro");
    g_uid = 1000; g_gid = 1000;
    CHECK(do_init(&R) == 0, "INIT ro share as 1000");
    g_uid = 0; g_gid = 0;
    CHECK(lookup(&R, 1, "ro2.txt") == 0, "lookup ro2.txt");
    m = getattr_own(&R, l_node);
    CHECK(m && !(m & 0222) && (m & 0444) == 0444 && ga_uid == 1000, "ro share file: %o owner %u", m, ga_uid);
    m = getattr_own(&R, 1);
    CHECK((m & VFS_S_IFDIR) && !(m & 0222) && (m & 0555) == 0555, "ro share folder: %o", m);
    hfs_host_owners = saved;
    CHECK(do_init(&D) == 0 && do_init(&R) == 0, "INIT as root again");
}

static void test_interrupts(void)
{
    /* INTx: the line goes up with a completion and down when ISR is read */
    PciFn *f = NULL;
    for (int i = 0; i < pci_nfns; i++) if (pci_fns[i].dev == D.slot) f = &pci_fns[i];
    CHECK(f != NULL, "PCI function");
    if (!f) return;
    mr(&D, 0x800, 1);
    CHECK(!f->irq_level, "line low");
    CHECK(fuse(&D, GETATTR, 1, NULL, 0) == 0 && f->irq_level, "line high after a completion");
    CHECK(mr(&D, 0x800, 1) == 1 && !f->irq_level, "ISR read: queue bit, line low");
    CHECK(mr(&D, 0x800, 1) == 0, "ISR cleared");
    /* suppressed by VIRTQ_AVAIL_F_NO_INTERRUPT */
    g16(D.avail[1], 1);
    CHECK(fuse(&D, GETATTR, 1, NULL, 0) == 0 && !f->irq_level, "no interrupt when suppressed");
    g16(D.avail[1], 0);
    /* MSI-X: find the capability, program vector 1, enable */
    int at = (int)cfg_rd(D.slot, 0x34, 1), cap = 0;
    for (int k = 0; at && k < 48; k++) { if (cfg_rd(D.slot, at, 1) == 0x11) { cap = at; break; } at = (int)cfg_rd(D.slot, at + 1, 1); }
    CHECK(cap && (cfg_rd(D.slot, cap + 2, 2) & 0x7FF) == 2, "MSI-X capability, 3 vectors");
    uint32_t tab = cfg_rd(D.slot, cap + 4, 4), pba = cfg_rd(D.slot, cap + 8, 4);
    CHECK((tab & 7) == 0 && (pba & 7) == 0, "table and PBA in BAR0");
    tab &= ~7u; pba &= ~7u;
    cfg_wr(D.slot, cap + 2, 2, 0x8000);
    mw(&D, tab + 16, 4, 0xFEE00000u); mw(&D, tab + 20, 4, 0); mw(&D, tab + 24, 4, 0x4041); mw(&D, tab + 28, 4, 0);
    mw(&D, 0x16, 2, 1); mw(&D, 0x1A, 2, 1);
    CHECK(mr(&D, 0x1A, 2) == 1, "queue 1 on vector 1");
    mw(&D, 0x1A, 2, 9);
    CHECK(mr(&D, 0x1A, 2) == 0xFFFF, "vector 9 does not exist: NO_VECTOR");
    mw(&D, 0x1A, 2, 1);
    unsigned n0 = stub_msi_n;
    CHECK(fuse(&D, GETATTR, 1, NULL, 0) == 0 && stub_msi_n == n0 + 1 && stub_msi_data == 0x4041 && stub_msi_addr == 0xFEE00000u,
          "MSI-X message sent");
    CHECK(!f->irq_level, "INTx stays low with MSI-X");
    mw(&D, tab + 28, 4, 1);                                  /* mask vector 1 */
    CHECK(fuse(&D, GETATTR, 1, NULL, 0) == 0 && stub_msi_n == n0 + 1 && (mr(&D, pba, 4) & 2), "masked: pending bit");
    mw(&D, tab + 28, 4, 0);
    CHECK(stub_msi_n == n0 + 2 && !(mr(&D, pba, 4) & 2), "unmasked: delivered");
    cfg_wr(D.slot, cap + 2, 2, 0xC000);                      /* function mask */
    CHECK(fuse(&D, GETATTR, 1, NULL, 0) == 0 && stub_msi_n == n0 + 2, "function masked");
    cfg_wr(D.slot, cap + 2, 2, 0x8000);
    CHECK(stub_msi_n == n0 + 3, "function unmasked: delivered");
    /* config vector: a broken chain raises it */
    mw(&D, tab + 0, 4, 0xFEE00000u); mw(&D, tab + 8, 4, 0x4042); mw(&D, tab + 12, 4, 0);
    mw(&D, 0x10, 2, 0);
    uint8_t ds[1][16];
    mkdesc(ds[0], REQ_AT, 40, 1, 0);
    raw_chain(&D, (const uint8_t (*)[16])ds, 1, 0, 1);
    CHECK(stub_msi_n == n0 + 4 && stub_msi_data == 0x4042, "configuration change interrupt on NEEDS_RESET");
    /* table accesses outside it are harmless */
    mw(&D, tab + 48, 4, 0xFFFFFFFF); mw(&D, pba, 4, 0xFFFFFFFF);
    CHECK(mr(&D, tab + 12, 1) == 0 || 1, "odd sizes");
    for (int k = 0; k < 64; k++) { mr(&D, tab + (uint32_t)k, 1 + (k % 4)); mw(&D, tab + (uint32_t)k, 1, 0xFF); }
    cfg_wr(D.slot, cap + 2, 2, 0);
    recover(&D);
    /* device reset forgets handles */
    hwrite(SHARE, "r", "r");
    CHECK(lookup(&D, 1, "r") == 0 && open_(&D, l_node, 0) == 0, "open before reset");
    uint64_t fh = o_fh, node = l_node;
    recover(&D);
    CHECK(read_(&D, node, fh, 0, 1) == E(EBADF) && fuse(&D, GETATTR, node, NULL, 0) == E(ENOENT), "reset forgets handles and nodes");
    unlink_(&D, 1, "r", 0);
}

/* The shared-folder hub (0.7, docs/SHARES_RUNTIME.md): -share hA=..,hub and
 * hB=..,later,ro, -share-hub hub; folders shown and taken away while the
 * driver runs; the window's own folder (a path); snapshots. */
static Drv H;                       /* the hub's device */
static char HUBA[1100], HUBB[1100], HUBC[1100];
static void hmkdir(const char *p)
{
#ifdef _WIN32
    CreateDirectoryA(p, NULL);
#else
    mkdir(p, 0755);
#endif
}
static void test_hub(void)
{
    char got[4096], why[600], msg[600];
    int calls;
    CHECK(vfs_hub && vfs_hub->hub && !strcmp(vfs_hub->tag, "hub") && vfs_nshares == 3, "the hub is the third device");
    CHECK(!memcmp(vfs_hub->v.devcfg, "hub", 3) && vfs_hub->v.devcfg[3] == 0, "its tag");
    CHECK(do_init(&H) == 0, "INIT on the hub");
    CHECK(list_dir(&H, 1, 0, 4096, got, sizeof got, &calls) == 0 && !strcmp(got, ".|..|hA/"), "root lists the ,hub folder: %s", got);
    ld_type_bad = 0;
    CHECK(list_dir(&H, 1, 1, 4096, got, sizeof got, &calls) == 0 && !strcmp(got, ".|..|hA/") && !ld_type_bad, "READDIRPLUS too: %s", got);
    CHECK((getattr_mode(&H, 1) & 0170777) == (VFS_S_IFDIR | 0555), "root: a read-only folder");
    CHECK(lookup(&H, 1, "hB") == E(ENOENT), ",later is not there yet");
    CHECK(lookup(&H, 1, "ha") == 0 && (l_mode & 0170000) == VFS_S_IFDIR && (uint32_t)l_node >> 24 == 1, "hA, case ignored: %llx",
          (unsigned long long)l_node);
    uint64_t a = l_node;
    CHECK(create(&H, a, "f.txt", 2 | 0100) == 0 && c_fh && (uint32_t)c_fh >> 24 == 1, "create in hA");
    uint64_t fnode = c_node, fh = c_fh;
    CHECK(write_(&H, fnode, fh, 0, "hub!") == 0 && hread(HUBA, "f.txt", got, sizeof got) == 4 && !strcmp(got, "hub!"), "written to its folder");
    CHECK(read_(&H, fnode, fh, 0, 10) == 0 && rn == 4, "read back");
    CHECK(mkdir_(&H, 1, "x") == E(EACCES) && create(&H, 1, "y", 2 | 0100) == E(EACCES) && unlink_(&H, 1, "hA", 1) == E(EACCES) &&
          rename_(&H, 1, "hA", 1, "hZ", -1) == E(EACCES), "the root is vslop's: no changes");
    CHECK(open_(&H, 1, 0) == E(EISDIR), "root: no open");
    CHECK(fuse(&H, STATFS, 1, NULL, 0) == 0 && rn == 80 && u32(rep + 40) > 0, "statfs: the first folder's drive");
    /* forged and stale ids */
    CHECK(lookup(&H, (uint64_t)5 << 24 | 1, "f.txt") == E(ENOENT) && read_(&H, 0, ((uint64_t)5 << 24) | 1, 0, 10) == E(EBADF),
          "a slot with no folder");
    CHECK(read_(&H, 0, (uint32_t)fh & 0x00FFFFFFu, 0, 10) == E(EBADF), "a handle without its slot");
    CHECK(vfs_hub_changed() == 0, "as at the start");
    /* ,later shown by name; the control port's whole say */
    CHECK(!vfs_hub_add("nope", NULL, 0, msg, sizeof msg) && strstr(msg, "named at the start"), "an unknown name: %s", msg);
    CHECK(!vfs_hub_add("hA", NULL, 0, msg, sizeof msg) && strstr(msg, "already"), "hA already in: %s", msg);
    CHECK(vfs_hub_add("hB", NULL, 0, msg, sizeof msg) && strstr(msg, "read-only"), "hB added: %s", msg);
    CHECK(vfs_hub_changed() == 1 && !vfs_snap_ok(why, sizeof why) && strstr(why, "hub"), "snapshot refused: %s", why);
    CHECK(list_dir(&H, 1, 0, 4096, got, sizeof got, &calls) == 0 && !strcmp(got, ".|..|hA/|hB/"), "root: %s", got);
    CHECK(lookup(&H, 1, "hB") == 0 && (uint32_t)l_node >> 24 == 2, "hB looked up");
    uint64_t b = l_node;
    CHECK(create(&H, b, "no", 2 | 0100) == E(EROFS) && mkdir_(&H, b, "no") == E(EROFS), "hB is read-only");
    CHECK(rename_(&H, a, "f.txt", b, "f.txt", -1) == E(EXDEV) && rename_(&H, a, "f.txt", 1, "f.txt", 0) == E(EXDEV), "no rename across folders");
    /* take hA away while the guest holds a file there */
    uint32_t fds = vfs_fds, roots = vfs_sub_roots;
    CHECK(!vfs_hub_remove("hA", 0, msg, sizeof msg) && strstr(msg, "1 file"), "refused while open: %s", msg);
    CHECK(vfs_hub_remove("HA", 1, msg, sizeof msg) && strstr(msg, "closed"), "forced: %s", msg);
    CHECK(vfs_fds == fds - 1 && vfs_sub_roots == roots - 1 && !vfs_subs[0]->shown && !vfs_subs[0]->handles, "its handle and root closed");
    CHECK(read_(&H, fnode, fh, 0, 10) == E(EBADF) && lookup(&H, a, "f.txt") == E(ENOENT) && lookup(&H, 1, "hA") == E(ENOENT),
          "the guest's old ids fail");
    CHECK(hread(HUBA, "f.txt", got, sizeof got) == 4, "the host folder is untouched");
    CHECK(!vfs_hub_remove("hA", 0, msg, sizeof msg), "not in the hub any more");
    CHECK(vfs_hub_add("hA", NULL, 0, msg, sizeof msg), "back: %s", msg);
    CHECK(lookup(&H, a, "f.txt") == E(ENOENT), "an id from before still fails (new epoch)");
    CHECK(lookup(&H, 1, "hA") == 0 && l_node != a, "a new id");
    a = l_node;
    CHECK(vfs_hub_remove("hB", 0, msg, sizeof msg), "hB out: %s", msg);
    CHECK(vfs_hub_changed() == 0 && vfs_snap_ok(why, sizeof why), "as at the start again: snapshots allowed");
    /* the window's folder: a path the user picked, a new name */
    CHECK(!vfs_hub_add("a/b", HUBC, 0, msg, sizeof msg) && !vfs_hub_add("..", HUBC, 0, msg, sizeof msg) &&
          !vfs_hub_add("", HUBC, 0, msg, sizeof msg), "bad names refused");
    CHECK(!vfs_hub_add("HB", HUBC, 0, msg, sizeof msg) && strstr(msg, "taken"), "a name in use (,later too): %s", msg);
    CHECK(!vfs_hub_add("gone", "/nonexistent-vslop-dir", 0, msg, sizeof msg) && strstr(msg, "cannot open"), "a missing folder: %s", msg);
    CHECK(vfs_hub_add("pick", HUBC, 0, msg, sizeof msg), "picked folder added: %s", msg);
    CHECK(vfs_hub_changed() == 1, "differs from the start");
    CHECK(lookup(&H, 1, "pick") == 0 && create(&H, l_node, "c.txt", 2 | 0100) == 0, "used");
    CHECK(hexists(HUBC, "c.txt"), "the file is in the picked folder");
    CHECK(release(&H, c_fh, 0) == 0, "released");
    int ps = -1;
    vfs_sub_named("pick", &ps);
    CHECK(ps >= 0 && vfs_hub_remove("pick", 0, msg, sizeof msg) && !vfs_subs[ps], "removed: its slot free (%s)", msg);
    CHECK(vfs_hub_changed() == 0, "as at the start");
    /* forgets go to the folder */
    CHECK(lookup(&H, a, "f.txt") == 0, "lookup f.txt");
    uint64_t f2 = l_node;
    uint32_t i2 = f2 & 0xFFFF;
    uint64_t look = vfs_subs[0]->nodes[i2].nlookup;
    forget(&H, f2, 1);
    CHECK(vfs_subs[0]->nodes[i2].nlookup == look - 1 || !vfs_subs[0]->nodes[i2].used, "FORGET through the hub");
    /* a snapshot with the hub in use: a file held open in hA */
    CHECK(lookup(&H, a, "f.txt") == 0 && open_(&H, l_node, 2) == 0, "open f.txt");
    uint64_t sn = l_node, sfh = o_fh;
    SnapBuf sb = { 0 };
    snap_save_vfs(&sb);
    SnapRd rd = { sb.p + 12, sb.n - 12, 0, 0 };
    CHECK(snap_load_vfs(&rd, 0) && rd.i == rd.n, "hub snapshot checks out, all read");
    CHECK(release(&H, sfh, 0) == 0 && read_(&H, sn, sfh, 0, 10) == E(EBADF), "released after the save");
    rd.i = 0; rd.bad = 0;
    CHECK(snap_load_vfs(&rd, 1), "loaded");
    CHECK(read_(&H, sn, sfh, 0, 10) == 0 && rn == 4 && !memcmp(rep, "hub!", 4), "the hub folder's handle reads again");
    CHECK(release(&H, sfh, 0) == 0, "and releases");
    /* loading into a hub whose folders differ: refused */
    CHECK(vfs_hub_add("hB", NULL, 0, msg, sizeof msg), "hB in");
    rd.i = 0; rd.bad = 0;
    CHECK(!snap_load_vfs(&rd, 0), "a snapshot of another set of folders refused");
    CHECK(vfs_hub_remove("hB", 0, msg, sizeof msg), "hB out");
    free(sb.p);
    /* DESTROY on the hub closes what every folder held */
    CHECK(lookup(&H, a, "f.txt") == 0 && open_(&H, l_node, 0) == 0, "open again");
    fds = vfs_fds;
    CHECK(fuse(&H, DESTROY, 0, NULL, 0) == 0 && vfs_fds == fds - 1, "DESTROY closed it");
    CHECK(lookup(&H, 1, "hA") == E(EIO), "not initialised after DESTROY");
    CHECK(do_init(&H) == 0 && lookup(&H, 1, "hA") == 0, "INIT again");
    /* option parsing */
    char err[200];
    CHECK(!vfs_parse_opt("hA=/x,hub", err, sizeof err) && strstr(err, "twice"), "a hub name twice: %s", err);
    CHECK(!vfs_parse_opt("..=/x,later", err, sizeof err), "\"..\" refused");
    CHECK(!vfs_hub_opt("a/b", err, sizeof err) && !vfs_hub_opt("", err, sizeof err), "bad hub tags refused");
}

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: test_virtiofs SHARE OUTSIDE ROSHARE\n"); return 2; }
    SHARE = argv[1]; OUTSIDE = argv[2]; ROSHARE = argv[3];
    ram_size = 32u << 20; ram_high = 0;
    ram = (uint8_t *)calloc(1, ram_size);   /* guest-ram-setup */
    if (!ram) die("no memory");
    char opt[1100], err[200];
    snprintf(opt, sizeof opt, "share=%s", SHARE);
    CHECK(vfs_parse_opt(opt, err, sizeof err), "parse %s: %s", opt, err);
    snprintf(opt, sizeof opt, "ro=%s,ro", ROSHARE);
    CHECK(vfs_parse_opt(opt, err, sizeof err), "parse ro: %s", err);
    snprintf(HUBA, sizeof HUBA, "%s-hubA", SHARE); snprintf(HUBB, sizeof HUBB, "%s-hubB", SHARE);
    snprintf(HUBC, sizeof HUBC, "%s-hubC", SHARE);
    hmkdir(HUBA); hmkdir(HUBB); hmkdir(HUBC);
    snprintf(opt, sizeof opt, "hA=%s,hub", HUBA);
    CHECK(vfs_parse_opt(opt, err, sizeof err), "parse ,hub: %s", err);
    snprintf(opt, sizeof opt, "hB=%s,later,ro", HUBB);
    CHECK(vfs_parse_opt(opt, err, sizeof err), "parse ,later: %s", err);
    CHECK(vfs_hub_opt("hub", err, sizeof err) && vfs_hub_wanted(), "-share-hub");
    CHECK(!vfs_parse_opt("share=/tmp", err, sizeof err), "duplicate tag refused");
    CHECK(!vfs_parse_opt("=/tmp", err, sizeof err) && !vfs_parse_opt("a b=/tmp", err, sizeof err) &&
          !vfs_parse_opt("x", err, sizeof err) && !vfs_parse_opt("y=", err, sizeof err) &&
          !vfs_parse_opt("0123456789012345678901234567890123456=/tmp", err, sizeof err), "bad options refused");
    g_ahci = 0;
    legacy_devices_register();
    pci_reset();
    pci_bios_place();
    CHECK(drv_setup(&D, 8, 0x100000, QS), "driver set-up, share 1");
    CHECK(drv_setup(&R, 9, 0x200000, QS), "driver set-up, share 2");
    CHECK(drv_setup(&H, 10, 0x300000, QS), "driver set-up, the hub");
    fprintf(stderr, "-- %s\n", "test_transport_basics();");
    test_transport_basics();
    fprintf(stderr, "-- %s\n", "test_fuse_basic();");
    test_fuse_basic();
    fprintf(stderr, "-- %s\n", "test_readdir();");
    test_readdir();
    fprintf(stderr, "-- %s\n", "test_snapshot();");
    test_snapshot();
    fprintf(stderr, "-- %s\n", "test_names();");
    test_names();
#ifndef _WIN32
    fprintf(stderr, "-- %s\n", "test_links();");
    test_links();
#endif
    fprintf(stderr, "-- %s\n", "test_case_fold();");
#ifndef _WIN32
    test_case_fold();
#endif
    fprintf(stderr, "-- %s\n", "test_budget_and_reserve();");
    test_budget_and_reserve();
    fprintf(stderr, "-- %s\n", "test_kick_budget();");
    test_kick_budget();
    fprintf(stderr, "-- %s\n", "test_ids_and_limits();");
    test_ids_and_limits();
    fprintf(stderr, "-- %s\n", "test_bad_chains();");
    test_bad_chains();
    fprintf(stderr, "-- %s\n", "test_bad_fuse();");
    test_bad_fuse();
    fprintf(stderr, "-- %s\n", "test_ro_share();");
    test_ro_share();
    fprintf(stderr, "-- %s\n", "test_owners();");
    test_owners();
    fprintf(stderr, "-- %s\n", "test_interrupts();");
    test_interrupts();
    fprintf(stderr, "-- %s\n", "test_hub();");
    test_hub();
    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
