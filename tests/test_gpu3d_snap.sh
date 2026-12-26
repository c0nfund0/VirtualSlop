#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_virtio_gpu.* src/dev/vgpu_replay.* src/host/host_gpu3d.* src/core/vslop_snap_dev.* tools/patch_virgl.py
# A live snapshot with 3D state on a real virglrenderer (tests/test_gpu3d_snap.c):
# draw, snapshot, change the state, load, draw again - the same picture.
# Then an integer select of two constants (tools/patch_virgl.py patch 1): the
# picture and the GLSL virglrenderer hands the driver (VSLOP_GPU3D_SHADERS).
# Needs the Linux virglrenderer build (VIRGL_DIR, as the Makefile; built by
# tools/build_virgl_linux.sh) and OpenGL 3.3 through EGL (llvmpipe will do);
# skips without them.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
VIRGL_DIR=${VIRGL_DIR:-build/third_party/virglrenderer}
if [ ! -s "$VIRGL_DIR/lib/libvirglrenderer.a" ] || [ ! -s "$VIRGL_DIR/include/virglrenderer.h" ]; then
    echo "SKIP: 3D snapshots on a real renderer (no virglrenderer in $VIRGL_DIR: tools/build_virgl_linux.sh)"; exit 0
fi
if ! echo 'int main(void){return 0;}' | cc -x c -o /dev/null - -lepoxy 2>/dev/null; then
    echo "SKIP: 3D snapshots on a real renderer (no libepoxy)"; exit 0
fi
B=build/gpu3d-snap-test
mkdir -p $B
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -DGPU3D_VIRGL -I"$VIRGL_DIR/include" -Isrc \
    -o $B/test_gpu3d_snap tests/test_gpu3d_snap.c $MACHINE_SRCS $CTL_SRCS $HOST_POSIX src/host/host_gpu3d.c \
    "$VIRGL_DIR/lib/libvirglrenderer.a" $(ls "$VIRGL_DIR/lib/libvirgl.a" 2>/dev/null) -lepoxy -ldl -lpthread -lm
rc=0
rm -f $B/shaders.txt
(cd $B && VSLOP_GPU3D_SHADERS=shaders.txt ./test_gpu3d_snap >log 2>&1) || rc=$?   # the test reads ./shaders.txt
if [ $rc = 77 ]; then cat $B/log; exit 0; fi
if [ $rc != 0 ]; then cat $B/log; echo "FAIL: 3D snapshots on a real renderer"; exit 1; fi
grep '^PASS' $B/log
echo "PASS: 3D snapshots on a real renderer (virglrenderer): saved, changed, loaded, the same picture"
