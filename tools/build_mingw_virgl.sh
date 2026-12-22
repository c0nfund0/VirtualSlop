#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Cross-compiles libepoxy and virglrenderer (both MIT) for Windows with
# MinGW-w64, static, into build/third_party/mingw-virgl/ (include/, lib/),
# where the Makefile looks for them to give build/vslop.exe the 3D GPU
# (-gpu3d: the guest's Venus/Vulkan stream rendered on the host GPU).
# Needs x86_64-w64-mingw32-gcc, pkg-config, python3, meson and ninja
# (apt: meson ninja-build; or: python3 -m pip install --user meson ninja).
# Versions, URLs and SHA-256 hashes are pinned in tools/third_party.lock; a
# download whose hash differs is refused. virglrenderer loads the host's
# vulkan-1.dll itself at run time (vulkan-dload), so no Vulkan SDK is
# needed. Run from anywhere; takes a few minutes. To move to a new
# version, delete build/third_party/mingw-virgl first.
#
# virglrenderer 1.3.0 is written for Linux; the few Windows gaps are filled
# by small shims and sed patches applied to the extracted tree below (each
# patch is verified to have applied; anything else fails the build):
#   - a compat include dir (sys/mman.h -> mman_win32.h, sys/ioccom.h,
#     sys/resource.h, sys/wait.h, sys/socket.h, sys/uio.h, dlfcn.h, poll.h,
#     and a force-included compat.h with getenv_s/getpagesize/setpriority/
#     fork/kill stubs) and -D_WIN32_WINNT=0x0601 for the C11 threads_win32.h
#   - src/venus/vkr_ring.c: thrd_current() is #if 0'd out in mesa's
#     threads_win32.h, so compare thread IDs directly
#   - src/proxy/proxy_socket.c: winsock's getsockopt takes char */int *
#   - the standalone render server (server/) is not built: vslop embeds
#     libvirglrenderer in-process (render-server-worker=thread)
#   - src/mesa/util/anon_file_win32.c (written below) provides
#     os_create_anonymous_file, which mesa skips on Windows
set -e
cd "$(dirname "$0")/.."
P=$(pwd)/build/third_party/mingw-virgl
W=$(pwd)/build/third_party/mingw-virgl-src
LOCK=$(pwd)/tools/third_party.lock
mkdir -p "$P" "$W"
J=$(nproc 2>/dev/null || echo 4)

lock() { awk -v n="$1" -v f="$2" '$1 == n { print $f }' "$LOCK"; }
fetch() {   # NAME FILE: download NAME's pinned URL to FILE, check its hash
    curl -fsSL --retry 4 --retry-all-errors --connect-timeout 30 -o "$2" "$(lock "$1" 4)"
    echo "$(lock "$1" 3)  $2" | sha256sum -c - >/dev/null ||
        { echo "$1: SHA-256 of the download does not match $LOCK; refused" >&2; rm -f "$2"; exit 1; }
}

VIRGL_VER=$(lock virglrenderer 2)
EPOXY_VER=$(lock libepoxy 2)
[ -n "$VIRGL_VER" ] && [ -n "$EPOXY_VER" ] ||
    { echo "no virglrenderer/libepoxy lines in $LOCK" >&2; exit 1; }

command -v meson >/dev/null 2>&1 || { echo "needs meson (apt: meson; or pip install meson)" >&2; exit 1; }
command -v ninja >/dev/null 2>&1 || { echo "needs ninja (apt: ninja-build; or pip install ninja)" >&2; exit 1; }
command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || { echo "needs mingw-w64 (apt: mingw-w64)" >&2; exit 1; }

if [ -e "$P/lib/libvirglrenderer.a" ] && [ -e "$P/include/virglrenderer.h" ]; then
    echo "virglrenderer $VIRGL_VER + libepoxy $EPOXY_VER for MinGW are already in $P"
    exit 0
fi
rm -rf "$P" "$W"
mkdir -p "$P" "$W"

# --- fetch and verify both pinned sources
mkdir -p "$W/dl"
fetch virglrenderer "$W/dl/virglrenderer.tar.gz"
fetch libepoxy "$W/dl/libepoxy.tar.gz"
tar xzf "$W/dl/virglrenderer.tar.gz" -C "$W"
tar xzf "$W/dl/libepoxy.tar.gz" -C "$W"
VIRGL_SRC=$(echo "$W"/virglrenderer-*/)
EPOXY_SRC=$(echo "$W"/libepoxy-*/)

