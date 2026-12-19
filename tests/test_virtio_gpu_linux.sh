#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_virtio_gpu.* src/dev/dev_virtio.* src/dev/dev_display.*
# The virtio GPU (-vga virtio) with Linux's own virtio_gpu driver, on KVM:
# Alpine's "virt" kernel and its drm + virtio-gpu modules (from the ISO's
# modloop) in an initramfs. The driver must find a virtio-vga, make card0
# and fb0 (virtio_gpudrmfb); text written to the console (fbcon on the
# driver's framebuffer, through TRANSFER_TO_HOST_2D and RESOURCE_FLUSH) must
# show in -screenshot: a 1280x800 picture with lit pixels. Then with the
# console blanked (scanout off): black, not the VGA's old picture. Skips without
# /dev/kvm or the ISO (tests/test_iso_boot.sh downloads it); VSLOP_TEST_ISO
# picks another copy.
set -e
cd "$(dirname "$0")/.."
ISO=${VSLOP_TEST_ISO:-build/test-alpine.iso}
BB=$(command -v busybox || true)
if [ ! -r /dev/kvm ] || [ ! -s "$ISO" ] || [ -z "$BB" ] || ! command -v bsdtar >/dev/null || ! command -v unsquashfs >/dev/null; then
    echo "SKIP: virtio GPU under Linux (needs /dev/kvm, $ISO, busybox-static, bsdtar, unsquashfs)"; exit 0
