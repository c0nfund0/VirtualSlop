/* SPDX-License-Identifier: GPL-3.0-or-later */
/* dev_virtiofs.c - see dev_virtiofs.h. */
#include "dev/dev_virtiofs.h"
#include "dev/dev_pci.h"
#include "core/fd_budget.h"
#include <time.h>

/* ------------------------------------------------------------ names */
/* Strict UTF-8: no overlong forms, no surrogates, nothing past U+10FFFF. */
static int vfs_utf8_ok(const uint8_t *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        uint8_t c = s[i];
        if (c < 0x80) { i++; continue; }
        int k; uint32_t cp, min;
        if ((c & 0xE0) == 0xC0) { k = 1; cp = c & 0x1F; min = 0x80; }
        else if ((c & 0xF0) == 0xE0) { k = 2; cp = c & 0x0F; min = 0x800; }
        else if ((c & 0xF8) == 0xF0) { k = 3; cp = c & 0x07; min = 0x10000; }
        else return 0;
        if ((size_t)k > n - i - 1) return 0;
        for (int j = 1; j <= k; j++) {
            if ((s[i + (size_t)j] & 0xC0) != 0x80) return 0;
            cp = cp << 6 | (s[i + (size_t)j] & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
        i += (size_t)k + 1;
    }
    return 1;
}
/* One path component the guest may use. */
int vfs_name_ok(const char *name, size_t len)
{
    if (len == 0 || len > 255) return 0;
    if ((len == 1 && name[0] == '.') || (len == 2 && name[0] == '.' && name[1] == '.')) return 0;
    for (size_t i = 0; i < len; i++)
        if (name[i] == '/' || name[i] == '\\' || name[i] == 0) return 0;
    if (!vfs_utf8_ok((const uint8_t *)name, len)) return 0;
    return hfs_name_ok_host(name, len);
}
#define VFS_SLOT0       8           /* PCI device numbers 08h-0Fh */
#define VFS_HASH        65536u
#define VFS_MAX_IO      (1u << 20)  /* largest READ / WRITE / READDIR */
#define VFS_REQ_MAX     (VFS_MAX_IO + 4096u)
#define VFS_ROOT        1u          /* FUSE_ROOT_ID: node index 1, generation 0 */
#define VFS_QSIZE       1024        /* request queue: room for 1 MB requests without indirect descriptors */
#define VFS_REQ_COST    4096u       /* work charged per request, besides its bytes (AUD-04) */
#define VFS_ENT_COST    32u         /* per directory entry walked past in a seek */
#define VFS_STAT_COST   512u        /* per entry READDIRPLUS looks up on the host */

VfsShare *vfs_shares[VFS_MAX_SHARES];
int vfs_nshares;
static uint32_t vfs_fds;     /* handles in use, all shares (each may hold a host descriptor) */
static unsigned vfs_budget_told;
/* fd_budget.h: the share roots and every handle */
static uint32_t vfs_sub_roots;   /* hub folders shown: each holds its root open */
static uint32_t vfs_fds_open(void) { return vfs_fds + (uint32_t)vfs_nshares + vfs_sub_roots; }
/* the hub (dev_virtiofs.h) */
VfsShare *vfs_hub;
VfsShare *vfs_subs[VFS_HUB_MAX];
static uint8_t vfs_sub_epoch[VFS_HUB_MAX];   /* bumped when a slot's folder goes: the guest's old ids fail */
static char vfs_hub_tag[37];
static uint64_t vfs_hub_mtime;               /* the hub root's time: when a folder came or went */
#if VFS_MAX_NODES > 65536u || VFS_MAX_HANDLES > 65536u
#error "the hub keeps a folder's slot in bits 16-31 of node ids and handles"
#endif

/* little-endian fields of the copied request / the reply */
static uint32_t vfs_g32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t vfs_g64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void vfs_p16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void vfs_p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void vfs_p64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* ------------------------------------------------------------ nodes
 * On a host whose file names ignore case (Windows: hfs_case_insensitive),
 * names are compared and hashed with ASCII letters folded, so "FOO" and
 * "foo" are one node, as they are one file (review D4: two nodes for one
 * file, and an unlink through one left the other looking alive). Letters
 * beyond ASCII are compared as they are: their case pairs still make two
 * nodes, which only costs a stale entry until the guest looks again. */
static uint8_t vfs_fold(uint8_t c) { return hfs_case_insensitive && c >= 'A' && c <= 'Z' ? (uint8_t)(c + 32) : c; }
static uint32_t vfs_hash(uint32_t parent, const char *name, size_t len)
{
    uint32_t h = 2166136261u ^ parent;
    for (size_t i = 0; i < len; i++) { h ^= vfs_fold((uint8_t)name[i]); h *= 16777619u; }
    return h & (VFS_HASH - 1);
}
static int vfs_name_eq(const char *a, const char *b, size_t len)
{
    for (size_t i = 0; i < len; i++) if (vfs_fold((uint8_t)a[i]) != vfs_fold((uint8_t)b[i])) return 0;
    return 1;
}
static uint64_t vfs_nodeid(const VfsShare *s, uint32_t i) { return (uint64_t)s->nodes[i].gen << 32 | s->idbits | i; }
/* A node id from the guest -> index, or 0 if it names no live node. */
static uint32_t vfs_node(const VfsShare *s, uint64_t id)
{
    uint32_t i = (uint32_t)id, gen = (uint32_t)(id >> 32);
    if ((i & 0xFFFF0000u) != s->idbits) return 0;
    i &= 0xFFFFu;
    if (i == 0 || i >= VFS_MAX_NODES || i >= s->ntop) return 0;
    if (!s->nodes[i].used || s->nodes[i].gen != gen) return 0;
    return i;
}
static void vfs_unhash(VfsShare *s, uint32_t i)
{
    VfsNode *n = &s->nodes[i];
    if (!n->name) return;
    uint32_t *p = &s->hash[vfs_hash(n->parent, n->name, strlen(n->name))];
    while (*p && *p != i) p = &s->nodes[*p].hnext;
    if (*p == i) *p = n->hnext;
    n->hnext = 0;
}
static void vfs_rehash(VfsShare *s, uint32_t i)
{
    VfsNode *n = &s->nodes[i];
    uint32_t b = vfs_hash(n->parent, n->name, strlen(n->name));
    n->hnext = s->hash[b];
    s->hash[b] = i;
}
/* Free nodes nobody holds any more, walking up to the root. */
static void vfs_node_put(VfsShare *s, uint32_t i)
{
    for (int depth = 0; i != VFS_ROOT && depth <= (int)VFS_MAX_NODES; depth++) {
        VfsNode *n = &s->nodes[i];
        if (!n->used || n->nlookup || n->children) return;
        if (!n->gone) vfs_unhash(s, i);
        uint32_t p = n->parent;
        free(n->name);
        n->name = NULL; n->used = 0; n->gen++;
        s->free_nodes[s->nfree++] = i;
        s->nused--;
        if (s->nodes[p].children) s->nodes[p].children--;
        i = p;
    }
}
static uint32_t vfs_find(VfsShare *s, uint32_t parent, const char *name, size_t len)
{
    for (uint32_t i = s->hash[vfs_hash(parent, name, len)], k = 0; i && k < VFS_MAX_NODES; i = s->nodes[i].hnext, k++) {
        VfsNode *n = &s->nodes[i];
        if (n->parent == parent && strlen(n->name) == len && vfs_name_eq(n->name, name, len)) return i;
    }
    return 0;
}
static int vfs_depth(const VfsShare *s, uint32_t i)
{
    int d = 0;
    while (i != VFS_ROOT) {
        if (++d > VFS_MAX_DEPTH) return d;
        i = s->nodes[i].parent;
    }
    return d;
}
/* The node for parent/name, created if new; one more lookup either way.
 * 0 = the table is full (or the tree is too deep). */
static uint32_t vfs_node_get(VfsShare *s, uint32_t parent, const char *name, size_t len)
{
    uint32_t i = vfs_find(s, parent, name, len);
    if (i) { s->nodes[i].nlookup++; return i; }
    if (vfs_depth(s, parent) >= VFS_MAX_DEPTH) return 0;
    if (s->nfree) i = s->free_nodes[--s->nfree];
    else if (s->ntop < VFS_MAX_NODES) i = s->ntop++;
    else return 0;
    char *nm = malloc(len + 1);
    if (!nm) { s->free_nodes[s->nfree++] = i; return 0; }
    memcpy(nm, name, len); nm[len] = 0;
    VfsNode *n = &s->nodes[i];
    n->used = 1; n->gone = 0; n->parent = parent; n->children = 0; n->nlookup = 1; n->name = nm;
    s->nodes[parent].children++;
    s->nused++;
    vfs_rehash(s, i);
    return i;
}
/* The entry was removed or replaced on the host by our own request. */
static void vfs_node_gone(VfsShare *s, uint32_t i)
{
    if (!i || s->nodes[i].gone) return;
    vfs_unhash(s, i);
    s->nodes[i].gone = 1;
}

/* Open node i's directory (i itself), walking from the root one name at a
 * time. *d is the root itself for the root (do not close that one). */
static int vfs_walk(VfsShare *s, uint32_t i, HfsH *d)
{
    uint32_t path[VFS_MAX_DEPTH];
    int n = 0;
    while (i != VFS_ROOT) {
        if (n >= VFS_MAX_DEPTH) return -VFS_ENAMETOOLONG;
        if (s->nodes[i].gone) return -VFS_ENOENT;
        path[n++] = i;
        i = s->nodes[i].parent;
    }
    HfsH cur = s->root;
    while (n > 0) {
        HfsH next = HFS_NONE;
        int r = hfs_dir_open(cur, s->nodes[path[--n]].name, &next);
        if (cur != s->root) hfs_close(cur);
        if (r) return r;
        cur = next;
    }
    *d = cur;
    return 0;
}
static void vfs_unwalk(VfsShare *s, HfsH d) { if (d != s->root && d != HFS_NONE) hfs_close(d); }
/* Node i as an entry: its parent directory open in *d, its name in *name.
 * The root has no parent: -EINVAL (callers handle the root themselves). */
static int vfs_entry(VfsShare *s, uint32_t i, HfsH *d, const char **name)
{
    if (i == VFS_ROOT) return -VFS_EINVAL;
    if (s->nodes[i].gone) return -VFS_ENOENT;
    *name = s->nodes[i].name;
    return vfs_walk(s, s->nodes[i].parent, d);
}
static int vfs_node_stat(VfsShare *s, uint32_t i, HfsAttr *a)
{
    if (i == VFS_ROOT) return hfs_fstat(s->root, a);
    HfsH d; const char *nm;
    int r = vfs_entry(s, i, &d, &nm);
    if (r) return r;
    r = hfs_stat(d, nm, a);
    vfs_unwalk(s, d);
    return r;
}

/* ------------------------------------------------------------ handles */
/* 0: the share's table is full, or the descriptor budget shared with the
 * other shares and the NAT is used up (fd_budget.h): ENFILE to the guest. */
static uint32_t vfs_handle_new(VfsShare *s)
{
    if (!fd_budget_room(1)) {
        if (!vfs_budget_told++)
            fprintf(stderr, "virtio-fs: the guest holds %u files and the NAT %u sockets, all vslop allows (%u host "
                    "descriptors); opening more fails (ENFILE) until some are closed\n", (unsigned)vfs_fds,
                    (unsigned)(fd_budget_used() - vfs_fds_open()), (unsigned)fd_budget_limit());
        return 0;
    }
    for (uint32_t i = 1; i < VFS_MAX_HANDLES; i++)
        if (!s->handles[i].used) {
            VfsHandle *h = &s->handles[i];
            uint32_t gen = h->gen;
            memset(h, 0, sizeof *h);
            h->gen = gen; h->used = 1; h->h = HFS_NONE;
            vfs_fds++;
            return i;
        }
    return 0;
}
/* A handle taken by vfs_handle_new() that was never given to the guest. */
static void vfs_handle_drop(VfsShare *s, uint32_t k)
{
    if (!k || !s->handles[k].used) return;
    s->handles[k].used = 0;
    vfs_fds--;
}
static uint64_t vfs_fh(const VfsShare *s, uint32_t i) { return (uint64_t)s->handles[i].gen << 32 | s->idbits | i; }
static VfsHandle *vfs_handle(VfsShare *s, uint64_t fh, int isdir)
{
    uint32_t i = (uint32_t)fh;
    if ((i & 0xFFFF0000u) != s->idbits) return NULL;
    i &= 0xFFFFu;
    if (i == 0 || i >= VFS_MAX_HANDLES) return NULL;
    VfsHandle *h = &s->handles[i];
    if (!h->used || h->gen != (uint32_t)(fh >> 32) || h->isdir != isdir) return NULL;
    return h;
}
static void vfs_handle_free(VfsHandle *h)
{
    if (h->h != HFS_NONE) hfs_close(h->h);
    if (h->l) hfs_list_close(h->l);
    h->h = HFS_NONE; h->l = NULL;
    if (h->used) vfs_fds--;
    h->used = 0; h->gen++;
}

/* Forget everything (device reset, FUSE_DESTROY). */
static void vfs_forget_all(VfsShare *s)
{
    if (s->handles)
        for (uint32_t i = 0; i < VFS_MAX_HANDLES; i++) if (s->handles[i].used) vfs_handle_free(&s->handles[i]);
    if (s->nodes) {
        for (uint32_t i = 0; i < s->ntop; i++) { free(s->nodes[i].name); s->nodes[i].name = NULL; s->nodes[i].used = 0; s->nodes[i].gen++; }
        memset(s->hash, 0, VFS_HASH * sizeof *s->hash);
        s->nodes[VFS_ROOT].used = 1; s->nodes[VFS_ROOT].gen = 0; s->nodes[VFS_ROOT].parent = VFS_ROOT;
        s->nodes[VFS_ROOT].nlookup = 1; s->nodes[VFS_ROOT].children = 0; s->nodes[VFS_ROOT].gone = 0;
        s->ntop = 2; s->nfree = 0; s->nused = 1;
    }
    s->inited = 0;
    if (s->hub)   /* the hub's driver went: so did what it held in every folder */
        for (int k = 0; k < VFS_HUB_MAX; k++) if (vfs_subs[k] && vfs_subs[k]->shown) vfs_forget_all(vfs_subs[k]);
}

/* ------------------------------------------------------------ replies */
static void vfs_attr(const VfsShare *s, uint8_t *p, const HfsAttr *a0)
{
    HfsAttr ac = *a0, *a = &ac;
    if (!hfs_host_owners) {   /* Windows host (R3-7): one owner, the guest's; ,ro: no write bits */
        a->uid = s->uid; a->gid = s->gid;
        if (s->ro) a->mode &= ~0222u;
    }
    memset(p, 0, 88);
    vfs_p64(p + 0, a->ino); vfs_p64(p + 8, a->size); vfs_p64(p + 16, a->blocks);
    vfs_p64(p + 24, (uint64_t)a->atime); vfs_p64(p + 32, (uint64_t)a->mtime); vfs_p64(p + 40, (uint64_t)a->ctime);
    vfs_p32(p + 48, a->atime_ns); vfs_p32(p + 52, a->mtime_ns); vfs_p32(p + 56, a->ctime_ns);
    vfs_p32(p + 60, a->mode); vfs_p32(p + 64, a->nlink ? a->nlink : 1);
    vfs_p32(p + 68, a->uid); vfs_p32(p + 72, a->gid);
    vfs_p32(p + 80, 4096);   /* blksize */
}
static void vfs_entry_out(VfsShare *s, uint8_t *p, uint32_t node, const HfsAttr *a)
{
    memset(p, 0, 40);
    if (node) { vfs_p64(p, vfs_nodeid(s, node)); vfs_p64(p + 8, s->nodes[node].gen); }
    vfs_p64(p + 16, 1); vfs_p64(p + 24, 1);   /* entry and attributes valid for 1 s: the host may change them */
    vfs_attr(s, p + 40, a);
}
static void vfs_attr_out(const VfsShare *s, uint8_t *p, const HfsAttr *a)
{
    memset(p, 0, 16);
    vfs_p64(p, 1);
    vfs_attr(s, p + 16, a);
}

/* ------------------------------------------------------------ requests */
#define VFS_NOREPLY 1   /* returned by an op: no reply at all */
typedef struct {
    uint32_t len, opcode;
    uint64_t unique, nodeid;
    uint32_t uid, gid;           /* the calling guest process's (in_header) */
    const uint8_t *b;            /* body, inside s->req */
    uint32_t blen;
    uint64_t room;               /* bytes the reply payload may have */
    uint32_t rlen;               /* reply payload built in s->rep + 16 */
} VfsReq;

/* A NUL-terminated name at body offset *off: validated, *off moved past. */
static int vfs_name_at(const VfsReq *q, uint32_t *off, const char **name, size_t *len)
{
    if (*off >= q->blen) return -VFS_EINVAL;
    const char *p = (const char *)q->b + *off;
    const void *z = memchr(p, 0, q->blen - *off);
    if (!z) return -VFS_EINVAL;
    *len = (size_t)((const char *)z - p);
    *name = p;
    *off += (uint32_t)*len + 1;
    if (*len > 255) return -VFS_ENAMETOOLONG;
    return vfs_name_ok(p, *len) ? 0 : -VFS_EINVAL;
}
static uint8_t *vfs_payload(VfsShare *s, VfsReq *q, uint32_t n)
{
    if (n > q->room) return NULL;
    q->rlen = n;
    return s->rep + 16;
}
#define NEED(n) do { if (q->blen < (uint32_t)(n)) return -VFS_EINVAL; } while (0)
#define DIR_NODE(var) uint32_t var = vfs_node(s, q->nodeid); if (!var) return -VFS_ENOENT; if (s->nodes[var].gone) return -VFS_ENOENT

static int vfs_op_init(VfsShare *s, VfsReq *q)
{
    NEED(16);
    uint32_t major = vfs_g32(q->b), minor = vfs_g32(q->b + 4), ra = vfs_g32(q->b + 8), fl = vfs_g32(q->b + 12);
    if (major != 7 || minor < 12) {
        if (major > 7) {   /* tell a newer client our major version; it may retry */
            uint8_t *o = vfs_payload(s, q, 8);
            if (!o) return -VFS_EINVAL;
            vfs_p32(o, 7); vfs_p32(o + 4, 31);
            return 0;
        }
        return -VFS_EPROTO;
    }
    vfs_forget_all(s);
    s->minor = minor;
    /* a host without owners shows the share as the mounting user's, as
     * virtiofsd's default; ,uid=/,gid= choose another */
    if (!s->uid_set) s->uid = q->uid;
    if (!s->gid_set) s->gid = q->gid;
    const uint32_t ours = 1u | 1u << 5 | 1u << 12 | 1u << 13 | 1u << 22;
    /* ASYNC_READ, BIG_WRITES, AUTO_INVAL_DATA, DO_READDIRPLUS, MAX_PAGES */
    uint8_t *o = vfs_payload(s, q, minor < 23 ? 24 : 64);
    if (!o) return -VFS_EINVAL;
    memset(o, 0, 64 < q->room ? 64 : (size_t)q->room);
    vfs_p32(o, 7); vfs_p32(o + 4, 31);
    vfs_p32(o + 8, ra < VFS_MAX_IO ? ra : VFS_MAX_IO);
    vfs_p32(o + 12, fl & ours);
    vfs_p16(o + 16, 16); vfs_p16(o + 18, 12);
    vfs_p32(o + 20, VFS_MAX_IO);        /* max_write */
    if (minor >= 23) {
        vfs_p32(o + 24, 1);             /* time granularity: 1 ns */
        vfs_p16(o + 28, VFS_MAX_IO / 4096);   /* max_pages */
    }
    s->inited = 1;
    return 0;
}

static int vfs_op_lookup(VfsShare *s, VfsReq *q)
{
    DIR_NODE(p);
    uint32_t off = 0;
    if (q->blen == 0 || !memchr(q->b, 0, q->blen)) return -VFS_EINVAL;
    const char *nm = (const char *)q->b;
    size_t len = strlen(nm);
    uint32_t i;
    HfsAttr a;
    int r;
    if ((len == 1 && nm[0] == '.') || (len == 2 && nm[0] == '.' && nm[1] == '.')) {
        /* resolved in vslop's own table, never on the host: ".." of the root is the root */
        i = len == 1 ? p : s->nodes[p].parent;
        if ((r = vfs_node_stat(s, i, &a))) return r;
        s->nodes[i].nlookup++;
    } else {
        if ((r = vfs_name_at(q, &off, &nm, &len))) return r;
        HfsH d;
        if ((r = vfs_walk(s, p, &d))) return r;
        r = hfs_stat(d, nm, &a);
        vfs_unwalk(s, d);
        if (r) return r;
        if (!(i = vfs_node_get(s, p, nm, len))) return -VFS_ENFILE;
    }
    uint8_t *o = vfs_payload(s, q, 128);
    if (!o) { s->nodes[i].nlookup--; vfs_node_put(s, i); return -VFS_EINVAL; }
    vfs_entry_out(s, o, i, &a);
    return 0;
}

static void vfs_forget_one(VfsShare *s, uint64_t id, uint64_t n)
{
    uint32_t i = vfs_node(s, id);
    if (!i || i == VFS_ROOT) return;
    VfsNode *nd = &s->nodes[i];
    nd->nlookup -= n < nd->nlookup ? n : nd->nlookup;
    vfs_node_put(s, i);
}
static int vfs_op_forget(VfsShare *s, VfsReq *q)
{
    if (q->blen >= 8) vfs_forget_one(s, q->nodeid, vfs_g64(q->b));
    return VFS_NOREPLY;
}
static int vfs_op_batch_forget(VfsShare *s, VfsReq *q)
{
    if (q->blen < 8) return VFS_NOREPLY;
    uint32_t n = vfs_g32(q->b), max = (q->blen - 8) / 16;
    if (n > max) n = max;
    for (uint32_t k = 0; k < n; k++) vfs_forget_one(s, vfs_g64(q->b + 8 + 16 * k), vfs_g64(q->b + 16 + 16 * k));
    return VFS_NOREPLY;
}

static int vfs_op_getattr(VfsShare *s, VfsReq *q)
{
    DIR_NODE(i);
    HfsAttr a;
    int r;
    VfsHandle *h = NULL;
    if (q->blen >= 16 && (vfs_g32(q->b) & 1)) h = vfs_handle(s, vfs_g64(q->b + 8), 0);   /* FUSE_GETATTR_FH */
    if (h && h->h != HFS_NONE) r = hfs_fstat(h->h, &a);
    else r = vfs_node_stat(s, i, &a);
    if (r) return r;
    uint8_t *o = vfs_payload(s, q, 104);
    if (!o) return -VFS_EINVAL;
    vfs_attr_out(s, o, &a);
    return 0;
}

/* ,reserve=MB (review D3): 0, or -ENOSPC when writing `bytes` more would
 * leave the host drive under the share's reserve. The drive is looked at
 * once a second, and at once when the estimate (free at the last look less
 * what was written since) reaches the reserve. */
#define VFS_SPACE_NS 1000000000ull
static int vfs_space(VfsShare *s, uint64_t bytes)
{
    if (!s->reserve) return 0;
    uint64_t now = host_ns(), est = s->fs_free == UINT64_MAX ? UINT64_MAX
                                  : s->fs_free > s->fs_since ? s->fs_free - s->fs_since : 0;
    int stale = !s->fs_at || now - s->fs_at >= VFS_SPACE_NS;
    if (stale || (est != UINT64_MAX && est < s->reserve + bytes && now - s->fs_at >= VFS_SPACE_NS / 20)) {
        s->fs_free = host_free_space(s->path, NULL, 0);
        s->fs_at = now ? now : 1;
        s->fs_since = 0;
        est = s->fs_free;
    }
    if (est == UINT64_MAX) return 0;                  /* cannot tell: the host's own limit applies */
    if (est < s->reserve || bytes > est - s->reserve) {
        static unsigned told;
        if (!told++)
            fprintf(stderr, "virtio-fs: share %s: the host drive is down to its reserve (%llu MB, ,reserve=); "
                    "the guest's writes there fail with ENOSPC until there is room\n", s->tag,
                    (unsigned long long)(s->reserve >> 20));
        return -VFS_ENOSPC;
    }
    s->fs_since += bytes;
    return 0;
}

static int vfs_op_setattr(VfsShare *s, VfsReq *q)
{
    NEED(88);
    uint32_t i = vfs_node(s, q->nodeid);
    if (!i) return -VFS_ENOENT;
    if (s->ro) return -VFS_EROFS;
    uint32_t valid = vfs_g32(q->b);
    /* FATTR_UID, FATTR_GID: vslop cannot give files away. Without host
     * owners (Windows) a chown to the owner every entry has is a no-op
     * (cp -p, rsync -o). */
    if (valid & (2 | 4)) {
        if (hfs_host_owners) return -VFS_EPERM;
        if (((valid & 2) && vfs_g32(q->b + 76) != s->uid) || ((valid & 4) && vfs_g32(q->b + 80) != s->gid)) return -VFS_EPERM;
    }
    HfsSet st;
    memset(&st, 0, sizeof st);
    if (valid & 8) { st.size_set = 1; st.size = vfs_g64(q->b + 16); if (st.size > (1ull << 62)) return -VFS_EFBIG; }
    if (valid & 1) { st.mode_set = 1; st.mode = vfs_g32(q->b + 68) & 0777; }   /* no setuid, setgid, sticky */
    if (valid & 16) { st.atime_set = 1; st.atime = (int64_t)vfs_g64(q->b + 32); st.atime_ns = vfs_g32(q->b + 56); }
    if (valid & 32) { st.mtime_set = 1; st.mtime = (int64_t)vfs_g64(q->b + 40); st.mtime_ns = vfs_g32(q->b + 60); }
    if (valid & 128) { st.atime_set = 1; st.atime_now = 1; }
    if (valid & 256) { st.mtime_set = 1; st.mtime_now = 1; }
    if ((st.atime_set && !st.atime_now && st.atime_ns > 999999999u) ||
        (st.mtime_set && !st.mtime_now && st.mtime_ns > 999999999u)) return -VFS_EINVAL;
    /* FATTR_CTIME, LOCKOWNER, KILL_SUIDGID: nothing to do */
    VfsHandle *h = (valid & 64) ? vfs_handle(s, vfs_g64(q->b + 8), 0) : NULL;
    int r;
    HfsAttr a;
    if (st.size_set && (r = vfs_space(s, 0))) return r;   /* (may grow the file) */
    if (h && h->h != HFS_NONE && h->wr) {   /* (a read-only handle may lack the right to change attributes) */
        if ((r = hfs_setattr(HFS_NONE, NULL, h->h, &st))) return r;
        r = hfs_fstat(h->h, &a);
    } else if (i == VFS_ROOT) {
        if (st.size_set) return -VFS_EISDIR;
        if ((r = hfs_setattr(s->root, NULL, HFS_NONE, &st))) return r;
        r = hfs_fstat(s->root, &a);
    } else {
        HfsH d; const char *nm;
        if ((r = vfs_entry(s, i, &d, &nm))) return r;
        r = hfs_setattr(d, nm, HFS_NONE, &st);
        if (!r) r = hfs_stat(d, nm, &a);
        vfs_unwalk(s, d);
    }
    if (r) return r;
    uint8_t *o = vfs_payload(s, q, 104);
    if (!o) return -VFS_EINVAL;
    vfs_attr_out(s, o, &a);
    return 0;
}

/* Linux open flags -> HFS_O_*; refuses writing on a read-only share. */
static int vfs_oflags(VfsShare *s, uint32_t fl, int *hf)
{
    uint32_t acc = fl & 3;
    if (acc == 3) return -VFS_EINVAL;
    *hf = acc == 0 ? HFS_O_READ : acc == 1 ? HFS_O_WRITE : HFS_O_READ | HFS_O_WRITE;
    if (fl & 01000) *hf |= HFS_O_TRUNC;               /* O_TRUNC */
    if ((*hf & (HFS_O_WRITE | HFS_O_TRUNC)) && s->ro) return -VFS_EROFS;
    if ((*hf & HFS_O_TRUNC) && !(*hf & HFS_O_WRITE)) *hf |= HFS_O_WRITE;
    return 0;
}

static int vfs_op_open(VfsShare *s, VfsReq *q)
{
    NEED(8);
    DIR_NODE(i);
    int hf, r;
    if ((r = vfs_oflags(s, vfs_g32(q->b), &hf))) return r;
    if (i == VFS_ROOT) return -VFS_EISDIR;
    uint32_t k = vfs_handle_new(s);
    if (!k) return -VFS_ENFILE;
    HfsH d, f; const char *nm;
    if ((r = vfs_entry(s, i, &d, &nm))) { vfs_handle_drop(s, k); return r; }
    r = hfs_open(d, nm, hf, 0, &f);
    vfs_unwalk(s, d);
    if (r) { vfs_handle_drop(s, k); return r; }
    uint8_t *o = vfs_payload(s, q, 16);
    if (!o) { hfs_close(f); vfs_handle_drop(s, k); return -VFS_EINVAL; }
    s->handles[k].h = f; s->handles[k].wr = (hf & HFS_O_WRITE) != 0;
    s->handles[k].node = i; s->handles[k].ngen = s->nodes[i].gen; s->handles[k].hf = hf & (HFS_O_READ | HFS_O_WRITE);
    memset(o, 0, 16);
    vfs_p64(o, vfs_fh(s, k));
    return 0;
}

/* CREATE and MKNOD: a new regular file in directory node p. */
static int vfs_create(VfsShare *s, VfsReq *q, uint32_t p, const char *nm, size_t len, int hf, uint32_t mode, int keep_open)
{
    if (s->ro) return -VFS_EROFS;
    if (s->nused >= VFS_MAX_NODES - 1) return -VFS_ENFILE;
    int r0 = vfs_space(s, 4096);
    if (r0) return r0;
    uint32_t k = 0;
    if (keep_open && !(k = vfs_handle_new(s))) return -VFS_ENFILE;
    HfsH d, f;
    HfsAttr a;
    int r = vfs_walk(s, p, &d);
    if (!r) {
        r = hfs_open(d, nm, hf | HFS_O_CREATE, mode & 0777, &f);
        if (!r) {
            r = hfs_fstat(f, &a);
            if (r) hfs_close(f);
        }
        vfs_unwalk(s, d);
    }
    if (r) { vfs_handle_drop(s, k); return r; }
    uint32_t i = vfs_node_get(s, p, nm, len);
    uint8_t *o = i ? vfs_payload(s, q, keep_open ? 144 : 128) : NULL;
    if (!o) {   /* the file exists now; the guest will look it up again */
        hfs_close(f);
        vfs_handle_drop(s, k);
        if (i) { s->nodes[i].nlookup--; vfs_node_put(s, i); }
        return i ? -VFS_EINVAL : -VFS_ENFILE;
    }
    vfs_entry_out(s, o, i, &a);
    if (keep_open) {
        s->handles[k].h = f; s->handles[k].wr = (hf & HFS_O_WRITE) != 0;
        s->handles[k].node = i; s->handles[k].ngen = s->nodes[i].gen; s->handles[k].hf = hf & (HFS_O_READ | HFS_O_WRITE);
        memset(o + 128, 0, 16);
        vfs_p64(o + 128, vfs_fh(s, k));
    } else hfs_close(f);
    return 0;
}
static int vfs_op_create(VfsShare *s, VfsReq *q)
{
    NEED(16);
    DIR_NODE(p);
    uint32_t fl = vfs_g32(q->b), mode = vfs_g32(q->b + 4), off = 16;
    const char *nm; size_t len;
    int r, hf;
    if ((r = vfs_name_at(q, &off, &nm, &len))) return r;
    if (s->ro) return -VFS_EROFS;
    if ((r = vfs_oflags(s, fl, &hf))) return r;
    if (fl & 0200) hf |= HFS_O_EXCL;                  /* O_EXCL */
    return vfs_create(s, q, p, nm, len, hf, mode, 1);
}
static int vfs_op_mknod(VfsShare *s, VfsReq *q)
{
    NEED(16);
    DIR_NODE(p);
    uint32_t mode = vfs_g32(q->b), off = 16;
    const char *nm; size_t len;
    int r;
    if ((r = vfs_name_at(q, &off, &nm, &len))) return r;
    if (s->ro) return -VFS_EROFS;
    if ((mode & 0170000) != VFS_S_IFREG) return -VFS_EPERM;   /* no devices, FIFOs or sockets */
    return vfs_create(s, q, p, nm, len, HFS_O_WRITE | HFS_O_EXCL, mode, 0);
}
static int vfs_op_mkdir(VfsShare *s, VfsReq *q)
{
    NEED(8);
    DIR_NODE(p);
    uint32_t mode = vfs_g32(q->b), off = 8;
    const char *nm; size_t len;
    int r;
    if ((r = vfs_name_at(q, &off, &nm, &len))) return r;
    if (s->ro) return -VFS_EROFS;
    if (s->nused >= VFS_MAX_NODES - 1) return -VFS_ENFILE;
    if ((r = vfs_space(s, 4096))) return r;
    HfsH d;
    HfsAttr a;
    if ((r = vfs_walk(s, p, &d))) return r;
    r = hfs_mkdir(d, nm, mode & 0777);
    if (!r) r = hfs_stat(d, nm, &a);
    vfs_unwalk(s, d);
    if (r) return r;
    uint32_t i = vfs_node_get(s, p, nm, len);
    if (!i) return -VFS_ENFILE;
    uint8_t *o = vfs_payload(s, q, 128);
    if (!o) { s->nodes[i].nlookup--; vfs_node_put(s, i); return -VFS_EINVAL; }
    vfs_entry_out(s, o, i, &a);
    return 0;
}
static int vfs_op_unlink(VfsShare *s, VfsReq *q, int isdir)
{
    DIR_NODE(p);
    uint32_t off = 0;
    const char *nm; size_t len;
    int r;
    if ((r = vfs_name_at(q, &off, &nm, &len))) return r;
    if (s->ro) return -VFS_EROFS;
    HfsH d;
    if ((r = vfs_walk(s, p, &d))) return r;
    r = hfs_unlink(d, nm, isdir);
    vfs_unwalk(s, d);
    if (!r) vfs_node_gone(s, vfs_find(s, p, nm, len));
    return r;
}
static int vfs_op_rename(VfsShare *s, VfsReq *q, int v2)
{
    NEED(v2 ? 16 : 8);
    DIR_NODE(p1);
    uint32_t p2 = vfs_node(s, vfs_g64(q->b)), fl = v2 ? vfs_g32(q->b + 8) : 0, off = v2 ? 16 : 8;
    const char *n1, *n2; size_t l1, l2;
    int r;
    if ((r = vfs_name_at(q, &off, &n1, &l1)) || (r = vfs_name_at(q, &off, &n2, &l2))) return r;
    if (!p2 || s->nodes[p2].gone) return -VFS_ENOENT;
    if (s->ro) return -VFS_EROFS;
    if (fl & ~1u) return -VFS_EINVAL;                 /* RENAME_EXCHANGE, RENAME_WHITEOUT: no */
    HfsH d1, d2;
    if ((r = vfs_walk(s, p1, &d1))) return r;
    if ((r = vfs_walk(s, p2, &d2))) { vfs_unwalk(s, d1); return r; }
    r = hfs_rename(d1, n1, d2, n2, (fl & 1) ? HFS_RENAME_NOREPLACE : 0);
    vfs_unwalk(s, d1); vfs_unwalk(s, d2);
    if (r) return r;
    uint32_t moved = vfs_find(s, p1, n1, l1), over = vfs_find(s, p2, n2, l2);
    if (over && over != moved) vfs_node_gone(s, over);
    if (moved) {
        char *nn = malloc(l2 + 1);
        if (!nn) { vfs_node_gone(s, moved); return 0; }
        memcpy(nn, n2, l2); nn[l2] = 0;
        vfs_unhash(s, moved);
        free(s->nodes[moved].name);
        s->nodes[moved].name = nn;
        uint32_t old = s->nodes[moved].parent;
        s->nodes[moved].parent = p2;
        s->nodes[p2].children++;
        vfs_rehash(s, moved);
        if (s->nodes[old].children) s->nodes[old].children--;
        vfs_node_put(s, old);
    }
    return 0;
}

static int vfs_op_read(VfsShare *s, VfsReq *q)
{
    NEED(24);
    VfsHandle *h = vfs_handle(s, vfs_g64(q->b), 0);
    if (!h || h->h == HFS_NONE) return -VFS_EBADF;
    uint64_t off = vfs_g64(q->b + 8);
    uint32_t n = vfs_g32(q->b + 16), got = 0;
    if (n > VFS_MAX_IO) n = VFS_MAX_IO;
    if (n > q->room) n = (uint32_t)q->room;
    if (off > (1ull << 62)) return -VFS_EINVAL;
    int r = hfs_pread(h->h, off, s->rep + 16, n, &got);
    if (r) return r;
    q->rlen = got;
    return 0;
}
static int vfs_op_write(VfsShare *s, VfsReq *q)
{
    NEED(40);
    VfsHandle *h = vfs_handle(s, vfs_g64(q->b), 0);
    if (!h || h->h == HFS_NONE) return -VFS_EBADF;
    if (s->ro) return -VFS_EROFS;
    if (!h->wr) return -VFS_EBADF;
    uint64_t off = vfs_g64(q->b + 8);
    uint32_t n = vfs_g32(q->b + 16), put = 0;
    if (n > q->blen - 40 || n > VFS_MAX_IO) return -VFS_EINVAL;
    if (off > (1ull << 62) || n > (1ull << 62) - off) return -VFS_EFBIG;
    int r = vfs_space(s, n);
    if (r) return r;
    r = hfs_pwrite(h->h, off, q->b + 40, n, &put);
    if (r) return r;
    uint8_t *o = vfs_payload(s, q, 8);
    if (!o) return -VFS_EINVAL;
    vfs_p32(o, put); vfs_p32(o + 4, 0);
    return 0;
}
static int vfs_op_release(VfsShare *s, VfsReq *q, int isdir)
{
    NEED(8);
    VfsHandle *h = vfs_handle(s, vfs_g64(q->b), isdir);
    if (!h) return -VFS_EBADF;
    vfs_handle_free(h);
    return 0;
}
static int vfs_op_fsync(VfsShare *s, VfsReq *q)
{
    NEED(8);
    VfsHandle *h = vfs_handle(s, vfs_g64(q->b), 0);
    if (!h || h->h == HFS_NONE) return -VFS_EBADF;
    return h->wr ? hfs_fsync(h->h) : 0;
}
static int vfs_op_flush(VfsShare *s, VfsReq *q)
{
    NEED(8);
    return vfs_handle(s, vfs_g64(q->b), 0) ? 0 : -VFS_EBADF;
}
static int vfs_op_fallocate(VfsShare *s, VfsReq *q)
{
    NEED(32);
    VfsHandle *h = vfs_handle(s, vfs_g64(q->b), 0);
    if (!h || h->h == HFS_NONE) return -VFS_EBADF;
    if (s->ro) return -VFS_EROFS;
    if (!h->wr) return -VFS_EBADF;
    uint64_t off = vfs_g64(q->b + 8), len = vfs_g64(q->b + 16);
    uint32_t mode = vfs_g32(q->b + 24);
    if (off > (1ull << 62) || len > (1ull << 62) - off) return -VFS_EFBIG;
    if (mode == 1) return 0;                          /* FALLOC_FL_KEEP_SIZE: advisory only */
    if (mode) return -VFS_EOPNOTSUPP;
    HfsAttr a;
    int r = hfs_fstat(h->h, &a);
    if (r) return r;
    if (off + len <= a.size) return 0;
    if ((r = vfs_space(s, off + len - a.size))) return r;
    HfsSet st;
    memset(&st, 0, sizeof st);
    st.size_set = 1; st.size = off + len;
    return hfs_setattr(HFS_NONE, NULL, h->h, &st);
}
static int vfs_op_statfs(VfsShare *s, VfsReq *q)
{
    HfsStatfs f;
    memset(&f, 0, sizeof f);
    int r = hfs_statfs(s->root, &f);
    if (r) return r;
    uint8_t *o = vfs_payload(s, q, 80);
    if (!o) return -VFS_EINVAL;
    memset(o, 0, 80);
    vfs_p64(o, f.blocks); vfs_p64(o + 8, f.bfree); vfs_p64(o + 16, f.bavail);
    vfs_p64(o + 24, f.files); vfs_p64(o + 32, f.ffree);
    vfs_p32(o + 40, f.bsize); vfs_p32(o + 44, 255); vfs_p32(o + 48, f.bsize);
    return 0;
}

static int vfs_op_opendir(VfsShare *s, VfsReq *q)
{
    DIR_NODE(i);
    uint32_t k = vfs_handle_new(s);
    if (!k) return -VFS_ENFILE;
    HfsH d;
    HfsList *l = NULL;
    int r = vfs_walk(s, i, &d);
    if (!r) { r = hfs_list_open(d, &l); vfs_unwalk(s, d); }
    if (r) { vfs_handle_drop(s, k); return r; }
    uint8_t *o = vfs_payload(s, q, 16);
    if (!o) { hfs_list_close(l); vfs_handle_drop(s, k); return -VFS_EINVAL; }
    VfsHandle *h = &s->handles[k];
    h->isdir = 1; h->l = l; h->pos = 0; h->stash = 0;
    h->node = i; h->ngen = s->nodes[i].gen; h->hf = HFS_O_READ;
    memset(o, 0, 16);
    vfs_p64(o, vfs_fh(s, k));
    vfs_p64(o + 8, 0);
    return 0;
}
/* The listing's entry number h->pos: "." and ".." first, then the host's.
 * 1 = an entry, 0 = the end, <0 = error. Does not advance. */
static int vfs_dir_peek(VfsHandle *h)
{
    if (h->stash) return 1;
    if (h->pos < 2) {
        strcpy(h->sname, h->pos ? ".." : ".");
        h->stype = VFS_S_IFDIR; h->sino = 0;
        h->stash = 1;
        return 1;
    }
    int r = hfs_list_next(h->l, h->sname, &h->stype, &h->sino);
    if (r == 1) h->stash = 1;
    return r;
}
static int vfs_op_readdir(VfsShare *s, VfsReq *q, int plus)
{
    NEED(24);
    DIR_NODE(dn);
    VfsHandle *h = vfs_handle(s, vfs_g64(q->b), 1);
    if (!h || !h->l) return -VFS_EBADF;
    uint64_t want = vfs_g64(q->b + 8);   /* an opaque cookie: the number of the next entry */
    uint32_t size = vfs_g32(q->b + 16);
    if (size > VFS_MAX_IO) size = VFS_MAX_IO;
    if (size > q->room) size = (uint32_t)q->room;
    if (want != h->pos) {
        /* seek: forward from here, backward by counting from the start
         * again; at most VFS_SEEK_MAX entries walked per request (AUD-04),
         * each charged to the doorbell's budget */
        if (want < h->pos) { hfs_list_rewind(h->l); h->pos = 0; h->stash = 0; }
        for (uint32_t k = 0; h->pos < want; k++) {
            if (k == VFS_SEEK_MAX) return -VFS_EINVAL;
            int r = vfs_dir_peek(h);
            if (r < 0) return r;
            if (r == 0) break;
            h->stash = 0; h->pos++;
            s->work += VFS_ENT_COST;
        }
    }
    HfsH d = HFS_NONE;
    int walked = 0;
    uint32_t used = 0;
    uint8_t *o = s->rep + 16;
    for (;;) {
        int r = vfs_dir_peek(h);
        if (r < 0) { if (!used) { if (walked) vfs_unwalk(s, d); return r; } break; }
        if (r == 0) break;
        size_t nl = strlen(h->sname);
        uint32_t rec = (uint32_t)((24 + nl + 7) & ~(size_t)7), full = rec + (plus ? 128 : 0);
        if (full > size - used) break;
        uint8_t *e = o + used;
        memset(e, 0, full);
        uint32_t type = h->stype;
        uint64_t ino = h->sino;
        if (plus) {
            uint32_t node = 0;
            HfsAttr a;
            memset(&a, 0, sizeof a);
            int dot = h->pos < 2;
            if (!dot) {
                if (!walked) { if (vfs_walk(s, dn, &d) == 0) walked = 1; else d = HFS_NONE; }
                s->work += VFS_STAT_COST;
                if (walked && hfs_stat(d, h->sname, &a) == 0) {
                    node = vfs_node_get(s, dn, h->sname, nl);   /* 0 if full: entry without attributes */
                    type = a.mode & 0170000; ino = a.ino;
                }
            }
            if (node) vfs_entry_out(s, e, node, &a);
            else {
                /* no node: "." and ".." (as libfuse sends them), or an entry
                 * vslop could not stat. The attributes still carry the file
                 * type: Windows' viofs takes it from here, and with mode 0 it
                 * listed "." and ".." as files, which then made recursive
                 * deletes fail ("Access to the path '.' is denied"). */
                memset(e, 0, 128);
                vfs_p64(e + 128 - 88, ino);
                vfs_p32(e + 128 - 88 + 60, dot ? (VFS_S_IFDIR | 0755) : type);   /* fuse_attr.mode */
                vfs_p32(e + 128 - 88 + 64, 1);                                     /* nlink */
            }
            e += 128;
        }
        vfs_p64(e, ino ? ino : 1);
        vfs_p64(e + 8, h->pos + 1);
        vfs_p32(e + 16, (uint32_t)nl);
        vfs_p32(e + 20, type == VFS_S_IFDIR ? 4 : 8);   /* DT_DIR, DT_REG */
        memcpy(e + 24, h->sname, nl);
        used += full;
        h->stash = 0; h->pos++;
    }
    if (walked) vfs_unwalk(s, d);
    q->rlen = used;
    return 0;
}

/* One request: s->req holds the copied readable part (n bytes). */
static int vfs_dispatch(VfsShare *s, VfsReq *q)
{
    if (!s->inited && q->opcode != 26) return -VFS_EIO;
    switch (q->opcode) {
    case 1:  return vfs_op_lookup(s, q);
    case 2:  return vfs_op_forget(s, q);
    case 3:  return vfs_op_getattr(s, q);
    case 4:  return vfs_op_setattr(s, q);
    case 5:  return -VFS_EINVAL;                      /* READLINK: no links are shown */
    case 6:  case 13: return -VFS_EPERM;              /* SYMLINK, LINK */
    case 8:  return vfs_op_mknod(s, q);
    case 9:  return vfs_op_mkdir(s, q);
    case 10: return vfs_op_unlink(s, q, 0);
    case 11: return vfs_op_unlink(s, q, 1);
    case 12: return vfs_op_rename(s, q, 0);
    case 14: return vfs_op_open(s, q);
    case 15: return vfs_op_read(s, q);
    case 16: return vfs_op_write(s, q);
    case 17: return vfs_op_statfs(s, q);
    case 18: return vfs_op_release(s, q, 0);
    case 20: return vfs_op_fsync(s, q);
    case 25: return vfs_op_flush(s, q);
    case 26: return vfs_op_init(s, q);
    case 27: return vfs_op_opendir(s, q);
    case 28: return vfs_op_readdir(s, q, 0);
    case 29: return vfs_op_release(s, q, 1);
    case 30: return 0;                                /* FSYNCDIR */
    case 35: return vfs_op_create(s, q);
    case 36: return VFS_NOREPLY;                      /* INTERRUPT: every request is already done */
    case 38: vfs_forget_all(s); return 0;             /* DESTROY */
    case 42: return vfs_op_batch_forget(s, q);
    case 43: return vfs_op_fallocate(s, q);
    case 44: return vfs_op_readdir(s, q, 1);
    case 45: return vfs_op_rename(s, q, 1);
    case 50: return 0;                                /* SYNCFS */
    default: return -VFS_ENOSYS;
    }
}

/* ------------------------------------------------------------ the hub
 * Its root is vslop's own, read-only directory: one entry per folder
 * shown (vfs_subs[]). Every other node id and handle carries its folder's
 * slot and epoch (VfsShare.idbits), and the request goes to that folder's
 * own FUSE server above, which checks them again. */
static VfsShare *vfs_sub_of(uint64_t id)
{
    uint32_t lo = (uint32_t)id, k = lo >> 24;
    if (!k || k > VFS_HUB_MAX) return NULL;
    VfsShare *s = vfs_subs[k - 1];
    return s && s->shown && (lo & 0xFFFF0000u) == s->idbits ? s : NULL;
}
static int vfs_hub_eq(const char *a, const char *b)   /* folder names: case ignored (Windows guests) */
{
    for (;; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a, y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b;
        if (x != y) return 0;
        if (!x) return 1;
    }
}
static VfsShare *vfs_sub_named(const char *name, int *slot)
{
    for (int k = 0; k < VFS_HUB_MAX; k++)
        if (vfs_subs[k] && vfs_hub_eq(vfs_subs[k]->tag, name)) { if (slot) *slot = k; return vfs_subs[k]; }
    return NULL;
}
static void vfs_hub_attr(const VfsShare *h, HfsAttr *a)
{
    memset(a, 0, sizeof *a);
    a->ino = 1; a->mode = VFS_S_IFDIR | 0555; a->nlink = 2;
    a->atime = a->mtime = a->ctime = (int64_t)vfs_hub_mtime;
    a->uid = h->uid; a->gid = h->gid;
}
/* A folder shown while the guest's driver runs: as FUSE_INIT left the hub. */
static void vfs_sub_init(const VfsShare *h, VfsShare *s)
{
    s->inited = h->inited; s->minor = h->minor;
    if (!s->uid_set) s->uid = h->uid;
    if (!s->gid_set) s->gid = h->gid;
}
static int vfs_hub_lookup(VfsShare *h, VfsReq *q)
{
    if (q->blen == 0 || !memchr(q->b, 0, q->blen)) return -VFS_EINVAL;
    const char *nm = (const char *)q->b;
    HfsAttr a;
    uint8_t *o = vfs_payload(h, q, 128);
    if (!o) return -VFS_EINVAL;
    if (!strcmp(nm, ".") || !strcmp(nm, "..")) {
        vfs_hub_attr(h, &a);
        h->nodes[VFS_ROOT].nlookup++;
        vfs_entry_out(h, o, VFS_ROOT, &a);
        return 0;
    }
    VfsShare *s = vfs_sub_named(nm, NULL);
    if (!s || !s->shown) { q->rlen = 0; return -VFS_ENOENT; }
    int r = hfs_fstat(s->root, &a);
    if (r) { q->rlen = 0; return r; }
    s->nodes[VFS_ROOT].nlookup++;
    vfs_entry_out(s, o, VFS_ROOT, &a);
    return 0;
}
/* READDIR(PLUS) of the hub's root: ".", "..", then the folders shown, by slot.
 * The offset is the entry's number; a folder going between two calls
 * moves the later ones up by one (as on a host whose folder changes). */
static int vfs_hub_readdir(VfsShare *h, VfsReq *q, int plus)
{
    NEED(24);
    VfsHandle *hd = vfs_handle(h, vfs_g64(q->b), 1);
    if (!hd) return -VFS_EBADF;
    uint64_t want = vfs_g64(q->b + 8);
    uint32_t size = vfs_g32(q->b + 16), used = 0;
    if (size > VFS_MAX_IO) size = VFS_MAX_IO;
    if (size > q->room) size = (uint32_t)q->room;
    const VfsShare *list[VFS_HUB_MAX + 2];
    uint64_t n = 2;
    list[0] = list[1] = NULL;
    for (int k = 0; k < VFS_HUB_MAX; k++) if (vfs_subs[k] && vfs_subs[k]->shown) list[n++] = vfs_subs[k];
    uint8_t *o = h->rep + 16;
    for (uint64_t e = want; e < n; e++) {
        const char *nm = e == 0 ? "." : e == 1 ? ".." : list[e]->tag;
        size_t nl = strlen(nm);
        uint32_t rec = (uint32_t)((24 + nl + 7) & ~(size_t)7), full = rec + (plus ? 128 : 0);
        if (full > size - used) break;
        uint8_t *p = o + used;
        memset(p, 0, full);
        uint64_t ino = 1;
        if (plus) {
            HfsAttr a;
            VfsShare *s = (VfsShare *)list[e];
            if (s && hfs_fstat(s->root, &a) == 0) {
                s->nodes[VFS_ROOT].nlookup++;
                vfs_entry_out(s, p, VFS_ROOT, &a);
                ino = a.ino;
            } else {   /* "." and "..": no node, the type in the mode (as vfs_op_readdir) */
                vfs_p64(p + 128 - 88, 1);
                vfs_p32(p + 128 - 88 + 60, VFS_S_IFDIR | 0555);
                vfs_p32(p + 128 - 88 + 64, 1);
            }
            p += 128;
        }
        vfs_p64(p, ino ? ino : 1);
        vfs_p64(p + 8, e + 1);
        vfs_p32(p + 16, (uint32_t)nl);
        vfs_p32(p + 20, 4);   /* DT_DIR */
        memcpy(p + 24, nm, nl);
        used += full;
        h->work += VFS_ENT_COST;
    }
    hd->pos = want;
    q->rlen = used;
    return 0;
}
static int vfs_hub_statfs(VfsShare *h, VfsReq *q)
{
    for (int k = 0; k < VFS_HUB_MAX; k++)   /* the first folder's drive: what a copy into the hub checks */
        if (vfs_subs[k] && vfs_subs[k]->shown) {
            VfsShare *s = vfs_subs[k];
            s->rep = h->rep;
            return vfs_op_statfs(s, q);
        }
    uint8_t *o = vfs_payload(h, q, 80);
    if (!o) return -VFS_EINVAL;
    memset(o, 0, 80);
    vfs_p32(o + 40, 4096); vfs_p32(o + 44, 255); vfs_p32(o + 48, 4096);
    return 0;
}
/* A request to the hub: its root here, the rest to the folder it names. */
static int vfs_hub_dispatch(VfsShare *h, VfsReq *q)
{
    if (!h->inited && q->opcode != 26) return -VFS_EIO;
    switch (q->opcode) {
    case 26: {
        int r = vfs_op_init(h, q);   /* (forgets what every folder held) */
        for (int k = 0; k < VFS_HUB_MAX; k++) if (vfs_subs[k] && vfs_subs[k]->shown) vfs_sub_init(h, vfs_subs[k]);
        return r;
    }
    case 38: vfs_forget_all(h); return 0;   /* DESTROY */
    case 36: return VFS_NOREPLY;
    case 2: {
        VfsShare *s = vfs_sub_of(q->nodeid);
        if (s) vfs_op_forget(s, q);
        return VFS_NOREPLY;
    }
    case 42: {
        if (q->blen < 8) return VFS_NOREPLY;
        uint32_t n = vfs_g32(q->b), max = (q->blen - 8) / 16;
        if (n > max) n = max;
        for (uint32_t k = 0; k < n; k++) {
            uint64_t id = vfs_g64(q->b + 8 + 16 * k);
            VfsShare *s = vfs_sub_of(id);
            if (s) vfs_forget_one(s, id, vfs_g64(q->b + 16 + 16 * k));
        }
        return VFS_NOREPLY;
    }
    }
    /* the requests on an open file or listing name it by its handle */
    int byfh = 0;
    switch (q->opcode) {
    case 15: case 16: case 18: case 20: case 25: case 28: case 29: case 30: case 43: case 44: byfh = 1; break;
    }
    uint64_t key = byfh ? (q->blen >= 8 ? vfs_g64(q->b) : 0) : q->nodeid;
    if ((uint32_t)key >> 24) {
        VfsShare *s = vfs_sub_of(key);
        if (!s) return byfh ? -VFS_EBADF : -VFS_ENOENT;
        if (q->opcode == 12 || q->opcode == 45) {   /* RENAME: both directories in one folder */
            if (q->blen < 8) return -VFS_EINVAL;
            if (vfs_sub_of(vfs_g64(q->b)) != s) return -VFS_EXDEV;
        }
        s->req = h->req; s->rep = h->rep;
        s->work = 0;
        int r = vfs_dispatch(s, q);
        h->work += s->work;
        return r;
    }
    /* the hub's own root (node 1) and its listings */
    if (!byfh && q->nodeid != VFS_ROOT) return -VFS_ENOENT;
    HfsAttr a;
    switch (q->opcode) {
    case 1: return vfs_hub_lookup(h, q);
    case 3: {
        uint8_t *o = vfs_payload(h, q, 104);
        if (!o) return -VFS_EINVAL;
        vfs_hub_attr(h, &a);
        vfs_attr_out(h, o, &a);
        return 0;
    }
    case 27: {
        uint32_t k = vfs_handle_new(h);
        if (!k) return -VFS_ENFILE;
        uint8_t *o = vfs_payload(h, q, 16);
        if (!o) { vfs_handle_drop(h, k); return -VFS_EINVAL; }
        VfsHandle *hd = &h->handles[k];
        hd->isdir = 1; hd->node = VFS_ROOT; hd->ngen = 0; hd->hf = HFS_O_READ;
        memset(o, 0, 16);
        vfs_p64(o, vfs_fh(h, k));
        return 0;
    }
    case 28: return vfs_hub_readdir(h, q, 0);
    case 44: return vfs_hub_readdir(h, q, 1);
    case 29: return vfs_op_release(h, q, 1);
    case 30: case 50: return 0;                       /* FSYNCDIR, SYNCFS */
    case 17: return vfs_hub_statfs(h, q);
    case 14: return -VFS_EISDIR;
    case 5:  return -VFS_EINVAL;
    case 6:  case 13: return -VFS_EPERM;
    case 4:  case 8: case 9: case 10: case 11: case 12: case 35: case 45: return -VFS_EACCES;   /* the root is vslop's */
    case 15: case 16: case 18: case 20: case 25: case 43: return -VFS_EBADF;   /* no files in the root */
    default: return -VFS_ENOSYS;
    }
}

/* Serve one chain from queue qi. */
static void vfs_serve(VfsShare *s, int qi)
{
    VioChain *c = &s->chain;
    uint64_t n = c->rd_len < VFS_REQ_MAX ? c->rd_len : VFS_REQ_MAX;
    n = vio_read(&s->v, c, 0, s->req, n);   /* the one copy out of guest memory */
    VfsReq q;
    memset(&q, 0, sizeof q);
    int r;
    s->nreq++;
    if (n < 40) { virtq_push(&s->v, qi, c, 0); return; }   /* not even a header: nothing to answer */
    q.len = vfs_g32(s->req); q.opcode = vfs_g32(s->req + 4);
    q.unique = vfs_g64(s->req + 8); q.nodeid = vfs_g64(s->req + 16);
    q.uid = vfs_g32(s->req + 24); q.gid = vfs_g32(s->req + 28);
    q.room = c->wr_len >= 16 ? c->wr_len - 16 : 0;
    if (q.room > VFS_REQ_MAX - 16) q.room = VFS_REQ_MAX - 16;
    if (q.len < 40 || q.len > n) r = -VFS_EINVAL;
    else {
        q.b = s->req + 40; q.blen = q.len - 40;
        r = s->hub ? vfs_hub_dispatch(s, &q) : vfs_dispatch(s, &q);
    }
    if (r == VFS_NOREPLY || c->wr_len < 16) { virtq_push(&s->v, qi, c, 0); return; }
    if (r < 0) q.rlen = 0;
    uint32_t len = 16 + q.rlen;
    vfs_p32(s->rep, len);
    vfs_p32(s->rep + 4, (uint32_t)(r < 0 ? r : 0));
    vfs_p64(s->rep + 8, q.unique);
    uint64_t w = vio_write(&s->v, c, 0, s->rep, len);
    s->work += w;
    virtq_push(&s->v, qi, c, (uint32_t)w);
}

/* Queue qi: what is waiting, at most VFS_KICK_BYTES of work (bytes copied
 * in and out, host I/O, VFS_REQ_COST per request) and one queue's worth
 * of requests per doorbell (AUD-04); the rest from vfs_poll(). */
static void vfs_run(VfsShare *s, int qi)
{
    s->more &= ~(1u << qi);
    s->work = 0;
    for (int k = 0;; k++) {
        if (k == VFS_QSIZE || s->work >= VFS_KICK_BYTES) {
            s->more |= 1u << qi;
            s->pauses++;
            kick();   /* CPU 0 to machine_poll() soon */
            return;
        }
        int r = virtq_pop(&s->v, qi, &s->chain);
        if (r <= 0) return;
        s->work += VFS_REQ_COST + s->chain.rd_len;   /* WRITE: the host I/O is its length */
        vfs_serve(s, qi);
    }
}
static void vfs_notify(VirtioDev *v, int qi)
{
    if (qi == 0 || qi == 1) vfs_run(v->ctx, qi);
}
/* From machine_poll(): the requests a long batch left. */
void vfs_poll(void)
{
    for (int i = 0; i < vfs_nshares; i++) {
        VfsShare *s = vfs_shares[i];
        if (!s || !s->more) continue;
        for (int qi = 0; qi < 2; qi++)
            if (s->more & (1u << qi)) vfs_run(s, qi);
    }
}
static void vfs_dev_reset(VirtioDev *v) { VfsShare *s = v->ctx; s->more = 0; vfs_forget_all(s); }

static void vfs_pci_add_n(int n)
{
    VfsShare *s = n < vfs_nshares ? vfs_shares[n] : NULL;
    if (s) virtio_pci_add(&s->v);
}
static void vfs_pci_add0(void) { vfs_pci_add_n(0); }
static void vfs_pci_add1(void) { vfs_pci_add_n(1); }
static void vfs_pci_add2(void) { vfs_pci_add_n(2); }
static void vfs_pci_add3(void) { vfs_pci_add_n(3); }
static void vfs_pci_add4(void) { vfs_pci_add_n(4); }
static void vfs_pci_add5(void) { vfs_pci_add_n(5); }
static void vfs_pci_add6(void) { vfs_pci_add_n(6); }
static void vfs_pci_add7(void) { vfs_pci_add_n(7); }

/* -share TAG=HOSTDIR[,ro][,reserve=MB][,uid=N][,gid=N][,hub|,later]: remembered here, opened by
 * virtiofs_register(). 1 = ok; else a message in err. */
int vfs_parse_opt(const char *arg, char *err, size_t errn)
{
    const char *eq = strchr(arg, '=');
    if (!eq || eq == arg || eq - arg > 36) { snprintf(err, errn, "-share TAG=HOSTDIR[,ro][,reserve=MB][,uid=N][,gid=N]: TAG is 1-36 characters"); return 0; }
    for (const char *p = arg; p < eq; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.')) {
            snprintf(err, errn, "-share: TAG may have letters, digits, '_', '-' and '.' only");
            return 0;
        }
    size_t tl = (size_t)(eq - arg);
    const char *path = eq + 1;
    size_t pl = strlen(path);
    int ro = 0, uid_set = 0, gid_set = 0, hub = 0;
    uint32_t uid = 0, gid = 0;
    uint64_t reserve = 0;
    /* options at the end, any order: ,ro ,reserve=MB ,uid=N ,gid=N (a folder's own
     * name may have commas: only a known option is taken off) */
    for (;;) {
        const char *c = NULL;
        for (size_t k = pl; k-- > 0; ) if (path[k] == ',') { c = path + k; break; }
        if (!c) break;
        size_t ol = pl - (size_t)(c - path) - 1;
        if (ol == 2 && !memcmp(c + 1, "ro", 2)) ro = 1;
        else if (ol == 3 && !memcmp(c + 1, "hub", 3)) hub = hub ? hub : 1;
        else if (ol == 5 && !memcmp(c + 1, "later", 5)) hub = 2;
        else if (ol > 8 && !memcmp(c + 1, "reserve=", 8)) {
            uint64_t mb = 0;
            for (size_t k = 9; k <= ol; k++) {
                if (c[k] < '0' || c[k] > '9' || mb > (1ull << 30)) { snprintf(err, errn, "-share: reserve=MB takes a number of MB"); return 0; }
                mb = mb * 10 + (uint64_t)(c[k] - '0');
            }
            if (mb > (1ull << 30)) { snprintf(err, errn, "-share: reserve=MB takes a number of MB"); return 0; }
            reserve = mb << 20;
        } else if (ol > 4 && (!memcmp(c + 1, "uid=", 4) || !memcmp(c + 1, "gid=", 4))) {
            /* the owner entries show on a host without Unix owners (Windows) */
            uint64_t id = 0;
            for (size_t k = 5; k <= ol; k++) {
                if (c[k] < '0' || c[k] > '9' || k > 14) { snprintf(err, errn, "-share: uid=N and gid=N take a number"); return 0; }
                id = id * 10 + (uint64_t)(c[k] - '0');
            }
            if (id > 0xFFFFFFFEull) { snprintf(err, errn, "-share: uid=N and gid=N take a number"); return 0; }
            if (c[1] == 'u') { uid_set = 1; uid = (uint32_t)id; } else { gid_set = 1; gid = (uint32_t)id; }
        } else break;
        pl = (size_t)(c - path);
    }
    if (!pl) { snprintf(err, errn, "-share: no host folder"); return 0; }
    int slot = -1;
    if (hub) {   /* a folder in the hub (,hub: from the start; ,later: when `share add NAME` shows it) */
        char nm[37];
        memcpy(nm, arg, tl); nm[tl] = 0;
        if (!vfs_hub_name_ok(nm)) { snprintf(err, errn, "-share: NAME may not be \".\" or \"..\""); return 0; }
        if (vfs_sub_named(nm, NULL)) { snprintf(err, errn, "-share: %s: name used twice in the hub (,hub/,later)", nm); return 0; }
        for (int k = 0; k < VFS_HUB_MAX && slot < 0; k++) if (!vfs_subs[k]) slot = k;
        if (slot < 0) { snprintf(err, errn, "at most %d folders in the hub (,hub/,later)", VFS_HUB_MAX); return 0; }
    } else {
        if (vfs_nshares >= VFS_MAX_SHARES) { snprintf(err, errn, "at most %d shares", VFS_MAX_SHARES); return 0; }
        for (int i = 0; i < vfs_nshares; i++)
            if (strlen(vfs_shares[i]->tag) == tl && !memcmp(vfs_shares[i]->tag, arg, tl)) { snprintf(err, errn, "-share: tag used twice"); return 0; }
    }
    VfsShare *s = calloc(1, sizeof *s);
    char *pc = malloc(pl + 1);
    if (!s || !pc) { free(s); free(pc); snprintf(err, errn, "out of memory"); return 0; }
    memcpy(pc, path, pl); pc[pl] = 0;
    memcpy(s->tag, arg, tl); s->tag[tl] = 0;
    s->path = pc; s->ro = ro; s->root = HFS_NONE; s->reserve = reserve;
    s->uid_set = uid_set; s->uid = uid; s->gid_set = gid_set; s->gid = gid;
    if (hub) {
        s->declared = 1; s->at_start = hub == 1;
        vfs_subs[slot] = s;
    } else vfs_shares[vfs_nshares++] = s;
    return 1;
}

/* ---- the hub's folders (dev_virtiofs.h) */
int vfs_hub_name_ok(const char *nm)
{
    size_t l = strlen(nm);
    if (!l || l > 36 || !strcmp(nm, ".") || !strcmp(nm, "..")) return 0;
    for (const char *p = nm; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.'))
            return 0;
    return 1;
}
static int vfs_hub_on;
int vfs_hub_opt(const char *tag, char *err, size_t errn)
{
    if (!vfs_hub_name_ok(tag)) {
        snprintf(err, errn, "-share-hub TAG: 1-36 letters, digits, '_', '-' and '.'");
        return 0;
    }
    snprintf(vfs_hub_tag, sizeof vfs_hub_tag, "%s", tag);
    vfs_hub_on = 1;
    return 1;
}
int vfs_hub_wanted(void)
{
    if (vfs_hub_on) return 1;
    for (int k = 0; k < VFS_HUB_MAX; k++) if (vfs_subs[k]) return 1;
    return 0;
}
static uint64_t vfs_now(void) { return (uint64_t)time(NULL); }
/* Open folder s's root and tables, put it in slot k, shown. 0 = done, else why in msg. */
static int vfs_sub_attach(VfsShare *s, int k, char *msg, size_t n)
{
    if (hfs_root_open(s->path, &s->root)) {
        s->root = HFS_NONE;
        snprintf(msg, n, "shared folder %s: cannot open the folder %s", s->tag, s->path);
        return 0;
    }
    s->nodes = calloc(VFS_MAX_NODES, sizeof *s->nodes);
    s->hash = calloc(VFS_HASH, sizeof *s->hash);
    s->free_nodes = calloc(VFS_MAX_NODES, sizeof *s->free_nodes);
    s->handles = calloc(VFS_MAX_HANDLES, sizeof *s->handles);
    if (!s->nodes || !s->hash || !s->free_nodes || !s->handles) {
        free(s->nodes); free(s->hash); free(s->free_nodes); free(s->handles);
        s->nodes = NULL; s->hash = NULL; s->free_nodes = NULL; s->handles = NULL;
        hfs_close(s->root); s->root = HFS_NONE;
        snprintf(msg, n, "shared folder %s: out of memory", s->tag);
        return 0;
    }
    s->idbits = (uint32_t)(k + 1) << 24 | (uint32_t)vfs_sub_epoch[k] << 16;
    s->req = vfs_hub->req; s->rep = vfs_hub->rep;
    vfs_forget_all(s);
    vfs_sub_init(vfs_hub, s);
    s->shown = 1;
    vfs_sub_roots++;
    vfs_hub_mtime = vfs_now();
    return 1;
}
/* Close everything folder s holds; the slot's next folder gets new ids. */
static void vfs_sub_detach(VfsShare *s, int k)
{
    vfs_forget_all(s);                      /* every handle closed, every name freed */
    if (s->root != HFS_NONE) hfs_close(s->root);
    s->root = HFS_NONE;
    free(s->nodes); free(s->hash); free(s->free_nodes); free(s->handles);
    s->nodes = NULL; s->hash = NULL; s->free_nodes = NULL; s->handles = NULL;
    s->ntop = s->nused = s->nfree = 0;
    s->shown = 0;
    vfs_sub_roots--;
    vfs_sub_epoch[k]++;
    vfs_hub_mtime = vfs_now();
}
int vfs_hub_add(const char *name, const char *path, int ro, char *msg, size_t n)
{
    if (!vfs_hub) { snprintf(msg, n, "this machine has no shared-folder hub: start it with -share-hub TAG (or a -share NAME=DIR,later)"); return 0; }
    int k = -1;
    VfsShare *s = vfs_sub_named(name, &k);
    if (!path) {   /* the control port: a folder named at the start, by its name */
        if (!s) { snprintf(msg, n, "no shared folder %s was named at the start (-share %s=DIR,later)", name, name); return 0; }
        if (s->shown) { snprintf(msg, n, "shared folder %s is already in the hub", s->tag); return 0; }
        if (!vfs_sub_attach(s, k, msg, n)) return 0;
        snprintf(msg, n, "shared folder %s added (%s%s)", s->tag, s->path, s->ro ? ", read-only" : "");
        return 1;
    }
    /* the window: a folder the user picked, under a new name */
    if (!vfs_hub_name_ok(name)) { snprintf(msg, n, "a shared folder's name is 1-36 letters, digits, '_', '-' and '.'"); return 0; }
    if (s) { snprintf(msg, n, "the name %s is taken in the hub", s->tag); return 0; }
    for (int j = 0; j < VFS_HUB_MAX && k < 0; j++) if (!vfs_subs[j]) k = j;
    if (k < 0) { snprintf(msg, n, "the hub has %d folders, all it holds; remove one first", VFS_HUB_MAX); return 0; }
    s = calloc(1, sizeof *s);
    char *pc = strdup(path);
    if (!s || !pc) { free(s); free(pc); snprintf(msg, n, "out of memory"); return 0; }
    snprintf(s->tag, sizeof s->tag, "%s", name);
    s->path = pc; s->ro = ro != 0; s->root = HFS_NONE;
    if (!vfs_sub_attach(s, k, msg, n)) { free(pc); free(s); return 0; }
    vfs_subs[k] = s;
    snprintf(msg, n, "shared folder %s added (%s%s)", s->tag, s->path, s->ro ? ", read-only" : "");
    return 1;
}
int vfs_hub_remove(const char *name, int force, char *msg, size_t n)
{
    int k = -1;
    VfsShare *s = vfs_hub ? vfs_sub_named(name, &k) : NULL;
    if (!s || !s->shown) { snprintf(msg, n, "no shared folder %s in the hub", name); return 0; }
    unsigned open = 0;
    for (uint32_t i = 1; i < VFS_MAX_HANDLES; i++) open += s->handles[i].used;
    if (open && !force) {
        snprintf(msg, n, "the guest has %u file%s or folder%s open in shared folder %s: close %s first (or remove it anyway: "
                 "the guest then gets errors on them)", open, open == 1 ? "" : "s", open == 1 ? "" : "s", s->tag,
                 open == 1 ? "it" : "them");
        return 0;
    }
    char tag[37];
    snprintf(tag, sizeof tag, "%s", s->tag);
    vfs_sub_detach(s, k);
    if (!s->declared) { free((char *)s->path); free(s); vfs_subs[k] = NULL; }
    snprintf(msg, n, "shared folder %s removed%s", tag, open ? " (the files the guest had open there are closed)" : "");
    return 1;
}
int vfs_hub_changed(void)
{
    for (int k = 0; k < VFS_HUB_MAX; k++) {
        const VfsShare *s = vfs_subs[k];
        if (s && (s->declared ? s->shown != s->at_start : 1)) return 1;
    }
    return 0;
}

/* Open each share's folder and put its device in the machine. */
void virtiofs_register(void)
{
    static void (*const adders[VFS_MAX_SHARES])(void) = { vfs_pci_add0, vfs_pci_add1, vfs_pci_add2, vfs_pci_add3,
                                                          vfs_pci_add4, vfs_pci_add5, vfs_pci_add6, vfs_pci_add7 };
    if (vfs_hub_wanted()) {   /* the hub: one more device, its root vslop's own (after the -share devices) */
        if (vfs_nshares >= VFS_MAX_SHARES) die("-share: at most %d shares, the hub (,hub/,later, -share-hub) one of them", VFS_MAX_SHARES);
        if (!vfs_hub_tag[0]) strcpy(vfs_hub_tag, "vslop");
        for (int i = 0; i < vfs_nshares; i++)
            if (!strcmp(vfs_shares[i]->tag, vfs_hub_tag)) die("-share-hub: tag %s is a -share's too; give the hub another (-share-hub TAG)", vfs_hub_tag);
        VfsShare *h = calloc(1, sizeof *h);
        if (!h) die("-share: out of memory");
        snprintf(h->tag, sizeof h->tag, "%s", vfs_hub_tag);
        h->hub = 1; h->root = HFS_NONE;
        vfs_hub = h;
        vfs_shares[vfs_nshares++] = h;
        vfs_hub_mtime = vfs_now();
    }
    if (vfs_nshares) fd_budget_add(vfs_fds_open);
    for (int n = 0; n < vfs_nshares; n++) {
        VfsShare *s = vfs_shares[n];
        if (!s->hub && hfs_root_open(s->path, &s->root)) die("-share %s: cannot open the folder %s", s->tag, s->path);
        s->nodes = calloc(VFS_MAX_NODES, sizeof *s->nodes);
        s->hash = calloc(VFS_HASH, sizeof *s->hash);
        s->free_nodes = calloc(VFS_MAX_NODES, sizeof *s->free_nodes);
        s->handles = calloc(VFS_MAX_HANDLES, sizeof *s->handles);
        s->req = malloc(VFS_REQ_MAX);
        s->rep = malloc(VFS_REQ_MAX);
        if (!s->nodes || !s->hash || !s->free_nodes || !s->handles || !s->req || !s->rep) die("-share: out of memory");
        vfs_forget_all(s);
        VirtioDev *v = &s->v;
        v->slot = (uint8_t)(VFS_SLOT0 + n);
        v->virtio_id = 26;
        v->class_rev = 0x01800000u;              /* mass storage, other */
        v->nq = 2;
        v->qmax[0] = 128; v->qmax[1] = VFS_QSIZE;
        memcpy(v->devcfg, s->tag, strlen(s->tag)); /* tag[36], not NUL-terminated when 36 long */
        vfs_p32(v->devcfg + 36, 1);               /* num_request_queues */
        v->devcfg_len = 40;
        v->queue_notify = vfs_notify;
        v->dev_reset = vfs_dev_reset;
        v->ctx = s;
        virtio_register(v);
        pci_add_device(adders[n]);
    }
    char msg[600];
    for (int k = 0; k < VFS_HUB_MAX; k++)   /* the hub's folders from the start (,hub) */
        if (vfs_subs[k] && vfs_subs[k]->at_start && !vfs_sub_attach(vfs_subs[k], k, msg, sizeof msg)) die("-share: %s", msg);
}

/* ---------------------------------------------------------- snapshot
 * This device's section of a machine snapshot (src/core/vslop_snap.c,
 * docs/ROADMAP.md Stage V); src/core/snap_fmt.h has the format. */
/* ----------------------------------------------------------- virtio-fs
 * A share no guest driver uses: the transport is all there is - the
 * section is the share count alone (as before 0.4.3, so older vslop loads
 * it), and loading resets such a share's device.
 *
 * A share in use (0.4.3, owner bug #2): the count has VFS_SNAP_STATE set,
 * then per share its transport, FUSE_INIT's results, the node table (each
 * slot's generation; the names, parents and lookup counts of those in use)
 * and the open handles (their node, how they were opened, a listing's
 * position). The files themselves are the host's: a snapshot does not hold
 * them. Loading reopens every handle by its path - without O_TRUNC or
 * O_CREAT - and walks a listing back to its position; a file gone from the
 * host by then answers EBADF. An older vslop refuses such a snapshot (the
 * count does not match), rather than resetting a driver the restored guest
 * still uses. A file the guest holds open after it was deleted cannot be
 * reopened: vfs_snap_ok() refuses the snapshot while one exists. */
#define VFS_SNAP_STATE 0x80000000u
/* The hub (0.7): its share's `on` byte is 2, and after its own tables come
 * the folders shown - count, then each one's slot, epoch, name and tables
 * (as a share's, without the transport). A snapshot holds the hub as the
 * machine started: vfs_snap_ok() refuses one while folders were added or
 * removed since (docs/SHARES_RUNTIME.md). */
static int vfs_handles_ok(const VfsShare *s, char *why, size_t whyn)
{
    if (!s->handles) return 1;
    for (uint32_t k = 1; k < VFS_MAX_HANDLES; k++) {
        const VfsHandle *h = &s->handles[k];
        if (!h->used) continue;
        uint32_t n = h->node;
        if (!n || n >= s->ntop || !s->nodes[n].used || s->nodes[n].gen != h->ngen || s->nodes[n].gone) {
            snprintf(why, whyn, "shared folder %s: the guest holds open a file that was deleted or renamed over "
                     "(a snapshot cannot reopen it); close it in the guest and pause again", s->tag);
            return 0;
        }
    }
    return 1;
}
/* 1 = every share's state can be saved; else why says which file. */
int vfs_snap_ok(char *why, size_t whyn)
{
    if (vfs_hub && vfs_hub_changed()) {
        snprintf(why, whyn, "shared folders were added to or removed from the hub since the machine started, and a "
                 "snapshot holds them as they were then: put them back as they were (Devices > Shared folders, "
                 "`share add/remove NAME`), or restart the machine");
        return 0;
    }
    for (int i = 0; i < vfs_nshares; i++) {
        VfsShare *s = vfs_shares[i];
        if (!s || !s->v.status) continue;
        if (!vfs_handles_ok(s, why, whyn)) return 0;
        if (s->hub)
            for (int k = 0; k < VFS_HUB_MAX; k++)
                if (vfs_subs[k] && vfs_subs[k]->shown && !vfs_handles_ok(vfs_subs[k], why, whyn)) return 0;
    }
    return 1;
}
static int vfs_any_active(void)
{
    for (int i = 0; i < vfs_nshares; i++) if (vfs_shares[i] && vfs_shares[i]->v.status) return 1;
    return 0;
}
/* A share's FUSE state: what FUSE_INIT gave, the nodes, the open handles. */
static void vfs_save_tables(SnapBuf *b, const VfsShare *s)
{
    snap_pu8(b, (uint8_t)s->inited); snap_pu32(b, s->minor); snap_pu32(b, s->uid); snap_pu32(b, s->gid);
    snap_pu32(b, s->ntop);
    for (uint32_t n = 0; n < s->ntop; n++) snap_pu32(b, s->nodes[n].gen);
    snap_pu32(b, s->nused);
    for (uint32_t n = 2; n < s->ntop; n++) {   /* the root (1) is implied */
        const VfsNode *nd = &s->nodes[n];
        if (!nd->used) continue;
        size_t len = nd->name ? strlen(nd->name) : 0;
        snap_pu32(b, n); snap_pu32(b, nd->parent); snap_pu8(b, nd->gone); snap_pu64(b, nd->nlookup);
        snap_pu16(b, (uint16_t)len); snap_put(b, nd->name, len);
    }
    snap_pu64(b, s->nodes[VFS_ROOT].nlookup);
    uint32_t nh = 0;
    for (uint32_t k = 0; k < VFS_MAX_HANDLES; k++) snap_pu32(b, s->handles[k].gen);
    for (uint32_t k = 1; k < VFS_MAX_HANDLES; k++) nh += s->handles[k].used;
    snap_pu32(b, nh);
    for (uint32_t k = 1; k < VFS_MAX_HANDLES; k++) {
        const VfsHandle *h = &s->handles[k];
        if (!h->used) continue;
        snap_pu32(b, k); snap_pu8(b, h->isdir); snap_pu8(b, (uint8_t)h->hf); snap_pu32(b, h->node);
        snap_pu64(b, h->isdir ? h->pos : 0);
    }
}
void snap_save_vfs(SnapBuf *out)
{
    SnapBuf b = { 0 };
    LOCK();
    if (!vfs_any_active()) {
        snap_pu32(&b, (uint32_t)vfs_nshares);
        UNLOCK();
        snap_section(out, SNAP_T_VFS, &b);
        return;
    }
    snap_pu32(&b, (uint32_t)vfs_nshares | VFS_SNAP_STATE);
    for (int i = 0; i < vfs_nshares; i++) {
        VfsShare *s = vfs_shares[i];
        uint8_t on = s && s->v.status && s->nodes && s->handles;
        if (on && s->hub) on = 2;
        snap_pu8(&b, on);
        if (!on) continue;
        snap_put_vio(&b, &s->v);
        vfs_save_tables(&b, s);
        if (on != 2) continue;
        uint8_t ns = 0;
        for (int k = 0; k < VFS_HUB_MAX; k++) ns += vfs_subs[k] && vfs_subs[k]->shown;
        snap_pu8(&b, ns);
        for (int k = 0; k < VFS_HUB_MAX; k++) {
            VfsShare *f = vfs_subs[k];
            if (!f || !f->shown) continue;
            size_t tl = strlen(f->tag);
            snap_pu8(&b, (uint8_t)k); snap_pu8(&b, vfs_sub_epoch[k]); snap_pu8(&b, (uint8_t)tl); snap_put(&b, f->tag, tl);
            vfs_save_tables(&b, f);
        }
    }
    UNLOCK();
    snap_section(out, SNAP_T_VFS, &b);
}

/* One share's saved state, read and checked (apply 0) or put in place;
 * vio 0: a hub folder's (no transport of its own). */
static int vfs_load_share(SnapRd *r, VfsShare *s, int apply, int vio)
{
    VirtioDev *t = (VirtioDev *)malloc(sizeof *t);
    VfsNode *nodes = (VfsNode *)calloc(VFS_MAX_NODES, sizeof *nodes);
    VfsHandle *hs = (VfsHandle *)calloc(VFS_MAX_HANDLES, sizeof *hs);
    int ok = t && nodes && hs;
    if (!ok) { ok = snap_fail("out of memory"); goto out; }
    uint8_t inited = 0;
    uint32_t minor = 0, uid = 0, gid = 0, ntop = 0, nused = 0, nh = 0;
    uint64_t rootlook = 0;
    ok = (!vio || snap_get_vio(r, t, &s->v)) && snap_gu8(r, &inited) && inited <= 1 && snap_gu32(r, &minor) &&
         snap_gu32(r, &uid) && snap_gu32(r, &gid) && snap_gu32(r, &ntop) && ntop >= 2 && ntop <= VFS_MAX_NODES;
    for (uint32_t n = 0; ok && n < ntop; n++) ok = snap_gu32(r, &nodes[n].gen);
    ok = ok && snap_gu32(r, &nused) && nused >= 1 && nused <= ntop - 1;
    for (uint32_t c = 0; ok && c + 1 < nused; c++) {   /* the root is one of nused */
        uint32_t n, parent; uint8_t gone; uint64_t look; uint16_t len;
        ok = snap_gu32(r, &n) && n >= 2 && n < ntop && !nodes[n].used && snap_gu32(r, &parent) && parent >= 1 &&
             parent < ntop && parent != n && snap_gu8(r, &gone) && gone <= 1 && snap_gu64(r, &look) &&
             snap_gu16(r, &len) && len >= 1 && len <= 255 && len <= r->n - r->i && vfs_name_ok((const char *)r->p + r->i, len);
        if (!ok) break;
        char *nm = (char *)malloc((size_t)len + 1);
        if (!nm) { ok = snap_fail("out of memory"); break; }
        memcpy(nm, r->p + r->i, len); nm[len] = 0;
        r->i += len;
        VfsNode *nd = &nodes[n];
        nd->used = 1; nd->gone = gone; nd->parent = parent; nd->nlookup = look; nd->name = nm;
    }
    ok = ok && snap_gu64(r, &rootlook);
    if (ok) {   /* the root, then every parent a live node, chains reaching the root within VFS_MAX_DEPTH */
        nodes[VFS_ROOT].used = 1; nodes[VFS_ROOT].parent = VFS_ROOT; nodes[VFS_ROOT].nlookup = rootlook ? rootlook : 1;
        ok = nodes[VFS_ROOT].gen == 0;
        for (uint32_t n = 2; ok && n < ntop; n++) {
            if (!nodes[n].used) continue;
            uint32_t p = n;
            int d = 0;
            while (ok && p != VFS_ROOT) {
                p = nodes[p].parent;
                ok = nodes[p].used && ++d <= VFS_MAX_DEPTH;
            }
            if (ok) nodes[nodes[n].parent].children++;
        }
    }
    for (uint32_t k = 0; ok && k < VFS_MAX_HANDLES; k++) ok = snap_gu32(r, &hs[k].gen);
    ok = ok && snap_gu32(r, &nh) && nh < VFS_MAX_HANDLES;
    for (uint32_t c = 0; ok && c < nh; c++) {
        uint32_t k, node; uint8_t isdir, hf; uint64_t pos;
        ok = snap_gu32(r, &k) && k >= 1 && k < VFS_MAX_HANDLES && !hs[k].used && snap_gu8(r, &isdir) && isdir <= 1 &&
             snap_gu8(r, &hf) && hf && !(hf & ~(HFS_O_READ | HFS_O_WRITE)) && !(isdir && hf != HFS_O_READ) &&
             snap_gu32(r, &node) && node >= 1 && node < ntop && nodes[node].used && !nodes[node].gone &&
             (isdir || node != VFS_ROOT) && snap_gu64(r, &pos) && (isdir || !pos) &&
             !((hf & HFS_O_WRITE) && s->ro);
        if (!ok) break;
        VfsHandle *h = &hs[k];
        h->used = 1; h->isdir = isdir; h->hf = hf; h->wr = (hf & HFS_O_WRITE) != 0; h->node = node;
        h->ngen = nodes[node].gen; h->pos = pos; h->h = HFS_NONE;
    }
    if (!ok || !apply) goto out;
    /* in place: everything this run held goes, the saved tables come in */
    vfs_forget_all(s);
    for (uint32_t n = 0; n < ntop; n++) {
        free(s->nodes[n].name);
        s->nodes[n] = nodes[n];
        nodes[n].name = NULL;                       /* now the share's */
    }
    memset(s->hash, 0, VFS_HASH * sizeof *s->hash);
    s->ntop = ntop; s->nfree = 0; s->nused = nused;
    for (uint32_t n = 2; n < ntop; n++) {
        if (!s->nodes[n].used) s->free_nodes[s->nfree++] = n;
        else if (!s->nodes[n].gone) vfs_rehash(s, n);
    }
    unsigned lost = 0;
    for (uint32_t k = 0; k < VFS_MAX_HANDLES; k++) {
        VfsHandle *h = &s->handles[k];
        *h = hs[k];
        if (!h->used) continue;
        vfs_fds++;
        if (s->hub) { h->l = NULL; h->h = HFS_NONE; continue; }   /* the hub root's listings: vslop's own */
        int rc;
        if (h->isdir) {
            HfsH d;
            rc = vfs_walk(s, h->node, &d);
            if (!rc) { rc = hfs_list_open(d, &h->l); vfs_unwalk(s, d); }
            if (!rc) {   /* back to where the guest's listing was (no budget: this is the load, not a request) */
                uint64_t want = h->pos;
                h->pos = 0; h->stash = 0;
                while (h->pos < want && vfs_dir_peek(h) == 1) { h->stash = 0; h->pos++; }
            } else h->l = NULL;
        } else {
            HfsH d; const char *nm;
            rc = vfs_entry(s, h->node, &d, &nm);
            if (!rc) { rc = hfs_open(d, nm, h->hf, 0, &h->h); vfs_unwalk(s, d); }
            if (rc) h->h = HFS_NONE;
        }
        lost += rc != 0;
    }
    if (lost)
        fprintf(stderr, "virtio-fs: shared folder %s: %u file%s the guest had open could not be opened again "
                "(gone from the host?); the guest gets EBADF on them\n", s->tag, lost, lost == 1 ? "" : "s");
    if (vio) snap_vio_apply(&s->v, t);
    s->inited = inited; s->minor = minor;
    if (!s->uid_set) s->uid = uid;
    if (!s->gid_set) s->gid = gid;
    if (vio) s->more = 3;                           /* requests the saved machine may have left queued */
out:
    if (nodes) for (uint32_t n = 0; n < VFS_MAX_NODES; n++) free(nodes[n].name);
    free(nodes); free(hs); free(t);
    return ok;
}
/* The hub's folders after its own state: the same ones, in the same slots. */
static int vfs_load_hub(SnapRd *r, int apply)
{
    uint8_t ns = 0, shown = 0;
    for (int k = 0; k < VFS_HUB_MAX; k++) shown += vfs_subs[k] && vfs_subs[k]->shown;
    if (!snap_gu8(r, &ns)) return 0;
    if (ns != shown) return snap_fail("the snapshot's shared-folder hub had %u folder%s, this machine's has %u", ns, ns == 1 ? "" : "s", shown);
    for (uint8_t c = 0; c < ns; c++) {
        uint8_t k, ep, tl;
        if (!snap_gu8(r, &k) || !snap_gu8(r, &ep) || !snap_gu8(r, &tl) || k >= VFS_HUB_MAX || !tl || tl > 36 || tl > r->n - r->i) return 0;
        VfsShare *f = vfs_subs[k];
        if (!f || !f->shown || strlen(f->tag) != tl || memcmp(f->tag, r->p + r->i, tl))
            return snap_fail("the snapshot's shared-folder hub had a folder %.*s that this machine's does not", (int)tl, (const char *)r->p + r->i);
        r->i += tl;
        if (!vfs_load_share(r, f, apply, 0)) return 0;
        if (apply) {
            vfs_sub_epoch[k] = ep;
            f->idbits = (uint32_t)(k + 1) << 24 | (uint32_t)ep << 16;
        }
    }
    return 1;
}
int snap_load_vfs(SnapRd *r, int apply)
{
    uint32_t n;
    if (!snap_gu32(r, &n)) return 0;
    uint32_t cnt = n & ~VFS_SNAP_STATE;
    if (cnt != (uint32_t)vfs_nshares) return snap_fail("the snapshot was taken with %u shared folder%s (-share), this machine has %d",
                                                       cnt, cnt == 1 ? "" : "s", vfs_nshares);
    int ok = 1;
    if (apply) LOCK();
    for (int i = 0; ok && i < vfs_nshares; i++) {
        VfsShare *s = vfs_shares[i];
        uint8_t on = 0;
        if (n & VFS_SNAP_STATE)
            ok = snap_gu8(r, &on) && on <= 2 && (!on || (s && s->nodes && s->handles && (on == 2) == (s->hub != 0)));
        if (!ok) { if (on == 2 || (s && s->hub && on)) snap_fail("the snapshot's shared-folder hub does not match this machine's (-share-hub, ,hub/,later)"); break; }
        if (on) ok = vfs_load_share(r, s, apply, 1);
        if (ok && on == 2) ok = vfs_load_hub(r, apply);
        else if (apply && s && s->v.status) vio_reset(&s->v);   /* not in use in the snapshot: as a device reset */
    }
    if (apply) UNLOCK();
    return ok;
}
