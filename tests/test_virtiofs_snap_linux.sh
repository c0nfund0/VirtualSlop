#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_virtiofs.* src/core/vslop_snap_dev.c
# Live snapshots with a shared folder in use (0.4.3, owner bug #2): Alpine's
# kernel with fuse.ko and virtiofs.ko, a VM folder (-config) and one share;
# the guest mounts it and holds a file open for reading and one for
# appending, then snapshot s1 is saved and loaded back (steps in
# tests/test_virtiofs_snap_linux.py). Pass: after the load the guest reads
# on through its old descriptor - with its page cache dropped, so the read
# reaches vslop's reopened handle - and appends through the other, which
# the host file shows.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3 and
# build/test-alpine.iso (tests/test_iso_boot.sh downloads it). Skips
# (exit 0) without them.
set -e
cd "$(dirname "$0")/.."
TIDY="build/virtiofs-snap-linux"; . tests/tidy.sh
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: virtio-fs snapshots (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: virtio-fs snapshots (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3; do
    command -v $c >/dev/null || { echo "SKIP: virtio-fs snapshots (needs $c)"; exit 0; }
done
[ -s "$ISO" ] || { echo "SKIP: virtio-fs snapshots (no $ISO)"; exit 0; }
make -s build/vslop
W=build/virtiofs-snap-linux
rm -rf $W; mkdir -p $W/vm $W/share
bsdtar -xf $ISO -C $W boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/mods $W/boot/modloop-virt >/dev/null
FUSE=$(find $W/mods -name fuse.ko | head -1); VFS=$(find $W/mods -name virtiofs.ko | head -1)
[ -n "$FUSE" ] && [ -n "$VFS" ] || { echo "SKIP: virtio-fs snapshots (this kernel has no virtiofs module)"; exit 0; }
rm -rf $W/boot/modloop-virt
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" "$FUSE" "$VFS" >/dev/null
# held.txt: 4 MB of numbered lines, so a read far into it is past any readahead
python3 -c '
import sys
with open(sys.argv[1], "w") as f:
    for i in range(1, 400001): f.write("line%06d\n" % i)' $W/share/held.txt
echo "log start" > $W/share/log.txt
truncate -s 16M $W/vm/disk.img
printf 'format = 2\nname = vfs snap test\ndisk = disk.img,bus=virtio\nm = 256\n' > $W/vm/vm.cfg
fail() { echo "FAIL: virtio-fs snapshots: $*"; exit 1; }

. tests/free_port.sh; SP=$(free_port); CP=$(free_port)
TOK=vfssnaptest0123456789abcd
build/vslop -config $W/vm/vm.cfg -share work=$W/share -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -smp 2 \
    -append "console=ttyS0" -serial tcp:127.0.0.1:$SP -control 127.0.0.1:$CP,token=$TOK </dev/null >$W/vslop.log 2>&1 &
VP=$!
trap 'kill $VP 2>/dev/null || true' EXIT
R=0
timeout 300 python3 tests/test_virtiofs_snap_linux.py 127.0.0.1:$SP 127.0.0.1:$CP $TOK >$W/test.log 2>&1 || R=1
for i in 1 2 3 4 5 6 7 8 9 10; do kill -0 $VP 2>/dev/null || break; sleep 1; done
kill $VP 2>/dev/null || true; wait $VP 2>/dev/null || true
[ $R = 0 ] || { cat $W/test.log; echo "--- vslop:"; tail -n 30 $W/vslop.log; fail "the run (logs in $W)"; }
grep -q '^appended-after-load$' $W/share/log.txt || { cat $W/share/log.txt; fail "the append through the restored handle is not in the host file"; }
grep -q '^appended-before-load$' $W/share/log.txt || fail "the append made before the load is gone from the host file (a snapshot does not hold the share's files)"
tail -n 1 $W/test.log
