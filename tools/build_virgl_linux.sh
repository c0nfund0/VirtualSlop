#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds virglrenderer (MIT) for the Linux/KVM build/vslop, static, into
# build/third_party/virglrenderer/ (include/, lib/), where the Makefile
# looks for it to give -gpu3d its host renderer (src/host/host_gpu3d.c).
# The release Linux build does not link it; this is for running and testing
# 3D on Linux (llvmpipe on the CPU works when there is no GPU).
#
# Its OpenGL renderer only, with no window system of its own: vslop hands it
# surfaceless EGL contexts. No Venus (in 1.3.0 Venus runs only in the
# separate render server). The same configuration as the MinGW build
# (tools/build_mingw_virgl.sh) apart from the cross compiler.
#
# Needs a C compiler, pkg-config, libepoxy's development files (apt:
# libepoxy-dev) and meson, ninja and PyYAML (apt: meson ninja-build
# python3-yaml; or in a venv: pip install meson ninja pyyaml). The version,
# URL and SHA-256 are pinned in tools/third_party.lock; a download whose
# hash differs is refused. To move to a new version, delete
# build/third_party/virglrenderer first.
set -e
cd "$(dirname "$0")/.."
P=$(pwd)/build/third_party/virglrenderer
W=$(pwd)/build/third_party/virglrenderer-lnx-src
LOCK=$(pwd)/tools/third_party.lock
command -v meson >/dev/null 2>&1 || { echo "needs meson (apt: meson; or pip install meson)" >&2; exit 1; }
command -v ninja >/dev/null 2>&1 || { echo "needs ninja (apt: ninja-build; or pip install ninja)" >&2; exit 1; }
pkg-config --exists epoxy || { echo "needs libepoxy's development files (apt: libepoxy-dev)" >&2; exit 1; }

lock() { awk -v n="$1" -v f="$2" '$1 == n { print $f }' "$LOCK"; }
VER=$(lock virglrenderer 2)
[ -n "$VER" ] || { echo "no virglrenderer line in $LOCK" >&2; exit 1; }
rm -rf "$W"
mkdir -p "$W" "$P/include" "$P/lib"
curl -fsSL --retry 4 --retry-all-errors --connect-timeout 30 -o "$W/v.tar.gz" "$(lock virglrenderer 4)"
echo "$(lock virglrenderer 3)  $W/v.tar.gz" | sha256sum -c - >/dev/null ||
    { rm -rf "$W"; echo "SHA-256 mismatch for virglrenderer $VER; refusing" >&2; exit 1; }
tar xzf "$W/v.tar.gz" -C "$W"
SRC=$(echo "$W"/virglrenderer-*/)

meson setup "$W/build" "$SRC" --prefix="$W/inst" -Dvenus=false -Dplatforms=[] \
    -Dtests=false -Dfuzzer=false -Dvideo=false -Dtracing=none \
    -Ddefault_library=static -Dbuildtype=release >/dev/null
meson compile -C "$W/build" >/dev/null

# the Makefile looks for include/virglrenderer.h and lib/libvirglrenderer.a,
# with the internal libvirgl.a beside it
cp "$SRC"src/virglrenderer.h "$W"/build/src/virgl-version.h "$P/include/"
cp "$W"/build/src/libvirglrenderer.a "$W"/build/src/libvirgl.a "$P/lib/"
rm -rf "$W"
echo "virglrenderer $VER is in $P; build/vslop links it: make build/vslop (then -gpu3d on)"
