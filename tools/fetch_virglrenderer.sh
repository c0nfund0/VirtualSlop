#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds virglrenderer (MIT) where the Makefile looks for it:
#   build/third_party/virglrenderer/{include,lib}        the Linux build
#   build/third_party/mingw-virgl/{include,lib}          the MinGW vslop.exe
# from the upstream release pinned in tools/third_party.lock (version, URL,
# SHA-256; a download whose hash differs is refused). The public header is
# always installed (host_gpu3d.c compiles against it); the library is built by
# tools/build_mingw_virgl.sh (meson + ninja) for the Windows vslop.exe only.
# Without the library vslop builds as before and -gpu3d on has no effect (the
# device offers no 3D capset; fail closed).
#
# Only the public headers are installed here: the Linux/KVM build stays
# without the library (fail closed, no 3D capset). The MinGW cross build
# for the Windows vslop.exe is tools/build_mingw_virgl.sh (meson + ninja);
# at run time virglrenderer loads the host's vulkan-1.dll itself, so no
# Vulkan SDK is needed. To move to a new version, delete
# build/third_party/{virglrenderer,mingw-virgl} first and update
# tools/third_party.lock in its own commit.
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

rm -rf "$W"
echo "virglrenderer $VER: headers in build/third_party/virglrenderer/include and build/third_party/mingw-virgl/include."
echo "No library is built here (Linux/KVM stays fail-closed, no 3D capset)."
echo "For the Windows vslop.exe: ./tools/build_mingw_virgl.sh (needs meson + ninja),"
echo "then make build/vslop.exe links it from build/third_party/mingw-virgl."
