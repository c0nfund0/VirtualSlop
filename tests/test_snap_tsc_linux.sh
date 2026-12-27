#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/ctl/control.c src/core/vslop_snap.c src/dev/dev_pm.c src/vslop_kvm.c src/core/tsc_sync.h
# A Linux guest keeps its TSC as its clock across a snapshot save and load
# (0.6.5: on WHP a 4-CPU guest's clocksource watchdog saw the TSC 158 ms
# behind the ACPI PM timer after a load and marked it unstable). The guest
# (tests/test_linux_boot.sh's kernel and initrd) is told the TSC's rate
# (tsc_early_khz, from the host's own calibration: a nested guest cannot
# calibrate it), so it runs on the TSC with the PM timer as its watchdog;
# tests/test_snap_tsc_linux.py saves, runs on, loads, waits through
# several watchdog rounds and checks nothing was marked unstable.
# SNAP_TSC_SMP: CPUs (default 1: under nested KVM the guest finds its
# CPUs' TSCs apart at boot already; 4 on bare metal). SNAP_TSC_KHZ: the
# TSC's rate when the host's kernel log is not readable. SNAP_TSC_SLOW=1
# (VSLOP_DEBUG=snapslow): every device section of a load takes 20 ms
# more, as a machine with more devices' does. Skips without /dev/kvm,
# the kernel and initrd, or the TSC's rate, and on a host whose own
# clocksource is not the TSC (a nested one often).
set -e
cd "$(dirname "$0")/.."
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: snapshot TSC test (no usable /dev/kvm)"; exit 0; }
K=${VSLOP_TEST_KERNEL:-build/test-vmlinuz}
I=${SNAP_INITRD:-build/test-initrd.gz}
[ -s "$K" ] && [ -s "$I" ] || { echo "SKIP: snapshot TSC test (run tests/test_linux_boot.sh first for $K and $I)"; exit 0; }
# A host whose own TSC is unstable: KVM then holds a guest's TSC while it
# does not run (a pause) and catches it up at the next entry, from the
# host's other clock: the guest's TSC and PM timer drift apart regardless.
HCS=$(cat /sys/devices/system/clocksource/clocksource0/current_clocksource 2>/dev/null || true)
[ "$HCS" = tsc ] || { echo "SKIP: snapshot TSC test (the host's clocksource is ${HCS:-unknown}, not tsc)"; exit 0; }
KHZ=${SNAP_TSC_KHZ:-}
if [ -z "$KHZ" ]; then
    MHZ=$( { dmesg 2>/dev/null || true; journalctl -k -b --no-pager 2>/dev/null || true; } |
           sed -n 's/.*tsc: Refined TSC clocksource calibration: \([0-9.]*\) MHz.*/\1/p; s/.*tsc: Detected \([0-9.]*\) MHz.*/\1/p' | head -n 1)
    [ -n "$MHZ" ] && KHZ=$(echo "$MHZ" | awk '{printf "%d", $1 * 1000}')
fi
[ -n "$KHZ" ] || { echo "SKIP: snapshot TSC test (the host's TSC rate is not in its kernel log: set SNAP_TSC_KHZ)"; exit 0; }
V=${VSLOP:-build/vslop}
[ -n "$VSLOP" ] || make -s build/vslop
D=build/snap-tsc-linux
rm -rf $D; mkdir -p $D
. tests/free_port.sh; SP=$(free_port); CP=$(free_port)
TOK=snaptsc0123456789abcdef0
DBG=; [ -n "$SNAP_TSC_SLOW" ] && DBG=snapslow
VSLOP_DEBUG=$DBG $V -kernel "$K" -initrd "$I" -smp ${SNAP_TSC_SMP:-1} -m 256 -append "console=ttyS0 tsc_early_khz=$KHZ tsc=watchdog" \
    -serial tcp:127.0.0.1:$SP -control 127.0.0.1:$CP,token=$TOK -snapdir $D </dev/null >$D/vslop.log 2>&1 &
VP=$!
trap 'kill $VP 2>/dev/null || true' EXIT
python3 tests/test_snap_tsc_linux.py 127.0.0.1:$SP 127.0.0.1:$CP $TOK $D/serial.log >$D/test.log 2>&1 && R=0 || R=$?
kill $VP 2>/dev/null || true; wait $VP 2>/dev/null || true
rm -f $D/s1
if [ $R = 0 ]; then tail -n 1 $D/test.log; exit 0; fi
if [ $R = 2 ]; then tail -n 1 $D/test.log; exit 0; fi   # SKIP
cat $D/test.log; echo "--- vslop:"; tail -n 20 $D/vslop.log
echo "FAIL: snapshot TSC test (logs in $D)"
exit 1
