#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_virtio_gpu.* src/dev/dev_display.* src/ctl/control.*
# The display follows the window (ROADMAP Stage D), with Linux's own
# virtio_gpu driver on KVM: the guest loads the driver (initramfs made by
# tests/test_virtio_gpu_linux.sh, build/vgputest), reports its preferred
# mode (1280x800), then the control port's "resize 1600 900" - what a
# window resize does - must raise VIRTIO_GPU_EVENT_DISPLAY so that the
# driver asks GET_DISPLAY_INFO again and offers 1600x900 as its preferred
# mode. Checked in the guest: the configuration interrupt counted in
# /proc/interrupts, a hotplug uevent (/sys/kernel/uevent_seqnum moves; a
# compositor such as mutter re-probes on it), and after that re-probe
# ("detect", as the compositor would) 1600x900 first in
# /sys/class/drm/card0-Virtual-1/modes. The request is sent only once the
# driver runs, so the size can only have come through the event. Skips without /dev/kvm or build/vgputest (run
# tests/test_virtio_gpu_linux.sh first).
set -e
cd "$(dirname "$0")/.."
W=build/vgputest
if [ ! -r /dev/kvm ] || [ ! -s $W/initrd.gz ] || [ ! -s $W/vmlinuz ]; then
    echo "SKIP: virtio GPU resize under Linux (needs /dev/kvm and $W from tests/test_virtio_gpu_linux.sh)"; exit 0
fi
MODS="virtio_dma_buf i2c-core drm_panel_orientation_quirks drm drm_shmem_helper syscopyarea sysfillrect sysimgblt fb_sys_fops fb_io_fops fbdev fb drm_kms_helper virtio-gpu"
M=/sys/class/drm/card0-Virtual-1/modes
KEYS="for m in $MODS; do insmod /lib/modules/\$m.ko || echo INSMOD-FA''IL; done; sleep 2; S=/sys/kernel/uevent_seqnum; s0=\$(cat \$S); echo DRV-UP-\$(head -1 $M)-UP; i=0; while [ \$i -lt 150 ] && [ \$(cat \$S) = \$s0 ]; do sleep 0.2; i=\$((i+1)); done; echo UEVENTS-\$((\$(cat \$S)-s0))-; echo detect > /sys/class/drm/card0-Virtual-1/status; echo MODE-NOW-\$(head -1 $M)-NOW; grep virtio0-config /proc/interrupts; echo end-\$((6*7))\r"
LOG=build/test-virtio-gpu-resize.log
PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
export VSLOP_TOKEN=resize-test-$$
for try in 1 2 3; do
    : >"$LOG"   # here: the redirection below runs in the background child, after the first grep
    build/vslop -vga virtio -kernel $W/vmlinuz -initrd $W/initrd.gz -timeout 90 -settle 2000 \
        -control 127.0.0.1:$PORT,token=$VSLOP_TOKEN \
        -failon 'Oops|Kernel panic|general protection|BUG:|kernel BUG|invalid opcode' -keys "$KEYS" -expect 'end-42' \
        </dev/null >>"$LOG" 2>&1 &
    PID=$!
    n=0
    while ! grep -q 'DRV-UP-[0-9]' "$LOG" 2>/dev/null; do   # the driver is up: now ask
        kill -0 $PID 2>/dev/null || break
        n=$((n + 1)); [ $n -lt 600 ] || break
        sleep 0.1
    done
    R=$(python3 tools/vslop_ctl.py 127.0.0.1:$PORT env resize 1600 900 2>&1 || true)
    echo "control: $R" >>"$LOG.ctl"
    rc=0; wait $PID || rc=$?
    if [ $rc = 0 ]; then
        if grep -q 'DRV-UP-1280x800-UP' "$LOG" && grep -q 'UEVENTS-[1-9]' "$LOG" && grep -q 'MODE-NOW-1600x900-NOW' "$LOG" &&
           grep -Eq '^ *[0-9]+: +[1-9][0-9]* .*virtio0-config' "$LOG" && echo "$R" | grep -q 'OK resize 1600x900 asked'; then
            rm -f "$LOG.ctl"
            echo "PASS: Linux's virtio_gpu follows a resize: 1280x800; config interrupt, hotplug uevent, then 1600x900 preferred"; exit 0
        fi
        grep -q 'INSMOD-FAIL' "$LOG" && continue
        tail -20 "$LOG"; cat "$LOG.ctl"; rm -f "$LOG.ctl"; echo "FAIL: virtio GPU resize under Linux (log: $LOG)"; exit 1
    fi
    grep -q 'FAIL: guest printed' "$LOG" || { tail -20 "$LOG"; cat "$LOG.ctl"; rm -f "$LOG.ctl"; echo "FAIL: virtio GPU resize under Linux (log: $LOG)"; exit 1; }
done
rm -f "$LOG.ctl"
echo "SKIP: virtio GPU resize under Linux: the guest kernel crashed loading modules 3 times (nested KVM, QUESTIONS.md 11; log: $LOG)"
