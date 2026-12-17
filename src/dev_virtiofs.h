/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dev_virtiofs.h - shared folders: virtio-fs (virtio device 26, PCI
 * 1AF4:105A) with a FUSE server inside vslop. Option -share TAG=HOSTDIR[,ro],
 * one PCI device per share (slots 08h-0Fh, up to 8 shares).
 *
 * Guests use their stock drivers: Linux's virtiofs (`mount -t virtiofs TAG
 * /mnt`), Windows virtio-win's viofs driver with its VirtioFsSvc service
 * over WinFsp. Written from the virtio 1.2 specification (5.11, file system
 * device) and the FUSE protocol as Linux's <linux/fuse.h> documents it
 * (structure layouts are facts of the protocol; no code copied).
 *
 * Queues: 0 = high priority (FORGET, INTERRUPT), 1 = requests. Device
 * configuration: tag[36], num_request_queues = 1. Requests are served at
 * once, on the vCPU thread that rang the doorbell, under the device lock.
 *
 * FUSE operations: INIT, DESTROY, LOOKUP, FORGET, BATCH_FORGET, GETATTR,
 * SETATTR (size, mode, atime, mtime; uid/gid -> EPERM), OPEN, CREATE, MKNOD
 * (regular files only), MKDIR, READ, WRITE, FLUSH, FSYNC, FSYNCDIR,
 * RELEASE, OPENDIR, READDIR, READDIRPLUS, RELEASEDIR, UNLINK, RMDIR, RENAME,
 * RENAME2 (NOREPLACE), STATFS, FALLOCATE (KEEP_SIZE as a no-op, plain mode
 * grows the file), SYNCFS. SYMLINK, LINK -> EPERM; READLINK -> EINVAL; every
 * other opcode -> ENOSYS. Protocol 7.31 (7.12 or newer accepted).
 *
 * Security (this device hands the guest a host folder; see SECURITY.md,
 * "Shared folders"):
 *  - The guest never sends a path. It sends a node id and one name per
 *    request. Node ids and file handles are indexes into vslop's own bounded
 *    tables (VFS_MAX_NODES, VFS_MAX_HANDLES) with a generation number,
 *    checked on every request; FORGET counts are clamped.
 *  - Names: 1-255 bytes of valid UTF-8, no '/', '\\' or NUL, not "." or
 *    ".."; the host layer adds its own rules (Windows: no ':', reserved
 *    device names, trailing dots or spaces, characters Windows forbids).
 *  - Every host access starts from the share's root directory handle and
 *    opens one validated name at a time relative to the previous directory,
 *    refusing symbolic links and reparse points at every step (POSIX:
 *    openat with O_NOFOLLOW; Windows: NtCreateFile relative to the parent
 *    handle with FILE_OPEN_REPARSE_POINT, then a reparse check on the
 *    handle). Nothing a guest does creates a link (SYMLINK, LINK refused).
 *    Links and other special files made on the host show as files of mode
 *    0 that cannot be opened (they can be deleted or renamed: that affects
 *    the link, never its target).
 *  - A request is copied out of guest memory once (at most VFS_REQ_MAX
 *    bytes), then parsed from that copy; every length is checked against
 *    what was copied; replies are bounded by the guest's writable buffers.
 *  - Read-only shares refuse every change with EROFS and open host files
 *    read-only.
 *  - Errors are Linux errno numbers; no host path or host error text is
 *    ever sent to the guest.
 */

/* ---------------------------------------------------- host_fs contract
 * Implemented by src/host_fs_posix.h (Linux) and src/host_fs_win.h
 * (Windows), included by the platform file. Handles are POSIX file
 * descriptors or Windows HANDLEs; -1 means none. Every function returns 0
 * or a negative Linux errno (VFS_E*). `name` is always one component that
 * vfs_name_ok() accepted. */
typedef intptr_t HfsH;
#define HFS_NONE ((HfsH)-1)
typedef struct {
    uint64_t ino, size, blocks;
    int64_t atime, mtime, ctime;
    uint32_t atime_ns, mtime_ns, ctime_ns;
    uint32_t mode;           /* Linux S_IFDIR / S_IFREG | permission bits */
    uint32_t nlink, uid, gid;
} HfsAttr;
typedef struct {
    int size_set, mode_set, atime_set, mtime_set, atime_now, mtime_now;
    uint64_t size;
    uint32_t mode;
    int64_t atime, mtime;
    uint32_t atime_ns, mtime_ns;
} HfsSet;
typedef struct { uint64_t blocks, bfree, bavail, files, ffree; uint32_t bsize; } HfsStatfs;
typedef struct HfsList HfsList;
#define HFS_O_READ   1
#define HFS_O_WRITE  2
#define HFS_O_CREATE 4
#define HFS_O_EXCL   8
#define HFS_O_TRUNC  16
#define HFS_RENAME_NOREPLACE 1
/* Linux errno values: what the guest understands, whatever the host */
enum { VFS_EPERM = 1, VFS_ENOENT = 2, VFS_EIO = 5, VFS_EBADF = 9, VFS_ENOMEM = 12, VFS_EACCES = 13,
       VFS_EBUSY = 16, VFS_EEXIST = 17, VFS_EXDEV = 18, VFS_ENOTDIR = 20, VFS_EISDIR = 21, VFS_EINVAL = 22,
       VFS_ENFILE = 23, VFS_EMFILE = 24, VFS_EFBIG = 27, VFS_ENOSPC = 28, VFS_EROFS = 30, VFS_ERANGE = 34,
       VFS_ENAMETOOLONG = 36, VFS_ENOSYS = 38, VFS_ENOTEMPTY = 39, VFS_ELOOP = 40, VFS_EPROTO = 71,
       VFS_EOVERFLOW = 75, VFS_EOPNOTSUPP = 95, VFS_ESTALE = 116 };
#define VFS_S_IFDIR 0040000u
#define VFS_S_IFREG 0100000u

static int  hfs_root_open(const char *path, HfsH *root);            /* the share's top folder */
static int  hfs_dir_open(HfsH dir, const char *name, HfsH *out);    /* a real subdirectory (no link) */
static void hfs_close(HfsH h);
static int  hfs_stat(HfsH dir, const char *name, HfsAttr *a);       /* the entry itself; links: mode 0 file */
static int  hfs_fstat(HfsH h, HfsAttr *a);
/* a regular file; HFS_O_CREATE makes one with `mode` (0777 bits) */
static int  hfs_open(HfsH dir, const char *name, int flags, uint32_t mode, HfsH *out);
static int  hfs_pread(HfsH f, uint64_t off, void *buf, uint32_t n, uint32_t *got);
static int  hfs_pwrite(HfsH f, uint64_t off, const void *buf, uint32_t n, uint32_t *put);
static int  hfs_fsync(HfsH f);
static int  hfs_mkdir(HfsH dir, const char *name, uint32_t mode);
static int  hfs_unlink(HfsH dir, const char *name, int isdir);
static int  hfs_rename(HfsH d1, const char *n1, HfsH d2, const char *n2, int flags);
/* change the entry `name` in dir, or the open file f if f != HFS_NONE */
static int  hfs_setattr(HfsH dir, const char *name, HfsH f, const HfsSet *s);
static int  hfs_statfs(HfsH root, HfsStatfs *s);
/* listing a directory (its own handle; dir stays the caller's) */
static int  hfs_list_open(HfsH dir, HfsList **l);
/* next entry: 1 and name/type (VFS_S_IFDIR or VFS_S_IFREG)/ino, 0 at the
 * end, <0 error. "." and "..", and names vfs_name_ok() refuses, are skipped. */
static int  hfs_list_next(HfsList *l, char name[256], uint32_t *type, uint64_t *ino);
static void hfs_list_rewind(HfsList *l);
static void hfs_list_close(HfsList *l);
static int  hfs_name_ok_host(const char *name, size_t len);         /* the host's own name rules */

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
static int vfs_name_ok(const char *name, size_t len)
{
    if (len == 0 || len > 255) return 0;
    if ((len == 1 && name[0] == '.') || (len == 2 && name[0] == '.' && name[1] == '.')) return 0;
    for (size_t i = 0; i < len; i++)
        if (name[i] == '/' || name[i] == '\\' || name[i] == 0) return 0;
    if (!vfs_utf8_ok((const uint8_t *)name, len)) return 0;
    return hfs_name_ok_host(name, len);
}

/* ------------------------------------------------------------ state */
#define VFS_MAX_SHARES  8
#define VFS_SLOT0       8           /* PCI device numbers 08h-0Fh */
#ifndef VFS_MAX_NODES               /* (the tests make these small) */
#define VFS_MAX_NODES   65536u      /* names the guest holds (its inode cache) */
#endif
#ifndef VFS_MAX_HANDLES
#define VFS_MAX_HANDLES 4096u       /* open files and directories */
#endif
#define VFS_HASH        65536u
#define VFS_MAX_DEPTH   128         /* directory levels below the share root */
#define VFS_MAX_IO      (1u << 20)  /* largest READ / WRITE / READDIR */
#define VFS_REQ_MAX     (VFS_MAX_IO + 4096u)
#define VFS_ROOT        1u          /* FUSE_ROOT_ID: node index 1, generation 0 */
#define VFS_QSIZE       1024        /* request queue: room for 1 MB requests without indirect descriptors */

typedef struct {
    uint32_t gen;
    uint8_t used, gone;          /* gone: unlinked or replaced; only open handles still work */
    uint32_t parent;             /* node index; the root is its own parent */
    uint32_t children;           /* nodes whose parent this is: keeps it alive */
    uint32_t hnext;              /* hash chain */
    uint64_t nlookup;
    char *name;                  /* validated component; NULL for the root */
} VfsNode;
typedef struct {
    uint32_t gen;
    uint8_t used, isdir, wr;
    HfsH h;                      /* open file */
    HfsList *l;                  /* open directory listing */
    uint64_t pos;                /* listing: index of the next entry it will give */
    int stash;                   /* listing: an entry read but not sent yet */
    char sname[256];
    uint32_t stype;
    uint64_t sino;
} VfsHandle;

typedef struct {
    char tag[37];
    const char *path;
    int ro;
    HfsH root;
    VirtioDev v;
    int inited;                  /* FUSE_INIT done */
    uint32_t minor;
    VfsNode *nodes;              /* [VFS_MAX_NODES], index 0 unused */
    uint32_t *hash;              /* [VFS_HASH] -> node index, 0 = empty */
    uint32_t *free_nodes, nfree, ntop;   /* free list; ntop = first never-used index */
    uint32_t nused;
    VfsHandle *handles;          /* [VFS_MAX_HANDLES] */
    uint8_t *req;                /* request, copied out of guest memory once */
    uint8_t *rep;                /* reply being built */
    VioChain chain;
    uint64_t nreq;
} VfsShare;

static VfsShare *vfs_shares[VFS_MAX_SHARES];
static int vfs_nshares;

/* little-endian fields of the copied request / the reply */
static uint32_t vfs_g32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t vfs_g64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static void vfs_p16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void vfs_p32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void vfs_p64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* ------------------------------------------------------------ nodes */
static uint32_t vfs_hash(uint32_t parent, const char *name, size_t len)
{
    uint32_t h = 2166136261u ^ parent;
    for (size_t i = 0; i < len; i++) { h ^= (uint8_t)name[i]; h *= 16777619u; }
    return h & (VFS_HASH - 1);
}
static uint64_t vfs_nodeid(const VfsShare *s, uint32_t i) { return (uint64_t)s->nodes[i].gen << 32 | i; }
/* A node id from the guest -> index, or 0 if it names no live node. */
static uint32_t vfs_node(const VfsShare *s, uint64_t id)
{
    uint32_t i = (uint32_t)id, gen = (uint32_t)(id >> 32);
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
        if (n->parent == parent && strlen(n->name) == len && !memcmp(n->name, name, len)) return i;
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
static uint32_t vfs_handle_new(VfsShare *s)
{
    for (uint32_t i = 1; i < VFS_MAX_HANDLES; i++)
        if (!s->handles[i].used) {
            VfsHandle *h = &s->handles[i];
            uint32_t gen = h->gen;
            memset(h, 0, sizeof *h);
            h->gen = gen; h->used = 1; h->h = HFS_NONE;
            return i;
        }
    return 0;
}
static uint64_t vfs_fh(const VfsShare *s, uint32_t i) { return (uint64_t)s->handles[i].gen << 32 | i; }
static VfsHandle *vfs_handle(VfsShare *s, uint64_t fh, int isdir)
{
    uint32_t i = (uint32_t)fh;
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
}

/* ------------------------------------------------------------ replies */
static void vfs_attr(uint8_t *p, const HfsAttr *a)
{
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
    vfs_attr(p + 40, a);
}
static void vfs_attr_out(uint8_t *p, const HfsAttr *a)
{
    memset(p, 0, 16);
    vfs_p64(p, 1);
    vfs_attr(p + 16, a);
}

/* ------------------------------------------------------------ requests */
#define VFS_NOREPLY 1   /* returned by an op: no reply at all */
typedef struct {
    uint32_t len, opcode;
    uint64_t unique, nodeid;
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
    vfs_attr_out(o, &a);
    return 0;
}

static int vfs_op_setattr(VfsShare *s, VfsReq *q)
{
    NEED(88);
    uint32_t i = vfs_node(s, q->nodeid);
    if (!i) return -VFS_ENOENT;
    if (s->ro) return -VFS_EROFS;
    uint32_t valid = vfs_g32(q->b);
    if (valid & (2 | 4)) return -VFS_EPERM;          /* FATTR_UID, FATTR_GID: vslop cannot give files away */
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
    vfs_attr_out(o, &a);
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
    if ((r = vfs_entry(s, i, &d, &nm))) { s->handles[k].used = 0; return r; }
    r = hfs_open(d, nm, hf, 0, &f);
    vfs_unwalk(s, d);
    if (r) { s->handles[k].used = 0; return r; }
    uint8_t *o = vfs_payload(s, q, 16);
    if (!o) { hfs_close(f); s->handles[k].used = 0; return -VFS_EINVAL; }
    s->handles[k].h = f; s->handles[k].wr = (hf & HFS_O_WRITE) != 0;
    memset(o, 0, 16);
    vfs_p64(o, vfs_fh(s, k));
    return 0;
}

/* CREATE and MKNOD: a new regular file in directory node p. */
static int vfs_create(VfsShare *s, VfsReq *q, uint32_t p, const char *nm, size_t len, int hf, uint32_t mode, int keep_open)
{
    if (s->ro) return -VFS_EROFS;
    if (s->nused >= VFS_MAX_NODES - 1) return -VFS_ENFILE;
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
    if (r) { if (k) s->handles[k].used = 0; return r; }
    uint32_t i = vfs_node_get(s, p, nm, len);
    uint8_t *o = i ? vfs_payload(s, q, keep_open ? 144 : 128) : NULL;
    if (!o) {   /* the file exists now; the guest will look it up again */
        hfs_close(f);
        if (k) s->handles[k].used = 0;
        if (i) { s->nodes[i].nlookup--; vfs_node_put(s, i); }
        return i ? -VFS_EINVAL : -VFS_ENFILE;
    }
    vfs_entry_out(s, o, i, &a);
    if (keep_open) {
        s->handles[k].h = f; s->handles[k].wr = (hf & HFS_O_WRITE) != 0;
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
    int r = hfs_pwrite(h->h, off, q->b + 40, n, &put);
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
    if (r) { s->handles[k].used = 0; return r; }
    uint8_t *o = vfs_payload(s, q, 16);
    if (!o) { hfs_list_close(l); s->handles[k].used = 0; return -VFS_EINVAL; }
    VfsHandle *h = &s->handles[k];
    h->isdir = 1; h->l = l; h->pos = 0; h->stash = 0;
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
    if (want != h->pos) {   /* seek: count from the start again */
        hfs_list_rewind(h->l);
        h->pos = 0; h->stash = 0;
        while (h->pos < want) {
            int r = vfs_dir_peek(h);
            if (r < 0) return r;
            if (r == 0) break;
            h->stash = 0; h->pos++;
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
    q.room = c->wr_len >= 16 ? c->wr_len - 16 : 0;
    if (q.room > VFS_REQ_MAX - 16) q.room = VFS_REQ_MAX - 16;
    if (q.len < 40 || q.len > n) r = -VFS_EINVAL;
    else {
        q.b = s->req + 40; q.blen = q.len - 40;
        r = vfs_dispatch(s, &q);
    }
    if (r == VFS_NOREPLY || c->wr_len < 16) { virtq_push(&s->v, qi, c, 0); return; }
    if (r < 0) q.rlen = 0;
    uint32_t len = 16 + q.rlen;
    vfs_p32(s->rep, len);
    vfs_p32(s->rep + 4, (uint32_t)(r < 0 ? r : 0));
    vfs_p64(s->rep + 8, q.unique);
    uint64_t w = vio_write(&s->v, c, 0, s->rep, len);
    virtq_push(&s->v, qi, c, (uint32_t)w);
}

static void vfs_notify(VirtioDev *v, int qi)
{
    VfsShare *s = v->ctx;
    for (int k = 0; k < VFS_QSIZE; k++) {
        int r = virtq_pop(v, qi, &s->chain);
        if (r <= 0) return;
        vfs_serve(s, qi);
    }
}
static void vfs_dev_reset(VirtioDev *v) { vfs_forget_all(v->ctx); }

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

/* -share TAG=HOSTDIR[,ro]: remembered here, opened by virtiofs_register().
 * 1 = ok; else a message in err. */
MAYBE_UNUSED static int vfs_parse_opt(const char *arg, char *err, size_t errn)
{
    const char *eq = strchr(arg, '=');
    if (vfs_nshares >= VFS_MAX_SHARES) { snprintf(err, errn, "at most %d shares", VFS_MAX_SHARES); return 0; }
    if (!eq || eq == arg || eq - arg > 36) { snprintf(err, errn, "-share TAG=HOSTDIR[,ro]: TAG is 1-36 characters"); return 0; }
    for (const char *p = arg; p < eq; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.')) {
            snprintf(err, errn, "-share: TAG may have letters, digits, '_', '-' and '.' only");
            return 0;
        }
    size_t tl = (size_t)(eq - arg);
    for (int i = 0; i < vfs_nshares; i++)
        if (strlen(vfs_shares[i]->tag) == tl && !memcmp(vfs_shares[i]->tag, arg, tl)) { snprintf(err, errn, "-share: tag used twice"); return 0; }
    const char *path = eq + 1;
    size_t pl = strlen(path);
    int ro = 0;
    if (pl >= 3 && !strcmp(path + pl - 3, ",ro")) { ro = 1; pl -= 3; }
    if (!pl) { snprintf(err, errn, "-share: no host folder"); return 0; }
    VfsShare *s = calloc(1, sizeof *s);
    char *pc = malloc(pl + 1);
    if (!s || !pc) { free(s); free(pc); snprintf(err, errn, "out of memory"); return 0; }
    memcpy(pc, path, pl); pc[pl] = 0;
    memcpy(s->tag, arg, tl); s->tag[tl] = 0;
    s->path = pc; s->ro = ro; s->root = HFS_NONE;
    vfs_shares[vfs_nshares++] = s;
    return 1;
}

/* Open each share's folder and put its device in the machine. */
static void virtiofs_register(void)
{
    static void (*const adders[VFS_MAX_SHARES])(void) = { vfs_pci_add0, vfs_pci_add1, vfs_pci_add2, vfs_pci_add3,
                                                          vfs_pci_add4, vfs_pci_add5, vfs_pci_add6, vfs_pci_add7 };
    for (int n = 0; n < vfs_nshares; n++) {
        VfsShare *s = vfs_shares[n];
        if (hfs_root_open(s->path, &s->root)) die("-share %s: cannot open the folder %s", s->tag, s->path);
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
}
