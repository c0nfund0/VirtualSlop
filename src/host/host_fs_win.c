/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
/*
 * host_fs_win.c - dev_virtiofs.h's host file system contract on Windows.
 * Included by vslop.c after vslop_core.h (and by the tests' Windows builds).
 * Needs <windows.h> first; uses ntdll's NtCreateFile, NtSetInformationFile
 * and NtQueryVolumeInformationFile, looked up at run time (no import
 * library needed, MSVC or MinGW).
 *
 * Containment: every open is an NtCreateFile of ONE validated name relative
 * to a directory handle vslop opened itself (the share root, or a directory
 * reached from it the same way), with FILE_OPEN_REPARSE_POINT, so a
 * symbolic link, junction or other reparse point is opened as itself and
 * never followed; the handle's attributes are then checked and a reparse
 * point is refused (shown to the guest as a file of mode 0 that cannot be
 * opened; deleting or renaming it affects the reparse point, not its
 * target). No Win32 path parsing is involved after the root, so DOS device
 * names, "\\?\" prefixes, drive letters and alternate data streams cannot be
 * reached; names are also checked (hfs_name_ok_host) so the guest cannot
 * create names Windows programs could not handle. UTF-8 <-> UTF-16 is
 * strict in both directions (invalid sequences refused).
 */
#include <winternl.h>
#include "core/vslop_core.h"

#ifndef FILE_OPEN
#define FILE_OPEN 1
#endif
#ifndef FILE_CREATE
#define FILE_CREATE 2
#endif
#ifndef FILE_OPEN_IF
#define FILE_OPEN_IF 3
#endif
#ifndef FILE_DIRECTORY_FILE
#define FILE_DIRECTORY_FILE 0x00000001
#endif
#ifndef FILE_SYNCHRONOUS_IO_NONALERT
#define FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#endif
#ifndef FILE_NON_DIRECTORY_FILE
#define FILE_NON_DIRECTORY_FILE 0x00000040
#endif
#ifndef FILE_OPEN_REPARSE_POINT
#define FILE_OPEN_REPARSE_POINT 0x00200000
#endif
#ifndef OBJ_CASE_INSENSITIVE
#define OBJ_CASE_INSENSITIVE 0x00000040
#endif

#ifndef WC_ERR_INVALID_CHARS
#define WC_ERR_INVALID_CHARS 0x00000080
#endif
/* kernel32's FILE_INFO_BY_HANDLE_CLASS calls and structures, declared here
 * (MinGW hides them below _WIN32_WINNT 0x0600) and looked up at run time */
enum { HFS_BASIC = 0, HFS_DISPOSITION = 4, HFS_EOF = 6, HFS_IDBOTHDIR = 10, HFS_IDBOTHDIR_RESTART = 11,
       HFS_DISPOSITION_EX = 21 };
typedef struct { LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime; DWORD FileAttributes; } HfsBasicInfo;
typedef struct {
    DWORD NextEntryOffset, FileIndex;
    LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime, EndOfFile, AllocationSize;
    DWORD FileAttributes, FileNameLength, EaSize;
    CHAR ShortNameLength;
    WCHAR ShortName[12];
    LARGE_INTEGER FileId;
    WCHAR FileName[1];
} HfsIdBothDirInfo;
typedef BOOL (WINAPI *HfsSetInfoByHandle)(HANDLE, int, LPVOID, DWORD);
typedef BOOL (WINAPI *HfsGetInfoByHandleEx)(HANDLE, int, LPVOID, DWORD);
static HfsSetInfoByHandle hfs_SetInfo;
static HfsGetInfoByHandleEx hfs_GetInfoEx;

typedef LONG (NTAPI *HfsNtCreateFile)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER,
                                      ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
typedef LONG (NTAPI *HfsNtSetInfo)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG);
typedef LONG (NTAPI *HfsNtQueryVol)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG);
static HfsNtCreateFile hfs_NtCreateFile;
static HfsNtSetInfo hfs_NtSetInformationFile;
static HfsNtQueryVol hfs_NtQueryVolumeInformationFile;

