/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
/*
 * host_fs_posix.c - dev_virtiofs.h's host file system contract on Linux
 * (and other POSIX systems). Included by vslop_kvm.c after vslop_core.h, and
 * by the tests that build the machine without a hypervisor.
 *
 * Containment: every call gets a directory descriptor that vslop opened
 * itself (the share root, or a directory reached from it one checked name at
 * a time) plus one name that vfs_name_ok() accepted (no '/', not "." or
 * ".."). Every open uses O_NOFOLLOW, so a symbolic link is never followed,
 * wherever it points and whenever it appears (a link swapped in between a
 * lookup and an open fails the open with ELOOP or ENOTDIR). Files are
 * opened O_NONBLOCK and must turn out to be regular files (a FIFO would
 * otherwise block the vCPU); everything that is not a directory or a
 * regular file shows as an unopenable file of mode 0. chmod goes through
 * the descriptor of the file itself (on Linux, an O_PATH descriptor via
 * /proc/self/fd), never through a name that could be a link; times are set
 * with AT_SYMLINK_NOFOLLOW; truncation through an O_NOFOLLOW descriptor.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/resource.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include "core/vslop_core.h"
#ifndef O_PATH
#define O_PATH 0
#define HFS_NO_OPATH 1
#endif

/* Host errno -> Linux errno for the guest. On Linux the numbers are the
 * same; elsewhere the names are mapped and the rest become EIO. */
static int hfs_err(int e)
{
    switch (e) {
    case EPERM: return -VFS_EPERM;
    case ENOENT: return -VFS_ENOENT;
    case EBADF: return -VFS_EBADF;
    case ENOMEM: return -VFS_ENOMEM;
    case EACCES: return -VFS_EACCES;
    case EBUSY: return -VFS_EBUSY;
    case EEXIST: return -VFS_EEXIST;
    case EXDEV: return -VFS_EXDEV;
    case ENOTDIR: return -VFS_ENOTDIR;
    case EISDIR: return -VFS_EISDIR;
    case EINVAL: return -VFS_EINVAL;
    case ENFILE: return -VFS_ENFILE;
    case EMFILE: return -VFS_EMFILE;
    case EFBIG: return -VFS_EFBIG;
    case ENOSPC: return -VFS_ENOSPC;
    case EROFS: return -VFS_EROFS;
    case ENAMETOOLONG: return -VFS_ENAMETOOLONG;
    case ENOTEMPTY: return -VFS_ENOTEMPTY;
    case ELOOP: return -VFS_ELOOP;
    case EOVERFLOW: return -VFS_EOVERFLOW;
#ifdef EDQUOT
    case EDQUOT: return -VFS_ENOSPC;
#endif
    default: return -VFS_EIO;
    }
}

int hfs_case_insensitive = 0;   /* Linux file names are case-sensitive (dev_virtiofs.h) */
int hfs_host_owners = 1;        /* uid, gid and mode are the host's own (dev_virtiofs.h) */
int hfs_name_ok_host(const char *name, size_t len) { (void)name; (void)len; return 1; }

static void hfs_attr_from(const struct stat *st, HfsAttr *a)
{
    memset(a, 0, sizeof *a);
    a->ino = (uint64_t)st->st_ino;
    a->nlink = (uint32_t)st->st_nlink;
    a->uid = (uint32_t)st->st_uid; a->gid = (uint32_t)st->st_gid;
#if defined(__APPLE__)
    a->atime = st->st_atimespec.tv_sec; a->atime_ns = (uint32_t)st->st_atimespec.tv_nsec;
    a->mtime = st->st_mtimespec.tv_sec; a->mtime_ns = (uint32_t)st->st_mtimespec.tv_nsec;
    a->ctime = st->st_ctimespec.tv_sec; a->ctime_ns = (uint32_t)st->st_ctimespec.tv_nsec;
#else
    a->atime = st->st_atim.tv_sec; a->atime_ns = (uint32_t)st->st_atim.tv_nsec;
    a->mtime = st->st_mtim.tv_sec; a->mtime_ns = (uint32_t)st->st_mtim.tv_nsec;
    a->ctime = st->st_ctim.tv_sec; a->ctime_ns = (uint32_t)st->st_ctim.tv_nsec;
#endif
    if (S_ISDIR(st->st_mode)) a->mode = VFS_S_IFDIR | (st->st_mode & 0777);
    else if (S_ISREG(st->st_mode)) {
        a->mode = VFS_S_IFREG | (st->st_mode & 0777);
        a->size = (uint64_t)st->st_size;
        a->blocks = (uint64_t)st->st_blocks;
    } else a->mode = VFS_S_IFREG;   /* link, device, FIFO, socket: a file nobody can open */
}

