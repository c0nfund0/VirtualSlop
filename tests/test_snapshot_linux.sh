#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/snap_fmt.* src/core/vslop_snap* src/ctl/control.*
# Snapshots on a live guest (Stage V): Linux (tests/test_linux_boot.sh's
# kernel and initrd) with 2 CPUs runs a counter loop; the control port
# pauses, saves, lets it run on, loads the snapshot back and resumes;
# tests/test_snapshot_linux.py checks the guest went back and still works.
# Needs /dev/kvm and build/test-vmlinuz + build/test-initrd.gz (made by
# tests/test_linux_boot.sh); skips without. SNAP_OPTS replaces "-smp 2"
# (e.g. SNAP_OPTS=-noapic); VSLOP=PATH runs another build; SNAP_INITRD
# another initrd; SNAP_PREP/SNAP_AFTER/SNAP_AFTER_RX: see the .py
# (tests/test_drives_linux.sh: extra drives and cards running). A file vslop
# cannot open (mode 000; Windows: one another process holds exclusively)
# must still count as existing for "snapshot save" (snap_exists()).
set -e
cd "$(dirname "$0")/.."
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: snapshot Linux test (no usable /dev/kvm)"; exit 0; }
K=${VSLOP_TEST_KERNEL:-build/test-vmlinuz}
I=${SNAP_INITRD:-build/test-initrd.gz}
[ -s "$K" ] && [ -s "$I" ] || { echo "SKIP: snapshot Linux test (run tests/test_linux_boot.sh first for $K and $I)"; exit 0; }
V=${VSLOP:-build/vslop}
[ -n "$VSLOP" ] || make -s build/vslop
D=build/snapshot-linux
rm -rf $D; mkdir -p $D
if [ "$(id -u)" != 0 ]; then : >$D/locked; chmod 000 $D/locked; export SNAP_LOCKED=locked; fi
. tests/free_port.sh; SP=$(free_port); CP=$(free_port)
TOK=snaptest0123456789abcdef
LOG=$D/vslop.log
$V -kernel "$K" -initrd "$I" ${SNAP_OPTS:--smp 2} -m 256 -append "console=ttyS0" \
    -serial tcp:127.0.0.1:$SP -control 127.0.0.1:$CP,token=$TOK -snapdir $D </dev/null >$LOG 2>&1 &
VP=$!
trap 'kill $VP 2>/dev/null || true' EXIT
python3 tests/test_snapshot_linux.py 127.0.0.1:$SP 127.0.0.1:$CP $TOK $D/serial.log >$D/test.log 2>&1 && R=0 || R=1
kill $VP 2>/dev/null || true; wait $VP 2>/dev/null || true
# a load sets the TSC without moving IA32_TSC_ADJUST: Linux would "restore" it, and its TSC jump
if [ $R = 0 ] && grep -a "TSC ADJUST" $D/serial.log >>$D/test.log; then
    echo "FAIL: the guest saw IA32_TSC_ADJUST move (above)" >>$D/test.log; R=1
fi
if [ $R = 0 ]; then
    tail -n 1 $D/test.log
    ls -la $D/s1 | awk '{print "  snapshot file: " $5 " bytes"}'
else
    cat $D/test.log; echo "--- vslop:"; tail -n 30 $LOG
    echo "FAIL: snapshot Linux test (logs in $D)"
fi
rm -f $D/s1 $D/locked
exit $R