static int hfs_nt_err(LONG st)
{
    switch ((ULONG)st) {
    case 0xC0000034u: case 0xC000003Au: case 0xC0000056u: return -VFS_ENOENT;   /* name / path not found, delete pending */
    case 0xC0000022u: case 0xC0000121u: return -VFS_EACCES;                   /* access denied, cannot delete */
    case 0xC0000043u: return -VFS_EBUSY;                                         /* sharing violation */
    case 0xC0000035u: return -VFS_EEXIST;                                        /* name collision */
    case 0xC0000101u: return -VFS_ENOTEMPTY;
    case 0xC00000BAu: return -VFS_EISDIR;                                        /* file is a directory */
    case 0xC0000103u: return -VFS_ENOTDIR;                                       /* not a directory */
    case 0xC000007Fu: return -VFS_ENOSPC;                                        /* disk full */
    case 0xC0000033u: case 0xC000000Du: return -VFS_EINVAL;                      /* invalid name, parameter */
    case 0xC00000D4u: return -VFS_EXDEV;                                         /* not same device */
    case 0xC00000A2u: return -VFS_EROFS;                                         /* media write protected */
    case 0xC0000017u: case 0xC000009Au: return -VFS_ENOMEM;
    default: return -VFS_EIO;
    }
}
static int hfs_w32_err(DWORD e)
{
    switch (e) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: return -VFS_ENOENT;
    case ERROR_ACCESS_DENIED: return -VFS_EACCES;
    case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: return -VFS_EBUSY;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return -VFS_EEXIST;
    case ERROR_DIR_NOT_EMPTY: return -VFS_ENOTEMPTY;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return -VFS_ENOSPC;
    case ERROR_INVALID_NAME: case ERROR_INVALID_PARAMETER: return -VFS_EINVAL;
    case ERROR_FILENAME_EXCED_RANGE: return -VFS_ENAMETOOLONG;
    case ERROR_NOT_SAME_DEVICE: return -VFS_EXDEV;
    case ERROR_DIRECTORY: return -VFS_ENOTDIR;
    case ERROR_WRITE_PROTECT: return -VFS_EROFS;
    case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY: return -VFS_ENOMEM;
    default: return -VFS_EIO;
    }
}

/* Windows' own rules for a name, on top of vfs_name_ok()'s. */
int hfs_case_insensitive = 1;   /* NTFS names ignore case (as Windows opens them) (dev_virtiofs.h) */
int hfs_host_owners = 0;        /* no Unix owners: dev_virtiofs.c shows one owner (dev_virtiofs.h) */
int hfs_name_ok_host(const char *name, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || strchr("<>:\"|?*", c)) return 0;   /* ':' = alternate data streams, drive letters */
    }
    if (name[len - 1] == '.' || name[len - 1] == ' ') return 0;   /* Win32 strips these: two names, one file */
    /* reserved device names, with or without an extension */
    size_t b = 0;
    while (b < len && name[b] != '.') b++;
    while (b > 0 && name[b - 1] == ' ') b--;
    char u[8];
    if (b >= 3 && b <= 7) {
        for (size_t i = 0; i < b; i++) u[i] = (char)((name[i] >= 'a' && name[i] <= 'z') ? name[i] - 32 : name[i]);
        u[b] = 0;
        static const char *const dev[] = { "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$" };
        for (size_t i = 0; i < sizeof dev / sizeof dev[0]; i++) if (!strcmp(u, dev[i])) return 0;
        if (b == 4 && (!memcmp(u, "COM", 3) || !memcmp(u, "LPT", 3)) && u[3] >= '0' && u[3] <= '9') return 0;
    }
    /* COM and LPT with superscript digits (U+00B9, U+00B2, U+00B3: C2 B9/B2/B3) */
    if (b == 5 && (name[0] | 0x20) == 'c' && (name[1] | 0x20) == 'o' && (name[2] | 0x20) == 'm' &&
        (unsigned char)name[3] == 0xC2 && ((unsigned char)name[4] == 0xB9 || (unsigned char)name[4] == 0xB2 || (unsigned char)name[4] == 0xB3)) return 0;
    if (b == 5 && (name[0] | 0x20) == 'l' && (name[1] | 0x20) == 'p' && (name[2] | 0x20) == 't' &&
        (unsigned char)name[3] == 0xC2 && ((unsigned char)name[4] == 0xB9 || (unsigned char)name[4] == 0xB2 || (unsigned char)name[4] == 0xB3)) return 0;
    return 1;
}

