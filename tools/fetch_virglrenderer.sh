#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds virglrenderer (MIT) where the Makefile looks for it:
#   build/third_party/virglrenderer/{include,lib}        the Linux build
#   build/third_party/mingw-virgl/{include,lib}          the MinGW vslop.exe
# from the upstream release pinned in tools/third_party.lock (version, URL,
# SHA-256; a download whose hash differs is refused). The public header is
# always installed (host_gpu3d.c compiles against it); the static library
# needs meson + ninja. Without the library vslop builds as before and -gpu3d on
# has no effect (the device offers no 3D capset; fail closed).
#
# Linux:   meson setup -Dvenus=true -Dvirgl=false -Dtests=false ...
# Windows: cross-build with meson's mingw cross file (virglrenderer 1.3.0
#          has win32 sources: mman_win32.c, ...); at run time it loads the
#          host's vulkan-1.dll itself, so no SDK is needed.
# To move to a new version, delete build/third_party/{virglrenderer,mingw-virgl}
# first and update tools/third_party.lock in its own commit.
set -e
cd "$(dirname "$0")/.."
LOCK=$(pwd)/tools/third_party.lock

lock() { awk -v n="$1" -v f="$2" '$1 == n { print $f }' "$LOCK"; }
VER=$(lock virglrenderer 2)
URL=$(lock virglrenderer 4)
SHA=$(lock virglrenderer 3)
[ -n "$VER" ] || { echo "no virglrenderer line in $LOCK" >&2; exit 1; }

W=$(pwd)/build/third_party/virglrenderer-src
rm -rf "$W"
mkdir -p "$W"
curl -fsSL -o "$W/virglrenderer.tar.gz" "$URL"
echo "$SHA  $W/virglrenderer.tar.gz" | sha256sum -c - ||
    { rm -rf "$W"; echo "SHA-256 mismatch for virglrenderer $VER (expected $SHA); refusing" >&2; exit 1; }
tar xzf "$W/virglrenderer.tar.gz" -C "$W"
SRC=$(echo "$W"/virglrenderer-*/)

install_headers() {   # $1 = dest dir
    mkdir -p "$1/include" "$1/lib"
    cp "$SRC"src/virglrenderer.h "$1/include/"
}

install_headers build/third_party/virglrenderer
install_headers build/third_party/mingw-virgl

if command -v meson >/dev/null 2>&1 && command -v ninja >/dev/null 2>&1; then
    J=$(nproc 2>/dev/null || echo 4)
    # Linux: Venus only (Vulkan on the host), no GL/EGL backend needed.
    meson setup "$W/build-linux" "$SRC" -Dvenus=true -Dvirgl=false -Dtests=false \
        -Ddefault_library=static -Dprefix="$(pwd)/build/third_party/virglrenderer" >/dev/null
    meson compile -C "$W/build-linux" >/dev/null
    cp "$W"/build-linux/src/libvirglrenderer.a build/third_party/virglrenderer/lib/
    # MinGW cross build for vslop.exe (needs a mingw cross file; see
    # docs/ROADMAP.md Stage D item 4 for the meson invocation to use here).
    echo "virglrenderer $VER: headers in build/third_party/virglrenderer/include; library built for Linux."
    echo "For the Windows vslop.exe: cross-build with meson into build/third_party/mingw-virgl (see this script's comment)."
else
    echo "virglrenderer $VER: headers installed (build/third_party/*/include);"
    echo "no meson/ninja: the library is not built, so vslop builds without 3D (-gpu3d on has no effect)."
fi
