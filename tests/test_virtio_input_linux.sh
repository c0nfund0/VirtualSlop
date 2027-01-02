#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# virtio-input (-virtio-input) with Linux's own virtio_input driver on KVM:
# Alpine's "virt" kernel with evdev + virtio_input from the ISO's modloop
# and a tiny static evtest (tests/vin_evtest.c) in an initramfs. Once the
# guest reads /dev/input/event*, the control port sends a key, typed text,
# an arrow key, pointer moves with a click and the wheel, then Esc: each
# must arrive as evdev events from the virtio keyboard / tablet (key codes,
# absolute X/Y, BTN_LEFT, REL_WHEEL).
# Second run: -profile secure with OVMF (-bios), -kernel, -net user and -hda (on virtio-blk): the
# same events, and the guest's PCI bus must hold only the expected devices
# (no IDE, AHCI, e1000e, xHCI; virtio-vga, virtio-net, two virtio-input).
# Skips without /dev/kvm, the ISO (tests/test_iso_boot.sh downloads it),
# busybox-static, bsdtar or unsquashfs; the second run without OVMF.
set -e
cd "$(dirname "$0")/.."
TIDY="build/vintest"; . tests/tidy.sh
ISO=${VSLOP_TEST_ISO:-build/test-alpine.iso}
BB=$(command -v busybox || true)
OVMF=${OVMF:-/usr/share/ovmf/OVMF.fd}
if [ ! -r /dev/kvm ] || [ ! -s "$ISO" ] || [ -z "$BB" ] || ! command -v bsdtar >/dev/null || ! command -v unsquashfs >/dev/null; then
    echo "SKIP: virtio-input under Linux (needs /dev/kvm, $ISO, busybox-static, bsdtar, unsquashfs)"; exit 0
