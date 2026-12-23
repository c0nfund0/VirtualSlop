#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_virtio_gpu.* src/dev/vgpu_replay.* src/host/host_gpu3d.* src/core/vslop_snap*
# Live snapshots with 3D state (VGP1) and a real Linux guest on KVM:
# Alpine's "virt" kernel with Linux's virtio_gpu driver, -vga virtio
# -gpu3d on, and tests/gpu3d_guest.c - a 3D client through the driver's
# DRM ioctls (Mesa's virgl stream, no Mesa in the guest) that shows a 3D
# render target on the screen and redraws it every 100 ms with no state
# sent again. tests/test_gpu3d_snap_linux.py: picture A, snapshot, change
# the state (another picture), load: the guest keeps drawing - picture A
# again - and its frame counter runs on.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3, a static
# libc, build/test-alpine.iso and a vslop with virglrenderer (VIRGL_DIR)
# on OpenGL 3.3 (llvmpipe will do). Skips without them.
set -e
cd "$(dirname "$0")/.."
ISO=${VSLOP_TEST_ISO:-build/test-alpine.iso}
BB=$(command -v busybox || true)
if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ] || [ ! -s "$ISO" ] || [ -z "$BB" ] || ! command -v bsdtar >/dev/null ||
   ! command -v unsquashfs >/dev/null || ! command -v python3 >/dev/null; then
    echo "SKIP: 3D snapshots under Linux (needs /dev/kvm, $ISO, busybox-static, bsdtar, unsquashfs, python3)"; exit 0
fi
make -s build/vslop
nm build/vslop 2>/dev/null | grep -q virgl_renderer_init || { echo "SKIP: 3D snapshots under Linux (vslop built without virglrenderer)"; exit 0; }
W=build/gpu3d-snap-linux
mkdir -p $W
cc -std=gnu11 -O1 -Wall -Wextra -Werror -static -o $W/gpu3d_guest tests/gpu3d_guest.c 2>$W/cc.log ||
    { cat $W/cc.log; echo "SKIP: 3D snapshots under Linux (no static libc or DRM headers)"; exit 0; }
MODS="virtio_dma_buf i2c-core drm_panel_orientation_quirks drm drm_shmem_helper syscopyarea sysfillrect sysimgblt fb_sys_fops fb_io_fops fbdev fb drm_kms_helper virtio-gpu"
rm -rf $W/k; mkdir -p $W/k
bsdtar -xf "$ISO" -C $W/k boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/k/modloop $W/k/boot/modloop-virt >/dev/null
K=$(echo $W/k/modloop/modules/*-virt)
A=""
for n in $MODS; do
    f=$(grep -o "^kernel/[^:]*/$n\.ko" $K/modules.dep | head -1)
    [ -n "$f" ] || { echo "FAIL: no module $n in the ISO"; exit 1; }
    A="$A lib/modules/$n.ko=$K/$f"
done
python3 tests/make_initrd.py $W/initrd.gz "$BB" $A bin/gpu3d_guest=$W/gpu3d_guest >/dev/null
rm -f $W/vmlinuz; cp $W/k/boot/vmlinuz-virt $W/vmlinuz
rm -rf $W/k $W/snaps; mkdir -p $W/snaps
. tests/free_port.sh; SP=$(free_port); CP=$(free_port)
TOK=gpu3dtest0123456789abcdef
build/vslop -vga virtio -gpu3d on -display none -m 192 -kernel $W/vmlinuz -initrd $W/initrd.gz -append "console=ttyS0" \
    -snapdir $W/snaps -serial tcp:127.0.0.1:$SP -control 127.0.0.1:$CP,token=$TOK </dev/null >$W/vslop.log 2>&1 &
VP=$!
trap 'kill $VP 2>/dev/null || true' EXIT
R=0
timeout 300 python3 tests/test_gpu3d_snap_linux.py 127.0.0.1:$SP 127.0.0.1:$CP $TOK $W "$MODS" >$W/test.log 2>&1 || R=$?
for i in 1 2 3 4 5 6 7 8 9 10; do kill -0 $VP 2>/dev/null || break; sleep 1; done
kill $VP 2>/dev/null || true; wait $VP 2>/dev/null || true
if [ $R = 77 ]; then tail -n 3 $W/test.log; exit 0; fi
[ $R = 0 ] || { cat $W/test.log; echo "--- vslop:"; tail -n 30 $W/vslop.log; echo "FAIL: 3D snapshots under Linux (logs in $W)"; exit 1; }
rm -rf $W/snaps
grep "^PASS" $W/test.log
