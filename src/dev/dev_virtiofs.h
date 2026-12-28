/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dev_virtiofs.h - shared folders: virtio-fs (virtio device 26, PCI
 * 1AF4:105A) with a FUSE server inside vslop. Option
 * -share TAG=HOSTDIR[,ro][,reserve=MB], one PCI device per share (slots
 * 08h-0Fh, up to 8 shares).
 *
 * Host resources (review D2, D3): every open file and directory is a host
 * descriptor; together with the NAT's sockets they stay inside one budget
 * (src/core/fd_budget.h), and past it OPEN, CREATE and OPENDIR answer
 * ENFILE. Each share also has its own table (VFS_MAX_HANDLES). Writes are
 * limited only by the host drive, unless ,reserve=MB: then WRITE, growing
 * a file (SETATTR size, FALLOCATE), CREATE, MKNOD and MKDIR answer ENOSPC
 * while the drive holding HOSTDIR has less than MB free (looked at about
 * once a second, and again before the reserve would be crossed), so a
 * guest cannot fill the host's drive through the share. Without it the
 * host's own limits apply (disk images have their own: -disk-reserve).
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
 *  - Per doorbell at most VFS_KICK_BYTES of work - bytes copied in and
 *    out (so READ/WRITE's host I/O), VFS_REQ_COST per request, and the
 *    directory entries a READDIR walks or READDIRPLUS looks up - and one
 *    queue's worth of requests (AUD-04): the batch stops after the request
 *    that passed it, and vfs_poll() (machine_poll(), CPU 0 kicked to it)
 *    carries on. A READDIR offset behind the handle's position counts from
 *    the start again, one ahead walks forward; either walks at most
 *    VFS_SEEK_MAX entries (else EINVAL).
 */

/* ---------------------------------------------------- host_fs contract
 * Implemented by src/host/host_fs_posix.c (Linux) and src/host/host_fs_win.c
 * (Windows), included by the platform file. Handles are POSIX file
 * descriptors or Windows HANDLEs; -1 means none. Every function returns 0
 * or a negative Linux errno (VFS_E*). `name` is always one component that
 * vfs_name_ok() accepted. */
#ifndef VSLOP_DEV_DEV_VIRTIOFS_H
#define VSLOP_DEV_DEV_VIRTIOFS_H
#include "core/base.h"
#include "dev/dev_virtio.h"
#include "core/snap_fmt.h"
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

int  hfs_root_open(const char *path, HfsH *root);            /* the share's top folder */
int  hfs_dir_open(HfsH dir, const char *name, HfsH *out);    /* a real subdirectory (no link) */
void hfs_close(HfsH h);
int  hfs_stat(HfsH dir, const char *name, HfsAttr *a);       /* the entry itself; links: mode 0 file */
int  hfs_fstat(HfsH h, HfsAttr *a);
/* a regular file; HFS_O_CREATE makes one with `mode` (0777 bits) */
int  hfs_open(HfsH dir, const char *name, int flags, uint32_t mode, HfsH *out);
int  hfs_pread(HfsH f, uint64_t off, void *buf, uint32_t n, uint32_t *got);
int  hfs_pwrite(HfsH f, uint64_t off, const void *buf, uint32_t n, uint32_t *put);
int  hfs_fsync(HfsH f);
int  hfs_mkdir(HfsH dir, const char *name, uint32_t mode);
int  hfs_unlink(HfsH dir, const char *name, int isdir);
int  hfs_rename(HfsH d1, const char *n1, HfsH d2, const char *n2, int flags);
/* change the entry `name` in dir, or the open file f if f != HFS_NONE */
int  hfs_setattr(HfsH dir, const char *name, HfsH f, const HfsSet *s);
int  hfs_statfs(HfsH root, HfsStatfs *s);
/* listing a directory (its own handle; dir stays the caller's) */
int  hfs_list_open(HfsH dir, HfsList **l);
/* next entry: 1 and name/type (VFS_S_IFDIR or VFS_S_IFREG)/ino, 0 at the
 * end, <0 error. "." and "..", and names vfs_name_ok() refuses, are skipped. */
int  hfs_list_next(HfsList *l, char name[256], uint32_t *type, uint64_t *ino);
void hfs_list_rewind(HfsList *l);
void hfs_list_close(HfsList *l);
int  hfs_name_ok_host(const char *name, size_t len);
extern int hfs_case_insensitive;   /* the host's names ignore case (Windows: 1); tests may set it */
/* 1: HfsAttr's uid/gid/mode are the host's own (POSIX). 0 (Windows): the
 * host has no Unix owners; hfs_*stat() give uid 0 and a mode from the
 * read-only attribute (folders 0755, files 0644 or 0444), and the share
 * shows every entry as owned by its owner (,uid=/,gid= or FUSE_INIT's
 * caller), with no write bits on a ,ro share (vfs_attr()). Tests may set it. */
extern int hfs_host_owners;
int vfs_name_ok(const char *name, size_t len);

/* ------------------------------------------------------------ state */
#define VFS_MAX_SHARES  8
#ifndef VFS_MAX_NODES               /* (the tests make these small) */
#define VFS_MAX_NODES   65536u      /* names the guest holds (its inode cache) */
#endif
#ifndef VFS_MAX_HANDLES
#define VFS_MAX_HANDLES 4096u       /* open files and directories */
#endif
#define VFS_MAX_DEPTH   128         /* directory levels below the share root */
#define VFS_KICK_BYTES  (16u << 20) /* work per doorbell (AUD-04); the rest from vfs_poll() */
#ifndef VFS_SEEK_MAX                /* (the tests make it small) */
#define VFS_SEEK_MAX    (1u << 20)  /* directory entries one READDIR may walk to reach its offset */
#endif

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
    uint32_t node, ngen;         /* the node it was opened on, and that node's generation then */
    int hf;                      /* HFS_O_READ / HFS_O_WRITE it was opened with (a snapshot load reopens so) */
} VfsHandle;