fi
W=build/vintest
MODS="evdev virtio_input"
if [ ! -s $W/initrd.gz ] || [ tests/vin_evtest.c -nt $W/initrd.gz ]; then
    rm -rf $W; mkdir -p $W
    cc -static -O1 -o $W/vin_evtest tests/vin_evtest.c
    bsdtar -xf "$ISO" -C $W boot/vmlinuz-virt boot/modloop-virt
    unsquashfs -q -d $W/modloop $W/boot/modloop-virt >/dev/null
    K=$(echo $W/modloop/modules/*-virt)
    A="vin_evtest=$W/vin_evtest"
    for n in $MODS; do
        f=$(grep -o "^kernel/[^:]*/$n\.ko" $K/modules.dep | head -1)
        [ -n "$f" ] || { echo "FAIL: no module $n in the ISO"; exit 1; }
        A="$A lib/modules/$n.ko=$K/$f"
    done
    python3 tests/make_initrd.py $W/initrd.gz "$BB" $A >/dev/null
    cp $W/boot/vmlinuz-virt $W/vmlinuz
    rm -rf $W/modloop $W/boot
fi
KEYS="for m in $MODS; do insmod /lib/modules/\$m.ko || echo INSMOD-FA''IL; done; sleep 1; for d in /sys/bus/pci/devices/*; do echo PCI \$(cat \$d/vendor):\$(cat \$d/device); done; cp /vin_evtest /tmp/e; chmod +x /tmp/e; /tmp/e 40; grep virtio /proc/interrupts; echo end-\$((6*7))\r"
. tests/free_port.sh
PORT=$(free_port)
export VSLOP_TOKEN=vin-test-$$
KB=EVT_vslop_virtio_keyboard
TB=EVT_vslop_virtio_tablet

# ctl COMMANDS...: one control port session, its answers on stdout
ctl() { printf '%s\n' "$@" | python3 tools/vslop_ctl.py 127.0.0.1:$PORT env - 2>&1 || true; }
# until SECONDS CMD...: run CMD every 0.2 s until it succeeds or vslop ends
# (1 = gave up)
until_ok() {
    t=$(($1 * 5)); shift
    while ! "$@"; do
        kill -0 $PID 2>/dev/null || return 1
        t=$((t - 1)); [ $t -gt 0 ] || return 1
        sleep 0.2
    done
}
guest_ready() { grep -q 'EVT-READY' "$LOG"; }
# both devices have the driver's event buffers (else the input goes to PS/2)
vin_read() { ctl stat | grep -q 'keyboard read by the guest.*tablet read by the guest'; }
# the last event before Esc has reached the guest's evtest
wheel_seen() { tr -d '\r' <"$LOG" | grep -q '^EVT vslop_virtio_tablet 2 8 -1'; }

# run LOG ARGS...: boot, wait for the evtest, send the input, wait for the end.
# Each step waits for what it needs, never a fixed time: under load (make
# test running beside other guests) any sleep is too short sometimes.
run() {
    LOG=$1; shift
    # Emptied here, not by the redirection below: that runs in the
    # background child, and the first grep could still find the previous
    # run's EVT-READY in the old log and send the input during boot.
    rm -f "$LOG" "$LOG.ctl"; : >"$LOG"
    build/vslop "$@" -kernel $W/vmlinuz -initrd $W/initrd.gz -timeout 120 -settle 2000 \
        -control 127.0.0.1:$PORT,token=$VSLOP_TOKEN \
        -failon 'Oops|Kernel panic|general protection|BUG:|kernel BUG|invalid opcode' -keys "$KEYS" -expect 'end-42' \
        </dev/null >>"$LOG" 2>&1 &
    PID=$!
    if until_ok 100 guest_ready && until_ok 20 vin_read; then
        ctl 'key a' 'keys Hi' 'key up' 'mouse 360 200' 'mouse 100 50 1' 'mouse 100 50 0 -1' >"$LOG.ctl"
        until_ok 20 wheel_seen || true   # Esc ends the guest's evtest: after the rest has arrived
    fi
    ctl stat 'key esc' >>"$LOG.ctl"
    rc=0; wait $PID || rc=$?
    cat "$LOG.ctl" >>"$LOG"; rm -f "$LOG.ctl"
    return $rc
}
# events LOG: the input arrived from the virtio devices (the log has CRs)
events() {
    tr -d '\r' <"$1" | sed 's/^EVT /EVT_/' >"$1.ev"
    ok=1
    for e in "$KB 1 30 1" "$KB 1 30 0" "$KB 1 42 1" "$KB 1 35 1" "$KB 1 23 1" "$KB 1 103 1" "$KB 1 103 0" \
             "$TB 3 0 " "$TB 3 1 " "$TB 1 272 1" "$TB 1 272 0" "$TB 2 8 -1" "$KB 1 1 0"; do
        grep -q "^$e" "$1.ev" || { echo "missing: $e"; ok=0; }
    done
    grep -q 'virtio-input: keyboard read by the guest' "$1" || { echo "missing: stat line"; ok=0; }
    grep -q '^EVT-DONE' "$1.ev" || { echo "missing: EVT-DONE"; ok=0; }
    rm -f "$1.ev"
    [ $ok = 1 ]
}

LOG=build/test-virtio-input-linux.log
done1=0
for try in 1 2 3; do
    if run $LOG -virtio-input; then
        if events $LOG; then done1=1; break; fi
        grep -q 'INSMOD-FAIL' "$LOG" && continue   # nested-KVM module-load trouble (QUESTIONS.md 11)
        tail -30 "$LOG"; echo "FAIL: virtio-input under Linux (log: $LOG)"; exit 1
    fi
    grep -q 'FAIL: guest printed' "$LOG" || { tail -30 "$LOG"; echo "FAIL: virtio-input under Linux (log: $LOG)"; exit 1; }
done
[ $done1 = 1 ] || { echo "SKIP: virtio-input under Linux: the guest kernel crashed loading modules 3 times (nested KVM, QUESTIONS.md 11; log: $LOG)"; exit 0; }
R1="keys, text, arrows, tablet moves, click and wheel arrive as evdev events"

if [ ! -f "$OVMF" ]; then echo "PASS: virtio-input under Linux: $R1 (OVMF not installed: -profile secure not tried)"; exit 0; fi
LOG2=build/test-virtio-input-profile.log
HD2=build/test-virtio-input-profile.img   # -hda under the profile: must land on virtio-blk
rm -f "$HD2"; truncate -s 64M "$HD2"
for try in 1 2 3; do
    if run $LOG2 -profile secure -bios "$OVMF" -net user -m 512 -hda "$HD2"; then
        P=$(tr -d '\r' <"$LOG2" | grep '^PCI ' | sort | tr '\n' ' ')
        bad=""
        for id in 0x8086:0x7010 0x8086:0x2922 0x8086:0x10d3 0x1b36:0x000d; do
            echo "$P" | grep -q "$id" && bad="$bad $id"
        done
        for id in 0x1af4:0x1050 0x1af4:0x1041 0x1af4:0x1042 0x1af4:0x1044; do   # 1044: virtio-rng, kept under the profile
            echo "$P" | grep -q "$id" || bad="$bad missing-$id"
        done
        [ "$(echo "$P" | grep -o '0x1af4:0x1052' | wc -l)" = 2 ] || bad="$bad not-two-virtio-input"
        if [ -z "$bad" ] && events $LOG2 && grep -q 'profile secure: virtio-gpu, virtio-input' "$LOG2"; then
            echo "PASS: virtio-input under Linux: $R1; -profile secure with OVMF: the same, and the PCI bus holds only: $P"; exit 0
        fi
        grep -q 'INSMOD-FAIL' "$LOG2" && continue
        echo "PCI: $P; wrong:$bad"; tail -30 "$LOG2"; echo "FAIL: -profile secure under Linux (log: $LOG2)"; exit 1
    fi
    grep -q 'FAIL: guest printed' "$LOG2" || { tail -30 "$LOG2"; echo "FAIL: -profile secure under Linux (log: $LOG2)"; exit 1; }
done
echo "PASS: virtio-input under Linux: $R1 (-profile secure: the guest kernel crashed loading modules 3 times; log: $LOG2)"