# --- the meson cross file
cat >"$W/mingw-cross.ini" <<'EOF'
[host_machine]
system = 'windows'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'

[binaries]
c = 'x86_64-w64-mingw32-gcc'
cpp = 'x86_64-w64-mingw32-g++'
ar = 'x86_64-w64-mingw32-ar'
strip = 'x86_64-w64-mingw32-strip'
rc = 'x86_64-w64-mingw32-windres'
pkg-config = 'pkg-config'
EOF

# --- the Windows compat shims for virglrenderer (see the header comment)
C="$W/compat"
mkdir -p "$C/sys"
cat >"$C/sys/mman.h" <<'EOF'
#pragma once
/* Windows shim: virglrenderer's own mman_win32 (found via -Isrc) */
#include "mman_win32.h"
EOF
cat >"$C/sys/ioccom.h" <<'EOF'
#pragma once
/* Linux asm-generic ioctl macros, for the vendored drm.h's BSD branch */
#include <stdint.h>
#define _IOC_NRBITS 8
#define _IOC_TYPEBITS 8
#define _IOC_SIZEBITS 14
#define _IOC_DIRBITS 2
#define _IOC_NRMASK ((1 << _IOC_NRBITS) - 1)
#define _IOC_TYPEMASK ((1 << _IOC_TYPEBITS) - 1)
#define _IOC_SIZEMASK ((1 << _IOC_SIZEBITS) - 1)
#define _IOC_DIRMASK ((1 << _IOC_DIRBITS) - 1)
#define _IOC_NRSHIFT 0
#define _IOC_TYPESHIFT (_IOC_NRSHIFT + _IOC_NRBITS)
#define _IOC_SIZESHIFT (_IOC_TYPESHIFT + _IOC_TYPEBITS)
#define _IOC_DIRSHIFT (_IOC_SIZESHIFT + _IOC_SIZEBITS)
#define _IOC_NONE 0U
#define _IOC_WRITE 1U
#define _IOC_READ 2U
#define _IOC(dir, type, nr, size) \
    (((dir) << _IOC_DIRSHIFT) | ((type) << _IOC_TYPESHIFT) | \
     ((nr) << _IOC_NRSHIFT) | ((size) << _IOC_SIZESHIFT))
#define _IO(type, nr) _IOC(_IOC_NONE, (type), (nr), 0)
#define _IOR(type, nr, size) _IOC(_IOC_READ, (type), (nr), sizeof(size))
#define _IOW(type, nr, size) _IOC(_IOC_WRITE, (type), (nr), sizeof(size))
#define _IOWR(type, nr, size) _IOC(_IOC_READ | _IOC_WRITE, (type), (nr), sizeof(size))
EOF
cat >"$C/sys/resource.h" <<'EOF'
#pragma once
/* minimal: vkr_ring.c only reads limits via getrlimit */
#include <stdint.h>
struct rlimit { uint64_t rlim_cur, rlim_max; };
#define RLIMIT_NOFILE 7
static inline int getrlimit(int res, struct rlimit *r)
{
    (void)res;
    r->rlim_cur = 1024;
    r->rlim_max = 1024;
    return 0;
}
EOF
cat >"$C/sys/wait.h" <<'EOF'
#pragma once
/* worker=thread build: the process-worker calls are compiled out */
#include <sys/types.h>
#define WIFEXITED(s) (1)
#define WEXITSTATUS(s) (0)
#define WIFSIGNALED(s) (0)
typedef int siginfo_t;
#define P_PID 1
#define WEXITED 4
static inline pid_t waitpid(pid_t pid, int *status, int options)
{
    (void)pid; (void)status; (void)options;
    return -1;
}
static inline int waitid(int idtype, pid_t id, siginfo_t *info, int options)
{
    (void)idtype; (void)id; (void)info; (void)options;
    return 0;
}
EOF
cat >"$C/sys/uio.h" <<'EOF'
#pragma once
#include <stddef.h>
struct iovec { void *iov_base; size_t iov_len; };
EOF
cat >"$C/sys/socket.h" <<'EOF'
#pragma once
/* winsock2 sockets; plus the Unix bits virglrenderer's proxy code compiles
 * against (fd passing, seqpacket) as stubs - the render server is not used
 * on Windows, these only have to compile and link */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <sys/uio.h>
