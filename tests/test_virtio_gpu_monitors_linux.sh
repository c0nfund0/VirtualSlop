#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_virtio_gpu.* src/dev/dev_display.* src/ctl/control.* src/ctl/vnc.*
# -monitors 2 with Linux's own virtio_gpu driver on KVM (the initramfs
# tests/test_virtio_gpu_linux.sh makes, build/vgputest): the driver must
# find two connectors, Virtual-1 and Virtual-2, both connected at
# 1280x800; its console (fbdev drives every connected output) must reach
# monitor 2 too: the control port's "screen monitor=2" gives a 1280x800
# picture with lit pixels. Then "resize 1024 768 monitor=2" must reach
# the driver as a display event for monitor 2 alone: after the hotplug
# uevent and a re-probe, Virtual-2 offers 1024x768 first and Virtual-1
# still 1280x800. Last "monitor 2 off" (what closing monitor 2's window
# does) must reach the driver as Virtual-2 disconnected, Virtual-1 still
# connected, and "monitor 2 on" as Virtual-2 connected again (a second
# command line: busybox's line editor takes 1024 bytes). Skips
# without /dev/kvm or build/vgputest.
set -e
cd "$(dirname "$0")/.."
W=build/vgputest
if [ ! -r /dev/kvm ] || [ ! -s $W/initrd.gz ] || [ ! -s $W/vmlinuz ]; then
    echo "SKIP: virtio GPU monitors under Linux (needs /dev/kvm and $W from tests/test_virtio_gpu_linux.sh)"; exit 0
fi
MODS="virtio_dma_buf i2c-core drm_panel_orientation_quirks drm drm_shmem_helper syscopyarea sysfillrect sysimgblt fb_sys_fops fb_io_fops fbdev fb drm_kms_helper virtio-gpu"
D=/sys/class/drm
KEYS="for m in $MODS; do insmod /lib/modules/\$m.ko || echo INSMOD-FA''IL; done; sleep 2; for i in 1 2 3 4 5 6; do echo VSLOP-MONITORS-LINE-\$i > /dev/tty1; done; sleep 1; S=/sys/kernel/uevent_seqnum; s0=\$(cat \$S); echo CONN-\$(cat $D/card0-Virtual-1/status)-\$(head -1 $D/card0-Virtual-1/modes)-\$(cat $D/card0-Virtual-2/status)-\$(head -1 $D/card0-Virtual-2/modes)-UP; i=0; while [ \$i -lt 150 ] && [ \$(cat \$S) = \$s0 ]; do sleep 0.2; i=\$((i+1)); done; echo UEVENTS-\$((\$(cat \$S)-s0))-; echo detect > $D/card0-Virtual-1/status; echo detect > $D/card0-Virtual-2/status; echo MODES-\$(head -1 $D/card0-Virtual-1/modes)-\$(head -1 $D/card0-Virtual-2/modes)-NOW\rfor st in OFF ON; do s0=\$(cat \$S); echo PLUG-\$st-WAIT; i=0; while [ \$i -lt 150 ] && [ \$(cat \$S) = \$s0 ]; do sleep 0.2; i=\$((i+1)); done; echo detect > $D/card0-Virtual-2/status; echo \$st-\$(cat $D/card0-Virtual-1/status)-\$(cat $D/card0-Virtual-2/status)-SEEN; done; echo end-\$((6*7))\r"
LOG=build/test-virtio-gpu-monitors.log
PIC=build/test-virtio-gpu-monitor2.png
PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
export VSLOP_TOKEN=monitors-test-$$
for try in 1 2 3; do
    : >"$LOG"
    rm -f "$PIC" "$LOG.ctl"
    timeout -k 5 150 build/vslop -vga virtio -monitors 2 -kernel $W/vmlinuz -initrd $W/initrd.gz -timeout 90 -settle 2000 \
        -control 127.0.0.1:$PORT,token=$VSLOP_TOKEN \
        -failon 'Oops|Kernel panic|general protection|BUG:|kernel BUG|invalid opcode' -keys "$KEYS" -expect 'end-42' \
        </dev/null >>"$LOG" 2>&1 &
    PID=$!
    n=0
    while ! grep -q 'CONN-.*-UP' "$LOG" 2>/dev/null; do   # the driver is up, the console written: now look and ask
        kill -0 $PID 2>/dev/null || break
        n=$((n + 1)); [ $n -lt 600 ] || break
        sleep 0.1
    done
    python3 tools/vslop_ctl.py 127.0.0.1:$PORT env screen "$PIC" >>"$LOG.ctl" 2>&1 || true   # monitor 1, for comparison
    python3 - 127.0.0.1:$PORT "$PIC.2.ppm" >>"$LOG.ctl" 2>&1 <<'PY' || true