typedef struct {
    char tag[37];
    const char *path;
    int ro;
    int uid_set, gid_set;        /* ,uid=N / ,gid=N given (hosts without owners: hfs_host_owners 0) */
    uint32_t uid, gid;           /* the owner every entry shows (hfs_host_owners 0): option or FUSE_INIT's */
    uint64_t reserve;            /* ,reserve=MB in bytes; 0 = none (vfs_space()) */
    uint64_t fs_free, fs_at, fs_since;   /* last free-space look, when, bytes written since */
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
    uint64_t work;               /* bytes of work in this vfs_run() (AUD-04) */
    uint32_t more;               /* bit q: queue q has requests left for vfs_poll() */
    uint64_t pauses;             /* batches cut short by the budget */
    /* the shared-folder hub (0.7, docs/SHARES_RUNTIME.md) */
    int hub;                     /* this device is the hub: its root lists the folders in vfs_subs[] */
    uint32_t idbits;             /* a folder in the hub: bits 16-31 of the low word of every node id and
                                  * file handle it gives (slot + 1 << 24 | epoch << 16); 0 otherwise */
    int declared;                /* a folder in the hub named at the start (-share NAME=DIR,hub|later) */
    int at_start, shown;         /* ... in the hub at the start / now (the guest sees it) */
} VfsShare;
extern VfsShare *vfs_shares[VFS_MAX_SHARES];
extern int vfs_nshares;
int vfs_parse_opt(const char *arg, char *err, size_t errn);

/* ------------------------------------------------- the hub (0.7)
 * One more virtio-fs device whose root is vslop's own: a folder per
 * share in it, added and removed while the machine runs, without PCI
 * hot-plug (docs/SHARES_RUNTIME.md). The guest mounts the hub once (tag
 * -share-hub TAG, default "vslop"); folders show and go in its root.
 * Folders come from -share NAME=DIR,hub (in the hub from the start) or
 * ,later (named, shown by `share add NAME`), and from the Windows
 * window's Devices > Shared folders > Add shared folder... (a folder the
 * user picked). The control port only shows or takes away a folder by
 * NAME: it never names a host folder. The caller holds the device lock. */
#define VFS_HUB_MAX 16
extern VfsShare *vfs_hub;                    /* NULL: this machine has no hub */
extern VfsShare *vfs_subs[VFS_HUB_MAX];      /* the hub's folders by slot; NULL = free */
int vfs_hub_opt(const char *tag, char *err, size_t errn);   /* -share-hub TAG */
int vfs_hub_wanted(void);                    /* the hub will be in the machine (options) */
/* Show folder NAME in the hub: path NULL = one named at the start; else a
 * folder the user picked in the window (a new NAME). 1 = done; msg says. */
int vfs_hub_add(const char *name, const char *path, int ro, char *msg, size_t n);
/* Take NAME out of the hub: refused while the guest holds files open in
 * it, unless force (they are closed; the guest gets EBADF). */
int vfs_hub_remove(const char *name, int force, char *msg, size_t n);
/* 1: the folders shown differ from the start (snapshots refused) */
int vfs_hub_changed(void);
int vfs_hub_name_ok(const char *name);
void virtiofs_register(void);
void vfs_poll(void);
void snap_save_vfs(SnapBuf *out);
int vfs_snap_ok(char *why, size_t whyn);
int snap_load_vfs(SnapRd *r, int apply);

#endif /* VSLOP_DEV_DEV_VIRTIOFS_H */