/* Open `name` (NULL = the directory itself again) relative to dir. */
static int hfs_nt_open(HANDLE dir, const char *name, ACCESS_MASK acc, ULONG disp, ULONG opts, HANDLE *out)
{
    WCHAR w[260];
    int wl = 0;
    if (name) {
        size_t n = strlen(name);
        if (n == 0 || n > 255) return -VFS_EINVAL;
        wl = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, (int)n, w, 259);
        if (wl <= 0) return -VFS_EINVAL;
    }
    UNICODE_STRING us;
    us.Length = us.MaximumLength = (USHORT)(wl * 2);
    us.Buffer = w;
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, dir, NULL);
    IO_STATUS_BLOCK io;
    HANDLE h = NULL;
    LONG st = hfs_NtCreateFile(&h, acc | SYNCHRONIZE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disp,
                               opts | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_REPARSE_POINT, NULL, 0);
    if (st < 0) return hfs_nt_err(st);
    *out = h;
    return 0;
}

static int64_t hfs_ft_unix(FILETIME ft, uint32_t *ns)
{
    int64_t t = (int64_t)((uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime) - 116444736000000000ll;
    int64_t s = t / 10000000, r = t % 10000000;
    if (r < 0) { r += 10000000; s--; }
    *ns = (uint32_t)(r * 100);
    return s;
}
static void hfs_attr_bhfi(const BY_HANDLE_FILE_INFORMATION *b, HfsAttr *a)
{
    memset(a, 0, sizeof *a);
    a->ino = (uint64_t)b->nFileIndexHigh << 32 | b->nFileIndexLow;
    a->nlink = b->nNumberOfLinks;
    a->atime = hfs_ft_unix(b->ftLastAccessTime, &a->atime_ns);
    a->mtime = hfs_ft_unix(b->ftLastWriteTime, &a->mtime_ns);
    a->ctime = hfs_ft_unix(b->ftLastWriteTime, &a->ctime_ns);
    if (b->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) a->mode = VFS_S_IFREG;   /* unopenable */
    /* Windows has no Unix owner (review R3-7): folders 0755, files 0644,
     * or 0444 with the read-only attribute; no execute bits on files.
     * dev_virtiofs.c puts the share's owner (,uid=/,gid=, else the
     * mounting guest user) in uid/gid and takes the write bits off on a
     * ,ro share (hfs_host_owners = 0). */
    else if (b->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) a->mode = VFS_S_IFDIR | 0755;
    else {
        a->mode = VFS_S_IFREG | ((b->dwFileAttributes & FILE_ATTRIBUTE_READONLY) ? 0444 : 0644);
        a->size = (uint64_t)b->nFileSizeHigh << 32 | b->nFileSizeLow;
        a->blocks = (a->size + 511) / 512;
    }
}
static int hfs_info(HANDLE h, BY_HANDLE_FILE_INFORMATION *b)
{
    return GetFileInformationByHandle(h, b) ? 0 : hfs_w32_err(GetLastError());
}

/* fd_budget.h: Windows has no small handle limit (about 16 million a
 * process); a fixed number keeps a guest from making millions. */
uint32_t host_fd_limit(void) { return 16384; }
int hfs_root_open(const char *path, HfsH *root)
{
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    if (!nt) return -VFS_EIO;
    hfs_NtCreateFile = (HfsNtCreateFile)(void (*)(void))GetProcAddress(nt, "NtCreateFile");
    hfs_NtSetInformationFile = (HfsNtSetInfo)(void (*)(void))GetProcAddress(nt, "NtSetInformationFile");
    hfs_NtQueryVolumeInformationFile = (HfsNtQueryVol)(void (*)(void))GetProcAddress(nt, "NtQueryVolumeInformationFile");
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (!k32) return -VFS_EIO;
    hfs_SetInfo = (HfsSetInfoByHandle)(void (*)(void))GetProcAddress(k32, "SetFileInformationByHandle");
    hfs_GetInfoEx = (HfsGetInfoByHandleEx)(void (*)(void))GetProcAddress(k32, "GetFileInformationByHandleEx");
    if (!hfs_NtCreateFile || !hfs_NtSetInformationFile || !hfs_NtQueryVolumeInformationFile || !hfs_SetInfo || !hfs_GetInfoEx)
        return -VFS_EIO;
    HANDLE h = CreateFileA(path, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return hfs_w32_err(GetLastError());
    BY_HANDLE_FILE_INFORMATION b;
    if (hfs_info(h, &b) || !(b.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { CloseHandle(h); return -VFS_ENOTDIR; }
    *root = (HfsH)h;
    return 0;
}
void hfs_close(HfsH h) { if (h != HFS_NONE && h) CloseHandle((HANDLE)h); }
/* opened, then refused if it is a reparse point (and *b filled) */
static int hfs_open_checked(HANDLE dir, const char *name, ACCESS_MASK acc, ULONG disp, ULONG opts, HANDLE *out,
                            BY_HANDLE_FILE_INFORMATION *b, int allow_reparse)
{
    int r = hfs_nt_open(dir, name, acc | FILE_READ_ATTRIBUTES, disp, opts, out);
    if (r) return r;
    if ((r = hfs_info(*out, b))) { CloseHandle(*out); return r; }
    if ((b->dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && !allow_reparse) { CloseHandle(*out); return -VFS_EACCES; }
    return 0;
}
int hfs_dir_open(HfsH dir, const char *name, HfsH *out)
{
    HANDLE h;
    BY_HANDLE_FILE_INFORMATION b;
    int r = hfs_open_checked((HANDLE)dir, name, FILE_LIST_DIRECTORY | FILE_TRAVERSE, FILE_OPEN, FILE_DIRECTORY_FILE, &h, &b, 0);
    if (r == -VFS_EACCES && !hfs_open_checked((HANDLE)dir, name, 0, FILE_OPEN, 0, &h, &b, 1)) {
        CloseHandle(h);   /* was it refused for being a reparse point? then it is no directory to us */
        if (b.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return -VFS_ENOTDIR;
    }
    if (r) return r;
    *out = (HfsH)h;
    return 0;
}
int hfs_stat(HfsH dir, const char *name, HfsAttr *a)
{
    HANDLE h;
    BY_HANDLE_FILE_INFORMATION b;
    int r = hfs_open_checked((HANDLE)dir, name, 0, FILE_OPEN, 0, &h, &b, 1);
    if (r) return r;
    CloseHandle(h);
    hfs_attr_bhfi(&b, a);
    return 0;
}
int hfs_fstat(HfsH f, HfsAttr *a)
{
    BY_HANDLE_FILE_INFORMATION b;
    int r = hfs_info((HANDLE)f, &b);
    if (r) return r;
    hfs_attr_bhfi(&b, a);
    return 0;
}
static int hfs_eof(HANDLE h, uint64_t size)
{
    LARGE_INTEGER e;
    e.QuadPart = (LONGLONG)size;
    return hfs_SetInfo(h, HFS_EOF, &e, sizeof e) ? 0 : hfs_w32_err(GetLastError());
}
int hfs_open(HfsH dir, const char *name, int flags, uint32_t mode, HfsH *out)
{
    (void)mode;
    ACCESS_MASK acc = 0;
    if (flags & HFS_O_READ) acc |= GENERIC_READ;
    if (flags & HFS_O_WRITE) acc |= GENERIC_WRITE | FILE_WRITE_ATTRIBUTES;
    ULONG disp = (flags & HFS_O_CREATE) ? ((flags & HFS_O_EXCL) ? FILE_CREATE : FILE_OPEN_IF) : FILE_OPEN;
    HANDLE h;
    BY_HANDLE_FILE_INFORMATION b;
    int r = hfs_open_checked((HANDLE)dir, name, acc, disp, FILE_NON_DIRECTORY_FILE, &h, &b, 0);
    if (r) return r;
    if ((flags & HFS_O_TRUNC) && (r = hfs_eof(h, 0))) { CloseHandle(h); return r; }
    *out = (HfsH)h;
    return 0;
}
int hfs_pread(HfsH f, uint64_t off, void *buf, uint32_t n, uint32_t *got)
{
    uint32_t done = 0;
    while (done < n) {
        OVERLAPPED o;
        memset(&o, 0, sizeof o);
        o.Offset = (DWORD)(off + done); o.OffsetHigh = (DWORD)((off + done) >> 32);
        DWORD k = 0;
        if (!ReadFile((HANDLE)f, (uint8_t *)buf + done, n - done, &k, &o)) {
            DWORD e = GetLastError();
            if (e == ERROR_HANDLE_EOF) break;
            if (!done) return hfs_w32_err(e);
            break;
        }
        if (!k) break;
        done += k;
    }
    *got = done;
    return 0;
}
int hfs_pwrite(HfsH f, uint64_t off, const void *buf, uint32_t n, uint32_t *put)
{
    uint32_t done = 0;
    while (done < n) {
        OVERLAPPED o;
        memset(&o, 0, sizeof o);
        o.Offset = (DWORD)(off + done); o.OffsetHigh = (DWORD)((off + done) >> 32);
        DWORD k = 0;
        if (!WriteFile((HANDLE)f, (const uint8_t *)buf + done, n - done, &k, &o) || !k) {
            if (!done) return hfs_w32_err(GetLastError());
            break;
        }
        done += k;
    }
    *put = done;
    return 0;
}
int hfs_fsync(HfsH f) { return FlushFileBuffers((HANDLE)f) ? 0 : hfs_w32_err(GetLastError()); }
int hfs_mkdir(HfsH dir, const char *name, uint32_t mode)
{
    (void)mode;
    HANDLE h;
    int r = hfs_nt_open((HANDLE)dir, name, FILE_LIST_DIRECTORY, FILE_CREATE, FILE_DIRECTORY_FILE, &h);
    if (r) return r;
    CloseHandle(h);
    return 0;
}
int hfs_unlink(HfsH dir, const char *name, int isdir)
{
    HANDLE h;
    BY_HANDLE_FILE_INFORMATION b;
    int r = hfs_open_checked((HANDLE)dir, name, DELETE, FILE_OPEN, 0, &h, &b, 1);
    if (r) return r;
    int rp = (b.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0, d = (b.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (!rp && isdir && !d) { CloseHandle(h); return -VFS_ENOTDIR; }
    if (!rp && !isdir && d) { CloseHandle(h); return -VFS_EISDIR; }
    /* POSIX semantics (gone from the folder at once) and read-only files
     * deletable, where Windows has it (10 1809+); else the classic way */
    struct { DWORD Flags; } ex = { 0x1 | 0x2 | 0x10 };   /* DELETE | POSIX_SEMANTICS | IGNORE_READONLY_ATTRIBUTE */
    if (!hfs_SetInfo(h, HFS_DISPOSITION_EX, &ex, sizeof ex)) {
        DWORD e = GetLastError();
        if (e == ERROR_DIR_NOT_EMPTY) { CloseHandle(h); return -VFS_ENOTEMPTY; }
        BOOLEAN del = TRUE;
        if (!hfs_SetInfo(h, HFS_DISPOSITION, &del, sizeof del)) {
            r = hfs_w32_err(GetLastError());
            CloseHandle(h);
            return r;
        }
    }
    CloseHandle(h);
    return 0;
}
int hfs_rename(HfsH d1, const char *n1, HfsH d2, const char *n2, int flags)
{
    HANDLE h;
    BY_HANDLE_FILE_INFORMATION b;
    int r = hfs_open_checked((HANDLE)d1, n1, DELETE, FILE_OPEN, 0, &h, &b, 1);
    if (r) return r;
    struct { BOOLEAN ReplaceIfExists; HANDLE RootDirectory; ULONG FileNameLength; WCHAR FileName[260]; } ri;
    memset(&ri, 0, sizeof ri);
    int wl = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, n2, (int)strlen(n2), ri.FileName, 259);
    if (wl <= 0) { CloseHandle(h); return -VFS_EINVAL; }
    ri.ReplaceIfExists = !(flags & HFS_RENAME_NOREPLACE);
    ri.RootDirectory = (HANDLE)d2;          /* the new name is one component in d2 */
    ri.FileNameLength = (ULONG)wl * 2;
    IO_STATUS_BLOCK io;
    LONG st = hfs_NtSetInformationFile(h, &io, &ri, (ULONG)sizeof ri, 10 /* FileRenameInformation */);
    CloseHandle(h);
    return st < 0 ? hfs_nt_err(st) : 0;
}
static LONGLONG hfs_unix_ft(int64_t s, uint32_t ns)
{
    if (s < -11644473600ll) return 1;               /* before 1601 */
    if (s > 900000000000ll) s = 900000000000ll;     /* far future: clamp instead of overflowing */
    return (LONGLONG)(s * 10000000ll + ns / 100 + 116444736000000000ll);
}
int hfs_setattr(HfsH dir, const char *name, HfsH f, const HfsSet *s)
{
    HANDLE h = (HANDLE)f;
    int own = 0, r = 0;
    BY_HANDLE_FILE_INFORMATION b;
    if (f == HFS_NONE) {
        ACCESS_MASK acc = FILE_WRITE_ATTRIBUTES | (s->size_set ? GENERIC_WRITE : 0);
        if ((r = hfs_open_checked((HANDLE)dir, name, acc, FILE_OPEN, 0, &h, &b, 0))) return r;
        own = 1;
    } else if ((r = hfs_info(h, &b))) return r;
    int isdir = (b.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (s->size_set) r = isdir ? -VFS_EISDIR : hfs_eof(h, s->size);
    if (!r && (s->mode_set || s->atime_set || s->mtime_set)) {
        HfsBasicInfo bi;
        memset(&bi, 0, sizeof bi);                  /* 0 = leave unchanged */
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        LONGLONG nowv = (LONGLONG)((uint64_t)now.dwHighDateTime << 32 | now.dwLowDateTime);
        if (s->atime_set) bi.LastAccessTime.QuadPart = s->atime_now ? nowv : hfs_unix_ft(s->atime, s->atime_ns);
        if (s->mtime_set) bi.LastWriteTime.QuadPart = s->mtime_now ? nowv : hfs_unix_ft(s->mtime, s->mtime_ns);
        if (s->mode_set && !isdir) {
            DWORD at = b.dwFileAttributes & ~(DWORD)FILE_ATTRIBUTE_NORMAL;
            if (s->mode & 0200) at &= ~(DWORD)FILE_ATTRIBUTE_READONLY; else at |= FILE_ATTRIBUTE_READONLY;
            bi.FileAttributes = at ? at : FILE_ATTRIBUTE_NORMAL;
        }
        if (!hfs_SetInfo(h, HFS_BASIC, &bi, sizeof bi)) r = hfs_w32_err(GetLastError());
    }
    if (own) CloseHandle(h);
    return r;
}
int hfs_statfs(HfsH root, HfsStatfs *s)
{
    struct { LARGE_INTEGER total, caller_avail, actual_avail; ULONG spc, bps; } fs;
    IO_STATUS_BLOCK io;
    LONG st = hfs_NtQueryVolumeInformationFile((HANDLE)root, &io, &fs, sizeof fs, 7 /* FileFsFullSizeInformation */);
    if (st < 0) {   /* older systems (and Wine): FileFsSizeInformation, no per-caller quota */
        struct { LARGE_INTEGER total, avail; ULONG spc, bps; } f3;
        st = hfs_NtQueryVolumeInformationFile((HANDLE)root, &io, &f3, sizeof f3, 3);
        if (st < 0) return hfs_nt_err(st);
        fs.total = f3.total; fs.caller_avail = fs.actual_avail = f3.avail; fs.spc = f3.spc; fs.bps = f3.bps;
    }
    uint64_t bs = (uint64_t)fs.spc * fs.bps;
    if (!bs || bs > 0x7FFFFFFF) bs = 4096;
    s->bsize = (uint32_t)bs;
    s->blocks = (uint64_t)fs.total.QuadPart; s->bfree = (uint64_t)fs.actual_avail.QuadPart;
    s->bavail = (uint64_t)fs.caller_avail.QuadPart;
    s->files = 1u << 24; s->ffree = 1u << 23;      /* NTFS has no fixed inode count */
    return 0;
}

struct HfsList {
    HANDLE h;
    int restart;
    DWORD at, n;                 /* position in buf, bytes in buf */
    uint64_t buf[8192];          /* 64 KB, 8-byte aligned: HfsIdBothDirInfo entries */
};
int hfs_list_open(HfsH dir, HfsList **l)
{
    HfsList *x = (HfsList *)malloc(sizeof *x);
    if (!x) return -VFS_ENOMEM;
    int r = hfs_nt_open((HANDLE)dir, NULL, FILE_LIST_DIRECTORY, FILE_OPEN, FILE_DIRECTORY_FILE, &x->h);
    if (r) { free(x); return r; }
    x->restart = 1; x->at = x->n = 0;
    *l = x;
    return 0;
}
int hfs_list_next(HfsList *l, char name[256], uint32_t *type, uint64_t *ino)
{
    for (;;) {
        if (l->at >= l->n) {
            if (!hfs_GetInfoEx(l->h, l->restart ? HFS_IDBOTHDIR_RESTART : HFS_IDBOTHDIR, l->buf, (DWORD)sizeof l->buf)) {
                DWORD e = GetLastError();
                return e == ERROR_NO_MORE_FILES ? 0 : hfs_w32_err(e);
            }
            l->restart = 0; l->at = 0; l->n = (DWORD)sizeof l->buf;
        }
        const uint8_t *p = (const uint8_t *)l->buf + l->at;
        if (l->n - l->at < sizeof(HfsIdBothDirInfo)) { l->at = l->n; continue; }
        HfsIdBothDirInfo e;
        memcpy(&e, p, sizeof e);
        DWORD fnl = e.FileNameLength, base = (DWORD)offsetof(HfsIdBothDirInfo, FileName);
        DWORD next = e.NextEntryOffset;
        l->at = next ? (next > l->n - l->at ? l->n : l->at + next) : l->n;
        if (fnl > l->n - (DWORD)(p - (const uint8_t *)l->buf) - base || fnl / 2 > 255 || (fnl & 1)) continue;
        int k = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, (LPCWCH)(p + base), (int)(fnl / 2), name, 255, NULL, NULL);
        if (k <= 0) continue;                       /* not valid UTF-16, or longer than 255 bytes */
        name[k] = 0;
        if (!vfs_name_ok(name, (size_t)k)) continue;  /* ".", "..", and names the guest could not use */
        *ino = (uint64_t)e.FileId.QuadPart;
        *type = ((e.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(e.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                ? VFS_S_IFDIR : VFS_S_IFREG;
        return 1;
    }
}
void hfs_list_rewind(HfsList *l) { l->restart = 1; l->at = l->n = 0; }
void hfs_list_close(HfsList *l) { CloseHandle(l->h); free(l); }
