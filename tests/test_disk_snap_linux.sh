#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/disk_snap.* src/disk/disk_snap_ops.c src/disk/linked_clones.h src/disk/vdi_diff.*
# Disk snapshots (vslop -snapshot) with a real Linux guest on KVM: a VM
# folder (vm.cfg names disk.img, a raw image, on virtio-blk), started with
# -config each time, so the guest always gets the current state's image.
#  1. the guest writes marker A to the disk; snapshot "a" is taken;
#  2. the guest sees A and writes marker B; snapshot "b";
#  3. the guest writes C; restore "a" (-keep "c": the C state kept);
#     the guest sees A again;
#  4. restore "c": the guest sees C; then delete "b" and "a" (merges into
#     the raw base) and "c": no snapshots left, disk.img holds C and the
#     guest still reads C from it; Snapshots/ is empty.
#  5. a linked clone (vslop clone --linked, 0.4) on the second of two
#     snapshots (its image a differencing VDI in the source's Snapshots/):
#     the clone's guest reads C through the source's chain and writes D;
#     the source's files are unchanged (sha256), the clone reads D again,
#     the source still reads C; the source refuses to delete the snapshot
#     until the clone is gone.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3 and
# build/test-alpine.iso (tests/test_iso_boot.sh downloads it). Skips
# (exit 0) without them.
set -e
cd "$(dirname "$0")/.."
TIDY="build/dsnap-linux"; . tests/tidy.sh
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: disk snapshots on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: disk snapshots on KVM (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3; do
    command -v $c >/dev/null || { echo "SKIP: disk snapshots on KVM (needs $c)"; exit 0; }
done
[ -s "$ISO" ] || { echo "SKIP: disk snapshots on KVM (no $ISO)"; exit 0; }
make -s build/vslop
W=build/dsnap-linux
rm -rf $W; mkdir -p $W/vm
bsdtar -xf $ISO -C $W boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/m $W/boot/modloop-virt "modules/*/kernel/*/virtio_blk.ko" "modules/*/kernel/*/*/virtio_blk.ko" >/dev/null 2>&1 || true
KO=$(find $W/m -name virtio_blk.ko | head -1)
[ -n "$KO" ] || { echo "FAIL: virtio_blk.ko not in the ISO's modules"; exit 1; }
rm -f $W/boot/modloop-virt
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" $KO >/dev/null
truncate -s 64M $W/vm/disk.img
printf 'format = 2\nname = snap test\ndisk = disk.img,bus=virtio\nm = 256\n' > $W/vm/vm.cfg
S="build/vslop -snapshot $W/vm"

guest() {   # LOG KEYS [VM.CFG]: boot the VM from its vm.cfg, run KEYS (3 tries: nested KVM here crashes now and then)
    for try in 1 2 3; do
        if build/vslop -config "${3:-$W/vm/vm.cfg}" -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -timeout 90 -settle 2500 \
               -failon 'Kernel panic|end trace' -keys "\r\rinsmod /lib/virtio_blk.ko; sleep 2; $2; echo done-\$((6*7)); poweroff -f\r" \
               -expect done-42 </dev/null >$1 2>&1; then return 0; fi
        echo "  boot $try failed"
    done
    tail -n 20 $1; echo "FAIL: guest run (log $1)"; exit 1
}
READ="echo seen=\$(dd if=/dev/vda bs=8 count=1 2>/dev/null)"
put() { echo "printf $1-marker > /tmp/m; dd if=/tmp/m of=/dev/vda bs=512 conv=sync,fsync 2>/dev/null && echo wrote-$1"; }
seen() {   # LOG WANT
    grep -aq "seen=$2" $1 || { grep -a 'seen=' $1 | head -3; echo "FAIL: the guest should see $2 (log $1)"; exit 1; }
}

guest $W/1.log "$(put A)"
grep -aq wrote-A $W/1.log || { echo "FAIL: write A"; exit 1; }
$S take a >$W/ops.log 2>&1
guest $W/2.log "$READ; $(put B)"
seen $W/2.log A-marker
$S take b >>$W/ops.log 2>&1
guest $W/3.log "$(put C)"
$S restore a -keep c >>$W/ops.log 2>&1
[ "$(head -c 8 $W/vm/disk.img)" = A-marker ] || { echo "FAIL: the frozen raw base changed"; exit 1; }
guest $W/4.log "$READ"
seen $W/4.log A-marker
$S restore c >>$W/ops.log 2>&1
guest $W/5.log "$READ"
seen $W/5.log C-marker
for n in b a c; do $S delete $n >>$W/ops.log 2>&1 || { cat $W/ops.log; echo "FAIL: delete $n"; exit 1; }; done
[ ! -e $W/vm/snapshots.cfg ] && [ -z "$(ls $W/vm/Snapshots 2>/dev/null)" ] || { ls -la $W/vm $W/vm/Snapshots; echo "FAIL: snapshot files left"; exit 1; }
[ "$(head -c 8 $W/vm/disk.img)" = C-marker ] || { echo "FAIL: disk.img does not hold the last state"; exit 1; }
guest $W/6.log "$READ"
seen $W/6.log C-marker
# 5. linked clone
$S take base >>$W/ops.log 2>&1 && $S take base2 >>$W/ops.log 2>&1 || { cat $W/ops.log; echo "FAIL: take before the linked clone"; exit 1; }
build/vslop clone vm link --linked base2 --library $W >$W/clone.log 2>&1 || { cat $W/clone.log; echo "FAIL: clone --linked"; exit 1; }
[ ! -e $W/link/disk.img ] && grep -q "^disk = .*/vm/Snapshots/{" $W/link/vm.cfg || { cat $W/link/vm.cfg; echo "FAIL: the linked clone's disk"; exit 1; }
sums() { sha256sum $W/vm/disk.img $W/vm/Snapshots/*.vdi; }
before=$(sums)
guest $W/7.log "$READ; $(put D)" $W/link/vm.cfg
seen $W/7.log C-marker
grep -aq wrote-D $W/7.log || { echo "FAIL: the linked clone's write"; exit 1; }
[ "$(sums)" = "$before" ] || { echo "FAIL: the linked clone changed the source's images"; exit 1; }
guest $W/8.log "$READ" $W/link/vm.cfg
seen $W/8.log D-marker
guest $W/9.log "$READ"
seen $W/9.log C-marker
$S delete base2 >$W/del.log 2>&1 && { echo "FAIL: the source deleted the linked clone's snapshot"; exit 1; }
grep -q 'linked clone "link"' $W/del.log || { cat $W/del.log; echo "FAIL: the source's refusal"; exit 1; }
rm -rf $W/link
$S delete base2 >>$W/ops.log 2>&1 && $S delete base >>$W/ops.log 2>&1 || { cat $W/ops.log; echo "FAIL: delete after the clone was gone"; exit 1; }
echo "PASS: disk snapshots on KVM: a guest's writes kept by take, undone by restore (and back with -keep), merged into the raw base by delete; vm.cfg unchanged; a linked clone's guest reads the source's snapshot through its chain and writes its own, the source's images unchanged (sha256)"
rm -rf $W