#include <errno.h>

#ifndef SCM_RIGHTS
#define SCM_RIGHTS 1
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0x4000
#endif
#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0x40000000
#endif
#ifndef MSG_TRUNC
#define MSG_TRUNC 0x20
#endif
#ifndef MSG_CTRUNC
#define MSG_CTRUNC 0x08
#endif

struct msghdr {
    void *msg_name; int msg_namelen;
    struct iovec *msg_iov; int msg_iovlen;
    void *msg_control; size_t msg_controllen;
    int msg_flags;
};
struct cmsghdr { size_t cmsg_len; int cmsg_level; int cmsg_type; };

#ifndef CMSG_ALIGN
#define CMSG_ALIGN(len) (((len) + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1))
#endif
#ifndef CMSG_SPACE
#define CMSG_SPACE(len) (CMSG_ALIGN(sizeof(struct cmsghdr)) + CMSG_ALIGN(len))
#endif
#ifndef CMSG_LEN
#define CMSG_LEN(len) (CMSG_ALIGN(sizeof(struct cmsghdr)) + (len))
#endif
#ifndef CMSG_FIRSTHDR
#define CMSG_FIRSTHDR(msg) \
    ((msg)->msg_controllen >= sizeof(struct cmsghdr) ? (struct cmsghdr *)(msg)->msg_control : (struct cmsghdr *)0)
#endif
#ifndef CMSG_NXTHDR
#define CMSG_NXTHDR(msg, cmsg) \
    (((char *)(cmsg) + CMSG_ALIGN((cmsg)->cmsg_len) + sizeof(struct cmsghdr)) <= \
     ((char *)(msg)->msg_control + (msg)->msg_controllen) && (cmsg)->cmsg_len >= sizeof(struct cmsghdr) ? \
     (struct cmsghdr *)((char *)(cmsg) + CMSG_ALIGN((cmsg)->cmsg_len)) : (struct cmsghdr *)0)
#endif
/* wincrypt.h defines CMSG_DATA as 1 */
#undef CMSG_DATA
#define CMSG_DATA(cmsg) ((unsigned char *)(cmsg) + CMSG_ALIGN(sizeof(struct cmsghdr)))

static inline long recvmsg(int fd, struct msghdr *msg, int flags)
{
    (void)fd; (void)msg; (void)flags; errno = ENOSYS; return -1;
}
static inline long sendmsg(int fd, const struct msghdr *msg, int flags)
{
    (void)fd; (void)msg; (void)flags; errno = ENOSYS; return -1;
}

/* no AF_UNIX socketpair on Windows; only the process render-server worker
 * uses it, and that worker is not built (worker=thread) */
static inline int socketpair(int domain, int type, int protocol, int sv[2])
{
    (void)domain; (void)type; (void)protocol;
    sv[0] = sv[1] = -1;
    errno = ENOSYS;
    return -1;
}
EOF
cat >"$C/dlfcn.h" <<'EOF'
#pragma once
/* dlfcn shim over the Win32 loader; "libvulkan.so*" maps to vulkan-1.dll */
#include <windows.h>
#include <string.h>
#include <stdlib.h>
#define RTLD_NOW 0
#define RTLD_LOCAL 0
static inline void *dlopen(const char *name, int flags)
{
    wchar_t w[256];
    (void)flags;
    if (!name) return (void *)GetModuleHandleW(NULL);
    if (!strncmp(name, "libvulkan", 9)) return (void *)LoadLibraryW(L"vulkan-1.dll");
    mbstowcs(w, name, sizeof w / sizeof w[0]);
    return (void *)LoadLibraryW(w);
}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
static inline void *dlsym(void *h, const char *sym)
{
    return (void *)GetProcAddress((HMODULE)h, sym);
}
#pragma GCC diagnostic pop
static inline int dlclose(void *h)
{
    return FreeLibrary((HMODULE)h) ? 0 : 1;
}
static inline const char *dlerror(void)
{
    static char b[256];
    DWORD e = GetLastError();
    if (!e) return NULL;
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   NULL, e, 0, b, sizeof b, NULL);
    return b;
}
EOF
cat >"$C/poll.h" <<'EOF'
#pragma once
/* mingw-w64's winsock2.h already has struct pollfd, POLLIN and WSAPoll */
#include <winsock2.h>
#define poll WSAPoll
EOF
cat >"$C/compat.h" <<'EOF'
#pragma once
/* force-included into every virglrenderer object (-include): the few libc
 * bits mingw-w64's msvcrt headers do not declare */
