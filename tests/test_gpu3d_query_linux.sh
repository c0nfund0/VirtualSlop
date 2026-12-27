#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/host/host_gpu3d.* src/dev/dev_virtio_gpu.*
# A 3D query's result reaches a Linux guest (-gpu3d on, KVM): Alpine's
# "virt" kernel with Linux's virtio_gpu driver and tests/gpu3d_guest.c in
# its "query" mode, which waits for an occlusion query as Mesa's virgl
# driver does (END_QUERY + GET_QUERY_RESULT, then TRANSFER_FROM_HOST and
# WAIT of the query buffer until the host wrote DONE into it). virglrenderer
# writes a waiting query's result only when it checks its queries, which it
# does when one of its fences retires; vslop made none, so the guest
# looped for ever (WHP, 2026-12-27: GNOME froze before the login screen,
# thousands of transfers a second). Needs what tests/test_gpu3d_snap_linux.sh
# needs; skips without it.
set -e
cd "$(dirname "$0")/.."
ISO=${VSLOP_TEST_ISO:-build/test-alpine.iso}
BB=$(command -v busybox || true)
if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ] || [ ! -s "$ISO" ] || [ -z "$BB" ] || ! command -v bsdtar >/dev/null ||
   ! command -v unsquashfs >/dev/null || ! command -v python3 >/dev/null; then
    echo "SKIP: 3D query under Linux (needs /dev/kvm, $ISO, busybox-static, bsdtar, unsquashfs, python3)"; exit 0
fi
make -s build/vslop
nm build/vslop 2>/dev/null | grep -q virgl_renderer_init || { echo "SKIP: 3D query under Linux (vslop built without virglrenderer)"; exit 0; }
W=build/gpu3d-query-linux
mkdir -p $W
cc -std=gnu11 -O1 -Wall -Wextra -Werror -static -o $W/gpu3d_guest tests/gpu3d_guest.c 2>$W/cc.log ||
    { cat $W/cc.log; echo "SKIP: 3D query under Linux (no static libc or DRM headers)"; exit 0; }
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
rm -rf $W/k
# LIBGL_ALWAYS_SOFTWARE: llvmpipe. The DEV machine's VirtualBox OpenGL (svga) never
# reports this query available, fix or not; llvmpipe does, and fails without the fix.
export LIBGL_ALWAYS_SOFTWARE=1
KEYS="for m in $MODS; do insmod /lib/modules/\$m.ko || echo INSMOD-FA''IL; done; sleep 2; gpu3d_guest query; echo end-\$((6*7))\r"
LOG=$W/vslop.log
for try in 1 2 3; do
    if timeout -k 5 150 build/vslop -vga virtio -gpu3d on -display none -m 192 -kernel $W/vmlinuz -initrd $W/initrd.gz \
           -timeout 90 -settle 2000 -waitfor ' # ' -failon 'Oops|Kernel panic|general protection|BUG:|kernel BUG|invalid opcode' \
           -keys "$KEYS" -expect 'end-42' </dev/null >"$LOG" 2>&1; then
        grep -q 'INSMOD-FAIL' "$LOG" && continue   # nested-KVM module-load trouble (QUESTIONS.md 11)
        if grep -q 'GPU3D-FAIL no 3D' "$LOG"; then echo "SKIP: 3D query under Linux (the guest saw no VIRGL: no OpenGL 3.3 renderer)"; exit 0; fi
        if [ "$(grep -c '^GPU3D-QUERY-DONE' "$LOG")" = 3 ]; then
            echo "PASS: 3D query under Linux: the guest's occlusion query results arrive ($(grep '^GPU3D-QUERY-DONE' "$LOG" | tr -d '\r' | tr '\n' ';'))"
            exit 0
        fi
        grep 'GPU3D-' "$LOG" | tail -5; echo "FAIL: 3D query under Linux: the guest waited for its query's result (log: $LOG)"; exit 1
    fi
    grep -q 'FAIL: guest printed' "$LOG" || { tail -30 "$LOG"; echo "FAIL: 3D query under Linux (log: $LOG)"; exit 1; }
done
echo "SKIP: 3D query under Linux: the guest kernel crashed loading modules 3 times (nested KVM, QUESTIONS.md 11; log: $LOG)"