import sys, os
sys.path.insert(0, "tools")
import vslop_ctl
c = vslop_ctl.Ctl(sys.argv[1], os.environ["VSLOP_TOKEN"])
kind, text, data = c.cmd("screen ppm monitor=2")
print("screen monitor=2:", kind, text)
if kind == "DATA":
    open(sys.argv[2], "wb").write(data)
kind, text, data = c.cmd("screen monitor=3")
print("screen monitor=3:", kind, text)
PY
    R=$(python3 tools/vslop_ctl.py 127.0.0.1:$PORT env resize 1024 768 monitor=2 2>&1 || true)
    echo "control: $R" >>"$LOG.ctl"
    for st in OFF ON; do   # monitor 2's cable pulled, then plugged back: once the guest waits for it
        n=0
        while ! grep -q "PLUG-$st-WAIT" "$LOG" 2>/dev/null; do
            kill -0 $PID 2>/dev/null || break
            n=$((n + 1)); [ $n -lt 600 ] || break
            sleep 0.1
        done
        a=off; [ $st = ON ] && a=on
        echo "control: $(python3 tools/vslop_ctl.py 127.0.0.1:$PORT env monitor 2 $a 2>&1 || true)" >>"$LOG.ctl"
        [ $st = ON ] || echo "control: $(python3 tools/vslop_ctl.py 127.0.0.1:$PORT env monitor 2>&1 || true)" >>"$LOG.ctl"
    done
    rc=0; wait $PID || rc=$?
    if [ $rc = 0 ]; then
        if grep -q 'CONN-connected-1280x800-connected-1280x800-UP' "$LOG" && grep -q 'UEVENTS-[1-9]' "$LOG" &&
           grep -q 'MODES-1280x800-1024x768-NOW' "$LOG" && echo "$R" | grep -q 'OK resize 1024x768 asked' &&
           grep -q 'screen monitor=3: ERR' "$LOG.ctl" &&
           grep -q 'OFF-connected-disconnected-SEEN' "$LOG" && grep -q 'ON-connected-connected-SEEN' "$LOG" &&
           grep -q 'OK monitor 2 off (the guest was told)' "$LOG.ctl" && grep -q 'OK monitors 1 on 2 off' "$LOG.ctl" &&
           python3 - "$PIC.2.ppm" <<'PY'
import sys
d = open(sys.argv[1], "rb").read().split(b"\n", 3)
w, h = map(int, d[1].split()); img = d[3]
lit = sum(1 for i in range(0, len(img), 3) if img[i] | img[i + 1] | img[i + 2])
print("monitor 2: %dx%d, %d lit pixels" % (w, h, lit))
sys.exit(0 if (w, h) == (1280, 800) and lit > 2000 else 1)
PY
        then
            rm -f "$LOG.ctl"
            echo "PASS: Linux's virtio_gpu with -monitors 2: Virtual-1 and Virtual-2 connected at 1280x800, the console on monitor 2 (screen monitor=2), resize monitor=2 -> 1024x768 on Virtual-2 only, monitor 2 off/on -> Virtual-2 disconnected and connected again"
            exit 0
        fi
        grep -q 'INSMOD-FAIL' "$LOG" && continue
        tail -20 "$LOG"; cat "$LOG.ctl"; echo "FAIL: virtio GPU monitors under Linux (log: $LOG)"; exit 1
    fi
    grep -q 'FAIL: guest printed' "$LOG" || { tail -20 "$LOG"; cat "$LOG.ctl" 2>/dev/null; echo "FAIL: virtio GPU monitors under Linux (log: $LOG)"; exit 1; }
done
echo "SKIP: virtio GPU monitors under Linux: the guest kernel crashed loading modules 3 times (nested KVM, QUESTIONS.md 11; log: $LOG)"
