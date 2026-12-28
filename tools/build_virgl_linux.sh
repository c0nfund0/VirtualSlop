#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds virglrenderer (MIT) for the Linux/KVM build/vslop, static, into
# build/third_party/virglrenderer/ (include/, lib/), where the Makefile
# looks for it to give -gpu3d its host renderer (src/host/host_gpu3d.c).
# The release Linux build does not link it; this is for running and testing
# 3D on Linux (llvmpipe on the CPU works when there is no GPU).
#
# Its OpenGL renderer, with no window system of its own: vslop hands it
# surfaceless EGL contexts; and Venus (Vulkan, for -gpu3d venus). In 1.3.0
# Venus runs only in virglrenderer's render server, a separate program it
# forks and execs; vslop runs that server as a thread of its own instead
# (src/host/host_gpu3d.c, GPU3D_VENUS): the server's code, without its
# main(), goes into lib/libvirgl_render_server.a, built with
# render-server-worker=thread so its Venus contexts are threads too. The
# Vulkan driver is loaded at run time (libvulkan.so.1), so no Vulkan
# development files are needed. NOVENUS=1: the OpenGL renderer only, as the
# MinGW build (tools/build_mingw_virgl.sh) is.
#
# Needs a C compiler, pkg-config, libepoxy's development files (apt:
# libepoxy-dev) and meson, ninja and PyYAML (apt: meson ninja-build
# python3-yaml; or in a venv: pip install meson ninja pyyaml) and git. The
# version and commit are pinned in tools/third_party.lock; tools/fetch_pinned.sh
# refuses anything else. To move to a new version, delete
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
SRC=$(tools/fetch_pinned.sh virglrenderer "$W")/
# vslop's fixes to its source (each verified to apply): tools/patch_virgl.py
python3 tools/patch_virgl.py "$SRC"

VENUS="-Dvenus=true -Drender-server-worker=thread"
[ -n "$NOVENUS" ] && VENUS=-Dvenus=false
meson setup "$W/build" "$SRC" --prefix="$W/inst" $VENUS -Dplatforms=[] \
    -Dtests=false -Dfuzzer=false -Dvideo=false -Dtracing=none \
    -Ddefault_library=static -Dbuildtype=release >/dev/null
meson compile -C "$W/build" ${JOBS:+-j $JOBS} >/dev/null   # JOBS=N: at most N at once

# the Makefile looks for include/virglrenderer.h and lib/libvirglrenderer.a,
# with the internal libvirgl.a beside it, and lib/libvirgl_render_server.a
# for Venus (the server's objects but main.c's)
rm -f "$P/lib/libvirgl_render_server.a"
cp "$SRC"src/virglrenderer.h "$W"/build/src/virgl-version.h "$P/include/"
cp "$W"/build/src/libvirglrenderer.a "$W"/build/src/libvirgl.a "$P/lib/"
if [ -z "$NOVENUS" ]; then
    O=$(ls "$W"/build/server/virgl_render_server.p/*.o | grep -v '/main\.c\.o$')
    [ -n "$O" ] || { echo "no render server objects in $W/build/server" >&2; exit 1; }
    ar rcs "$P/lib/libvirgl_render_server.a" $O
fi
rm -rf "$W"
echo "virglrenderer $VER is in $P; build/vslop links it: make build/vslop (then -gpu3d on)"