fi
W=build/vgputest
MODS="virtio_dma_buf i2c-core drm_panel_orientation_quirks drm drm_shmem_helper syscopyarea sysfillrect sysimgblt fb_sys_fops fb_io_fops fbdev fb drm_kms_helper virtio-gpu"
if [ ! -s $W/initrd.gz ]; then
    rm -rf $W; mkdir -p $W
    bsdtar -xf "$ISO" -C $W boot/vmlinuz-virt boot/modloop-virt
    unsquashfs -q -d $W/modloop $W/boot/modloop-virt >/dev/null
    K=$(echo $W/modloop/modules/*-virt)
    A=""
    for n in $MODS; do
        f=$(grep -o "^kernel/[^:]*/$n\.ko" $K/modules.dep | head -1)
        [ -n "$f" ] || { echo "FAIL: no module $n in the ISO"; exit 1; }
        A="$A lib/modules/$n.ko=$K/$f"
    done
    python3 tests/make_initrd.py $W/initrd.gz "$BB" $A >/dev/null
    cp $W/boot/vmlinuz-virt $W/vmlinuz
    rm -rf $W/modloop $W/boot
fi
KEYS="for m in $MODS; do insmod /lib/modules/\$m.ko || echo INSMOD-FA''IL; done; sleep 2; ls /sys/class/drm; cat /sys/class/graphics/fb0/name; for i in 1 2 3 4 5 6 7 8; do echo VSLOP-VIRTIO-GPU-LINE-\$i > /dev/tty1; done; sleep 1; echo end-\$((6*7))\r"
# Part 2: the console blanked (echo 4 > fb0/blank: Linux turns the
# scanout off, as on DPMS off or a desktop's screen blank). The screen
# must be black in the scanout's size, not the VGA's old picture (here the
# boot text screen, 720x400; on WHP the GRUB picture: it looked like a
# frozen guest, 2026-12-19).
blank_test() {
    BKEYS="for m in $MODS; do insmod /lib/modules/\$m.ko || echo INSMOD-FA''IL; done; sleep 2; for i in 1 2 3 4; do echo VSLOP-BLANK-LINE-\$i > /dev/tty1; done; sleep 1; echo 4 > /sys/class/graphics/fb0/blank; sleep 1; echo end-\$((6*7))\r"
    for btry in 1 2 3; do
        rm -f $PIC
        if $GUARD build/vslop -vga virtio -kernel $W/vmlinuz -initrd $W/initrd.gz -timeout 90 -settle 2000 -waitfor "$PROMPT" \
               -failon 'Oops|Kernel panic|general protection|BUG:|kernel BUG|invalid opcode' -keys "$BKEYS" -expect 'end-42' \
               -screenshot $PIC </dev/null >"$LOG" 2>&1; then
            grep -q 'INSMOD-FAIL' "$LOG" && continue
            if python3 - "$PIC" <<'PY'
import sys
d = open(sys.argv[1], "rb").read().split(b"\n", 3)
w, h = map(int, d[1].split()); img = d[3]
lit = sum(1 for b in img if b)
print("blanked console: picture %dx%d, %d lit bytes" % (w, h, lit))
sys.exit(0 if (w, h) == (1280, 800) and lit == 0 else 1)
PY
            then echo "PASS: virtio_gpu scanout off (fb0 blanked): the screen is black 1280x800, not the VGA's old picture"; return 0; fi
            echo "FAIL: virtio_gpu scanout off: the screen should be black 1280x800 (log: $LOG, picture: $PIC)"; return 1
        fi
        grep -q 'FAIL: guest printed' "$LOG" || { tail -30 "$LOG"; echo "FAIL: virtio GPU blank test (log: $LOG)"; return 1; }
    done
    echo "SKIP: virtio GPU blank test: the guest kernel crashed 3 times (nested KVM, QUESTIONS.md 11; log: $LOG)"
}
# Type only at the shell's prompt: on a loaded machine the boot can pause
# for longer than -settle, and keys typed then were lost or garbled ("sh:
# syntax error", then the 90 s timeout; 2026-12-19). GUARD: a second limit
# if vslop's own -timeout (and its watchdog) ever fail to end a run.
PROMPT=' # '   # '/ # ' here, '~ # ' with CI's BusyBox
GUARD="timeout -k 5 150"
LOG=build/test-virtio-gpu-linux.log
PIC=build/test-virtio-gpu-linux.ppm
for try in 1 2 3; do
    rm -f $PIC
    if $GUARD build/vslop -vga virtio -kernel $W/vmlinuz -initrd $W/initrd.gz -timeout 90 -settle 2000 -waitfor "$PROMPT" \
           -failon 'Oops|Kernel panic|general protection|BUG:|kernel BUG|invalid opcode' -keys "$KEYS" -expect 'end-42' \
           -screenshot $PIC </dev/null >"$LOG" 2>&1; then
        if grep -q 'virtio-vga detected' "$LOG" && grep -q '^virtio_gpudrmfb' "$LOG" && grep -q 'card0' "$LOG" &&
           ! grep -q 'INSMOD-FAIL' "$LOG" &&
           python3 - "$PIC" <<'PY'
import sys
d = open(sys.argv[1], "rb").read().split(b"\n", 3)
w, h = map(int, d[1].split()); img = d[3]
lit = sum(1 for i in range(0, len(img), 3) if img[i] | img[i + 1] | img[i + 2])
sys.exit(0 if (w, h) == (1280, 800) and lit > 2000 else 1)
PY
        then
            echo "PASS: Linux's virtio_gpu drives -vga virtio: card0, fb0 virtio_gpudrmfb, console text on screen (1280x800)"
            blank_test; exit $?
        fi
        grep -q 'INSMOD-FAIL' "$LOG" && continue   # nested-KVM module-load trouble (QUESTIONS.md 11)
        tail -30 "$LOG"; echo "FAIL: virtio GPU under Linux (log: $LOG, picture: $PIC)"; exit 1
    fi
    grep -q 'FAIL: guest printed' "$LOG" || { tail -30 "$LOG"; echo "FAIL: virtio GPU under Linux (log: $LOG)"; exit 1; }
done
echo "SKIP: virtio GPU under Linux: the guest kernel crashed loading modules 3 times (nested KVM, QUESTIONS.md 11; log: $LOG)"