#include <stdlib.h>
#include <string.h>

/* vrend_debug.c reads an env var with it; renamed to avoid clashing with
 * UCRT's declaration */
static inline int compat_getenv_s(size_t *needed, char *buf, size_t bufsz, const char *name)
{
    const char *v = getenv(name);
    size_t n = v ? strlen(v) + 1 : 0;
    if (needed) *needed = n;
    if (!buf || bufsz == 0) return 0;
    if (!v) { buf[0] = 0; return 0; }
    if (n > bufsz) return 1;
    memcpy(buf, v, n);
    return 0;
}
#define getenv_s compat_getenv_s

/* mingw has no getpagesize(); virglrenderer only needs the host page size */
#define getpagesize() 4096

/* no thread priorities on Windows; the render thread just runs */
#define setpriority(which, who, prio) 0

/* the process render-server worker is not built (worker=thread) */
#define SIGKILL 9
#define kill(pid, sig) ((void)0)
#define fork() (-1)
#define setpgid(pid, pgid) ((void)0)
EOF

# --- mesa's os_create_anonymous_file, which it skips on Windows
cat >"$VIRGL_SRC"src/mesa/util/anon_file_win32.c <<'EOF'
/* Windows os_create_anonymous_file for the embedded (in-process) build:
 * a temporary file with DELETE_ON_CLOSE, sized, returned as an fd that
 * mman_win32's mmap() can map (it uses _get_osfhandle + CreateFileMapping) */
#include "anon_file.h"

#include <io.h>
#include <fcntl.h>
#include <stdlib.h>
#include <windows.h>

int
os_create_anonymous_file(off_t size, const char *debug_name)
{
    wchar_t dir[MAX_PATH], name[MAX_PATH];
    HANDLE h;
    LARGE_INTEGER sz;
    int fd;
    (void)debug_name;

    if (!GetTempPathW(MAX_PATH, dir))
        return -1;
    if (!GetTempFileNameW(dir, L"vgr", 0, name))
        return -1;
    h = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                    FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    sz.QuadPart = size;
    if (!SetFilePointerEx(h, sz, NULL, FILE_BEGIN) || !SetEndOfFile(h)) {
        CloseHandle(h);
        return -1;
    }
    fd = _open_osfhandle((intptr_t)h, _O_RDWR | _O_BINARY);
    if (fd < 0) {
        CloseHandle(h);
        return -1;
    }
    return fd;
}
EOF

# --- the four sed patches (each verified to have applied)
# 1. do not build the standalone render server: vslop embeds the library
sed -i 's/^subdir(.server.)$/# subdir("server") - not built: vslop embeds libvirglrenderer in-process/' "$VIRGL_SRC"meson.build
grep -q '# subdir("server")' "$VIRGL_SRC"meson.build ||
    { echo "patch 1 (skip the render server) did not apply" >&2; exit 1; }
# 2. mesa: build our anon_file_win32.c instead of skipping anon_file.c
python3 - "$VIRGL_SRC"src/mesa/meson.build <<'EOF'
import sys
p = sys.argv[1]
s = open(p).read()
old = "if not with_host_windows\n   files_mesa += files('util/anon_file.c')\nendif"
new = ("if not with_host_windows\n   files_mesa += files('util/anon_file.c')\n"
       "else\n   files_mesa += files('util/anon_file_win32.c')  # written by tools/build_mingw_virgl.sh\nendif")