/* fd_budget.h: the soft limit, raised towards the hard one (at most 16384). */
uint32_t host_fd_limit(void)
{
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl)) return 1024;
    if (rl.rlim_cur < 16384 && rl.rlim_cur < rl.rlim_max) {
        rlim_t want = rl.rlim_max < 16384 ? rl.rlim_max : 16384;
        struct rlimit nl = rl;
        nl.rlim_cur = want;
        if (!setrlimit(RLIMIT_NOFILE, &nl)) rl.rlim_cur = want;
    }
    return rl.rlim_cur > 1000000 ? 1000000u : (uint32_t)rl.rlim_cur;
}
int hfs_root_open(const char *path, HfsH *root)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return hfs_err(errno);
    host_fd_limit();   /* open files are host descriptors: make room (fd_budget.h) */
    *root = fd;
    return 0;
}
int hfs_dir_open(HfsH dir, const char *name, HfsH *out)
{
    int fd = openat((int)dir, name, O_PATH | O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ELOOP ? -VFS_ENOTDIR : hfs_err(errno);
    *out = fd;
    return 0;
}
void hfs_close(HfsH h) { if (h >= 0) close((int)h); }
int hfs_stat(HfsH dir, const char *name, HfsAttr *a)
{
    struct stat st;
    if (fstatat((int)dir, name, &st, AT_SYMLINK_NOFOLLOW)) return hfs_err(errno);
    hfs_attr_from(&st, a);
    return 0;
}
int hfs_fstat(HfsH h, HfsAttr *a)
{
    struct stat st;
    if (fstat((int)h, &st)) return hfs_err(errno);
    hfs_attr_from(&st, a);
    return 0;
}
int hfs_open(HfsH dir, const char *name, int flags, uint32_t mode, HfsH *out)
{
    int o = (flags & HFS_O_WRITE) ? ((flags & HFS_O_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
    o |= O_NOFOLLOW | O_NONBLOCK | O_NOCTTY | O_CLOEXEC;
    if (flags & HFS_O_CREATE) o |= O_CREAT;
    if (flags & HFS_O_EXCL) o |= O_EXCL;
    struct stat st;
    /* not a regular file: refuse before opening (opening a device can do
     * something by itself); the check after the open catches a swap */
    if (!fstatat((int)dir, name, &st, AT_SYMLINK_NOFOLLOW)) {
        if (S_ISDIR(st.st_mode)) return -VFS_EISDIR;
        if (!S_ISREG(st.st_mode)) return -VFS_EACCES;
    } else if (errno != ENOENT || !(flags & HFS_O_CREATE)) return hfs_err(errno);
    int fd = openat((int)dir, name, o, (mode_t)(mode & 0777));
    if (fd < 0) return errno == ELOOP ? -VFS_EACCES : hfs_err(errno);
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        int dir_ = !fstat(fd, &st) && S_ISDIR(st.st_mode);
        close(fd);
        return dir_ ? -VFS_EISDIR : -VFS_EACCES;
    }
    if ((flags & HFS_O_TRUNC) && ftruncate(fd, 0)) { int e = errno; close(fd); return hfs_err(e); }
    *out = fd;
    return 0;
}
int hfs_pread(HfsH f, uint64_t off, void *buf, uint32_t n, uint32_t *got)
{
    uint32_t done = 0;
    while (done < n) {
        ssize_t k = pread((int)f, (uint8_t *)buf + done, n - done, (off_t)(off + done));
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) { if (!done) return hfs_err(errno); break; }
        if (k == 0) break;
        done += (uint32_t)k;
    }
    *got = done;
    return 0;
}
int hfs_pwrite(HfsH f, uint64_t off, const void *buf, uint32_t n, uint32_t *put)
{
    uint32_t done = 0;
    while (done < n) {
        ssize_t k = pwrite((int)f, (const uint8_t *)buf + done, n - done, (off_t)(off + done));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { if (!done) return k < 0 ? hfs_err(errno) : -VFS_EIO; break; }
        done += (uint32_t)k;
    }
    *put = done;
    return 0;
}
int hfs_fsync(HfsH f) { return fsync((int)f) ? hfs_err(errno) : 0; }
int hfs_mkdir(HfsH dir, const char *name, uint32_t mode)
{
    return mkdirat((int)dir, name, (mode_t)(mode & 0777)) ? hfs_err(errno) : 0;
}
int hfs_unlink(HfsH dir, const char *name, int isdir)
{
    return unlinkat((int)dir, name, isdir ? AT_REMOVEDIR : 0) ? hfs_err(errno) : 0;   /* never follows */
}
int hfs_rename(HfsH d1, const char *n1, HfsH d2, const char *n2, int flags)
{
    if (flags & HFS_RENAME_NOREPLACE) {
#if defined(__linux__) && defined(SYS_renameat2) && !defined(HFS_TEST_NO_NOREPLACE)
        if (syscall(SYS_renameat2, (int)d1, n1, (int)d2, n2, 1u /* RENAME_NOREPLACE */) == 0) return 0;
        if (errno != ENOSYS && errno != EINVAL) return hfs_err(errno);
#endif
        /* A kernel before 3.15 or a file system without RENAME_NOREPLACE
         * (NFS, some FUSE ones): n2 is taken first, by an empty file or
         * folder of ours - that fails when there is one - and the rename
         * replaces that. What is left: a host program that writes to our
         * empty file, or renames over it, in the moment between the two
         * (never the guest: its requests run one at a time). Both ends stay
         * inside the share (d1/d2 are share handles, n1/n2 single checked
         * names). */
        struct stat st;
        if (fstatat((int)d1, n1, &st, AT_SYMLINK_NOFOLLOW)) return hfs_err(errno);
        int dir = S_ISDIR(st.st_mode);
        struct stat mine, now;
        if (dir) { if (mkdirat((int)d2, n2, 0700)) return hfs_err(errno); }
        else {
            int fd = openat((int)d2, n2, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd < 0) return hfs_err(errno);
            close(fd);
        }
        int known = !fstatat((int)d2, n2, &mine, AT_SYMLINK_NOFOLLOW);
        if (!renameat((int)d1, n1, (int)d2, n2)) return 0;
        int e = errno;
        if (known && !fstatat((int)d2, n2, &now, AT_SYMLINK_NOFOLLOW) && now.st_dev == mine.st_dev && now.st_ino == mine.st_ino &&
            (dir || now.st_size == 0))
            unlinkat((int)d2, n2, dir ? AT_REMOVEDIR : 0);   /* still ours, still empty */
        return hfs_err(e);
    }
    return renameat((int)d1, n1, (int)d2, n2) ? hfs_err(errno) : 0;   /* links themselves are moved */
}
/* the regular file `fd` (O_PATH, st: its fstat) open for writing: through
 * /proc the same file; without /proc by name, and then checked to be it */
static int hfs_reopen_write(int dir, const char *name, int fd, const struct stat *st)
{
    int w = -1;
#if defined(__linux__) && !defined(HFS_NO_OPATH)
    char p[64];
    snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
    w = openat(AT_FDCWD, p, O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
    if (w >= 0 || errno != ENOENT) return w >= 0 ? w : hfs_err(errno);
#endif
    (void)fd;
    w = openat(dir, name, O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY);
    if (w < 0) return errno == ELOOP ? -VFS_EACCES : hfs_err(errno);
    struct stat now;
    if (fstat(w, &now) || now.st_dev != st->st_dev || now.st_ino != st->st_ino) { close(w); return -VFS_EACCES; }
    return w;
}
int hfs_setattr(HfsH dir, const char *name, HfsH f, const HfsSet *s)
{
    int fd = (int)f, own = 0, r = 0;
    struct stat st;
    if (f == HFS_NONE && (s->size_set || s->mode_set)) {
        if (!name) fd = (int)dir;   /* the share root */
        else {
            /* a descriptor of the entry itself: O_PATH opens a link as the
             * link, and no device: opening one can do something by itself */
            fd = openat((int)dir, name, O_PATH | O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY);
            if (fd < 0) return errno == ELOOP ? -VFS_EACCES : hfs_err(errno);
            own = 1;
            if (s->size_set) {   /* a regular file: opened for writing, the very one looked at */
                if (fstat(fd, &st)) { int e = errno; close(fd); return hfs_err(e); }
                if (!S_ISREG(st.st_mode)) { close(fd); return S_ISDIR(st.st_mode) ? -VFS_EISDIR : -VFS_EACCES; }
                int wr = hfs_reopen_write((int)dir, name, fd, &st);
                close(fd);
                if (wr < 0) return wr;
                fd = wr;
            }
        }
    }
    if (fd >= 0 && (s->size_set || s->mode_set)) {
        if (fstat(fd, &st)) r = hfs_err(errno);
        else if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) r = -VFS_EACCES;
        else if (s->size_set && !S_ISREG(st.st_mode)) r = -VFS_EISDIR;
    }
    if (!r && s->size_set && ftruncate(fd, (off_t)s->size)) r = hfs_err(errno);
    if (!r && s->mode_set) {
#if defined(__linux__) && !defined(HFS_NO_OPATH)
        if (own && !s->size_set) {   /* fchmod() refuses O_PATH descriptors: go through /proc */
            char p[64];
            snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
            if (chmod(p, (mode_t)s->mode)) r = hfs_err(errno);
        } else if (fchmod(fd, (mode_t)s->mode)) r = hfs_err(errno);
#else
        if (own && !s->size_set) { if (fchmodat((int)dir, name, (mode_t)s->mode, AT_SYMLINK_NOFOLLOW)) r = hfs_err(errno); }
        else if (fchmod(fd, (mode_t)s->mode)) r = hfs_err(errno);
#endif
    }
    if (!r && (s->atime_set || s->mtime_set)) {
        struct timespec ts[2];
        ts[0].tv_sec = s->atime; ts[0].tv_nsec = s->atime_now ? UTIME_NOW : (long)s->atime_ns;
        ts[1].tv_sec = s->mtime; ts[1].tv_nsec = s->mtime_now ? UTIME_NOW : (long)s->mtime_ns;
        if (!s->atime_set) ts[0].tv_nsec = UTIME_OMIT;
        if (!s->mtime_set) ts[1].tv_nsec = UTIME_OMIT;
        int e;
        if (f != HFS_NONE) e = futimens((int)f, ts);
        else if (!name) e = futimens((int)dir, ts);
        else e = utimensat((int)dir, name, ts, AT_SYMLINK_NOFOLLOW);
        if (e) r = hfs_err(errno);
    }
    if (own) close(fd);
    return r;
}
int hfs_statfs(HfsH root, HfsStatfs *s)
{
    struct statvfs v;
    if (fstatvfs((int)root, &v)) return hfs_err(errno);
    s->bsize = (uint32_t)(v.f_frsize ? v.f_frsize : v.f_bsize);
    s->blocks = v.f_blocks; s->bfree = v.f_bfree; s->bavail = v.f_bavail;
    s->files = v.f_files; s->ffree = v.f_ffree;
    return 0;
}

struct HfsList { DIR *d; };
int hfs_list_open(HfsH dir, HfsList **l)
{
    int fd = openat((int)dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return hfs_err(errno);
    HfsList *x = malloc(sizeof *x);
    if (!x) { close(fd); return -VFS_ENOMEM; }
    x->d = fdopendir(fd);
    if (!x->d) { int e = errno; close(fd); free(x); return hfs_err(e); }
    *l = x;
    return 0;
}
int hfs_list_next(HfsList *l, char name[256], uint32_t *type, uint64_t *ino)
{
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(l->d);
        if (!e) return errno ? hfs_err(errno) : 0;
        size_t n = strlen(e->d_name);
        if (!vfs_name_ok(e->d_name, n)) continue;   /* also skips "." and ".." */
        memcpy(name, e->d_name, n + 1);
        *ino = (uint64_t)e->d_ino;
        *type = VFS_S_IFREG;
#ifdef DT_DIR
        if (e->d_type == DT_DIR) *type = VFS_S_IFDIR;
        else if (e->d_type == DT_UNKNOWN) {
            struct stat st;
            if (!fstatat(dirfd(l->d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) && S_ISDIR(st.st_mode)) *type = VFS_S_IFDIR;
        }
#else
        struct stat st;
        if (!fstatat(dirfd(l->d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) && S_ISDIR(st.st_mode)) *type = VFS_S_IFDIR;
#endif
        return 1;
    }
}
void hfs_list_rewind(HfsList *l) { rewinddir(l->d); }
void hfs_list_close(HfsList *l) { closedir(l->d); free(l); }
