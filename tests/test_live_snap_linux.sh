#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/disk_snap_ops.c src/disk/disk_vdi.* src/core/vslop_snap* src/ctl/control.*
# Live snapshots (0.3) with a real Linux guest on KVM: a VM folder
# (vm.cfg: disk.img, raw, on virtio-blk) started with -config, so the
# control port's "snapshot save/load NAME" hold the disk with the running
# state (tests/test_live_snap_linux.py has the steps). Afterwards, powered
# off: the snapshots are in snapshots.cfg with their state files, a cold
# start reads the last state's disk, and deleting every snapshot merges
# it into disk.img with no file left over.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3 and
# build/test-alpine.iso (tests/test_iso_boot.sh downloads it). Skips
# (exit 0) without them.
set -e
cd "$(dirname "$0")/.."
TIDY="build/live-snap-linux"; . tests/tidy.sh
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: live snapshots on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: live snapshots on KVM (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3; do
    command -v $c >/dev/null || { echo "SKIP: live snapshots on KVM (needs $c)"; exit 0; }
done
[ -s "$ISO" ] || { echo "SKIP: live snapshots on KVM (no $ISO)"; exit 0; }
make -s build/vslop
W=build/live-snap-linux
rm -rf $W; mkdir -p $W/vm
bsdtar -xf $ISO -C $W boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/m $W/boot/modloop-virt "modules/*/kernel/*/virtio_blk.ko" "modules/*/kernel/*/*/virtio_blk.ko" >/dev/null 2>&1 || true
KO=$(find $W/m -name virtio_blk.ko | head -1)
[ -n "$KO" ] || { echo "FAIL: virtio_blk.ko not in the ISO's modules"; exit 1; }
rm -f $W/boot/modloop-virt
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" $KO >/dev/null
truncate -s 64M $W/vm/disk.img
printf 'format = 2\nname = live test\ndisk = disk.img,bus=virtio\nm = 256\n' > $W/vm/vm.cfg
fail() { echo "FAIL: live snapshots on KVM: $*"; exit 1; }

. tests/free_port.sh; SP=$(free_port); CP=$(free_port)
TOK=livetest0123456789abcdef
build/vslop -config $W/vm/vm.cfg -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -smp 2 -append "console=ttyS0" \
    -serial tcp:127.0.0.1:$SP -control 127.0.0.1:$CP,token=$TOK </dev/null >$W/vslop.log 2>&1 &
VP=$!
trap 'kill $VP 2>/dev/null || true' EXIT
R=0
timeout 300 python3 tests/test_live_snap_linux.py 127.0.0.1:$SP 127.0.0.1:$CP $TOK >$W/test.log 2>&1 || R=1
for i in 1 2 3 4 5 6 7 8 9 10; do kill -0 $VP 2>/dev/null || break; sleep 1; done
kill $VP 2>/dev/null || true; wait $VP 2>/dev/null || true
[ $R = 0 ] || { cat $W/test.log; echo "--- vslop:"; tail -n 30 $W/vslop.log; fail "the run (logs in $W)"; }

# powered off: the list, a cold start, the merge back
S="build/vslop -snapshot $W/vm"
$S list -files >$W/list.txt 2>&1 || { cat $W/list.txt; fail "list"; }
grep -q '#1  s1' $W/list.txt && grep -q 's2' $W/list.txt && grep -q 'kept D' $W/list.txt || { cat $W/list.txt; fail "s1, s2 and kept D are not listed"; }
[ "$(grep -c '^state = Snapshots/{.*}.state$' $W/vm/snapshots.cfg)" = 3 ] || { cat $W/vm/snapshots.cfg; fail "three state lines"; }
for s in $(sed -n 's/^state = //p' $W/vm/snapshots.cfg); do [ -s "$W/vm/$s" ] || fail "missing $s"; done
[ "$(head -c 8 $W/vm/disk.img)" = A-marker ] || fail "the frozen raw base changed"
build/vslop -config $W/vm/vm.cfg -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -timeout 90 -settle 2500 \
    -failon 'Kernel panic|end trace' \
    -keys "\r\rinsmod /lib/virtio_blk.ko; sleep 2; echo seen=\$(dd if=/dev/vda bs=8 count=1 2>/dev/null); poweroff -f\r" \
    -expect '-marker' </dev/null >$W/cold.log 2>&1 || { tail -n 20 $W/cold.log; fail "cold start"; }
grep -aq 'seen=C-marker' $W/cold.log || { grep -a seen= $W/cold.log; fail "a cold start does not read the last state (C)"; }
for n in "kept D" s2 s1; do $S delete "$n" >>$W/ops.log 2>&1 || { cat $W/ops.log; fail "delete $n"; }; done
[ ! -e $W/vm/snapshots.cfg ] && [ -z "$(ls $W/vm/Snapshots 2>/dev/null)" ] || { ls -la $W/vm/Snapshots; fail "files left after deleting every snapshot"; }
[ "$(head -c 8 $W/vm/disk.img)" = C-marker ] || fail "disk.img does not hold the last state"
tail -n 1 $W/test.log
echo "PASS: live snapshots on KVM: disk and running state saved and loaded together (the guest's later disk writes and RAM undone), refusals, a second snapshot, a restore with keep while running; powered off: listed with their state files, a cold start reads the last state, deleting them merges it into disk.img"
rm -rf $W