assert old in s, "patch 2 anchor not found"
open(p, "w").write(s.replace(old, new))
EOF
# 3. winsock's getsockopt takes char */int *, the code passes socklen_t*/int*
sed -i 's/   socklen_t len = sizeof(type);/   int len = sizeof(type); \/* Windows getsockopt takes int *\//' "$VIRGL_SRC"src/proxy/proxy_socket.c
sed -i 's/getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len)/getsockopt(fd, SOL_SOCKET, SO_TYPE, (char *)\&type, \&len)/' "$VIRGL_SRC"src/proxy/proxy_socket.c
grep -q '(char \*)&type, &len)' "$VIRGL_SRC"src/proxy/proxy_socket.c ||
    { echo "patch 3 (getsockopt) did not apply" >&2; exit 1; }
# 4. thrd_current() is #if 0'd out in mesa's threads_win32.h: compare IDs
sed -i 's/thrd_equal(ring->thread, thrd_current())/(GetThreadId(ring->thread) == GetCurrentThreadId())/' "$VIRGL_SRC"src/venus/vkr_ring.c
grep -q 'GetThreadId(ring->thread) == GetCurrentThreadId()' "$VIRGL_SRC"src/venus/vkr_ring.c ||
    { echo "patch 4 (thrd_current) did not apply" >&2; exit 1; }

# 5. libepoxy's Windows per-thread dispatch tables are set up in its DllMain
#    (TlsAlloc), which never runs when it is linked statically into an .exe:
#    the first wglMakeCurrent then copies its table to NULL (vslop 0.4.3's
#    first Windows test). Rename it; src/host/host_gpu3d.c calls it on the
#    renderer's thread, the only one that calls OpenGL.
sed -i 's/^DllMain(HINSTANCE dll, DWORD reason, LPVOID reserved)/epoxy_static_attach(HINSTANCE dll, DWORD reason, LPVOID reserved)/' "$EPOXY_SRC"src/dispatch_wgl.c
[ "$(grep -c '^epoxy_static_attach(HINSTANCE dll, DWORD reason, LPVOID reserved)' "$EPOXY_SRC"src/dispatch_wgl.c)" = 2 ] ||
    { echo "patch 5 (epoxy DllMain) did not apply" >&2; exit 1; }

# --- libepoxy first (virglrenderer's meson requires epoxy >= 1.5.4 via pkg-config)
PKG_CONFIG_LIBDIR="$P/lib/pkgconfig" \
    meson setup "$W/build-epoxy" "$EPOXY_SRC" --cross-file "$W/mingw-cross.ini" \
        --prefix="$P" -Ddefault_library=static -Dx11=false -Dglx=no -Degl=no \
        -Dtests=false -Ddocs=false >/dev/null
meson compile -C "$W/build-epoxy" >/dev/null
meson install -C "$W/build-epoxy" >/dev/null

# --- virglrenderer: its OpenGL renderer (vrend) with no window system of its
# own - vslop hands it WGL contexts (src/host/host_gpu3d.c). No Venus: in
# 1.3.0 Venus runs only in the separate render server (0.4.3, 2026-12-22).
PKG_CONFIG_LIBDIR="$P/lib/pkgconfig" \
    meson setup "$W/build-virgl" "$VIRGL_SRC" --cross-file "$W/mingw-cross.ini" \
        --prefix="$P" -Dvenus=false -Dplatforms=[] \
        -Dtests=false -Dfuzzer=false -Dvideo=false -Dtracing=none \
        -Ddefault_library=static \
        -Dc_args="-D_WIN32_WINNT=0x0601 -I$C -include $C/compat.h" >/dev/null
meson compile -C "$W/build-virgl" >/dev/null
meson install -C "$W/build-virgl" >/dev/null

# the Makefile looks for include/virglrenderer.h and lib/libvirglrenderer.a;
# libvirgl.a (the internal static lib) is linked beside it, and the public
# headers also sit flat in include/
cp "$P"/include/virgl/virglrenderer.h "$P"/include/virgl/virgl-version.h "$P/include/"
cp "$W"/build-virgl/src/libvirgl.a "$P/lib/"

rm -rf "$W"
printf 'virglrenderer %s\nlibepoxy %s\n' "$VIRGL_VER" "$EPOXY_VER" >"$P/VERSIONS"
echo "virglrenderer $VIRGL_VER and libepoxy $EPOXY_VER for MinGW are in $P"
echo "build/vslop.exe now links them: make build/vslop.exe (MINGW_VIRGL_DIR=$P)"
