#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_virtiofs.* src/dev/dev_virtio.* src/host/host_fs_posix.c
# Shared folders with Linux's own virtiofs driver: boots Alpine's kernel with
# fuse.ko and virtiofs.ko in the initrd and two shares (one read-only), then
# in the guest: mount both, read a host file, write one back, make and list a
# folder, rename, delete, check a link pointing out of the share cannot be
# read and the read-only share refuses a write. The host side is checked
# afterwards.
#
# Needs /dev/kvm, a static busybox, bsdtar and unsquashfs, python3, and
# Alpine's ISO (build/test-alpine.iso, as tests/test_iso_boot.sh downloads
# it; its kernel and modules must match). Skips (exit 0) without them. Not
# part of `make test` for the reason tests/test_net.sh gives (module loading
# under nested KVM here); each boot is tried up to 3 times.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: virtiofs Linux test (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: virtiofs Linux test (needs a static busybox)"; exit 0; }
command -v bsdtar >/dev/null && command -v unsquashfs >/dev/null || { echo "SKIP: virtiofs Linux test (needs bsdtar and unsquashfs)"; exit 0; }
[ -s "$ISO" ] || { echo "SKIP: virtiofs Linux test (no $ISO; tests/test_iso_boot.sh downloads it)"; exit 0; }
make -s build/vslop
W=build/virtiofs-linux
rm -rf $W; mkdir -p $W/iso $W/share $W/ro $W/outside
bsdtar -xf $ISO -C $W/iso boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/mods $W/iso/boot/modloop-virt >/dev/null
FUSE=$(find $W/mods -name fuse.ko | head -1); VFS=$(find $W/mods -name virtiofs.ko | head -1)
[ -n "$FUSE" ] && [ -n "$VFS" ] || { echo "SKIP: virtiofs Linux test (this kernel has no virtiofs module)"; exit 0; }
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" "$FUSE" "$VFS" >/dev/null
echo "hello from the host" > $W/share/hello.txt
echo "read only" > $W/ro/ro.txt
echo "SECRET" > $W/outside/secret.txt
ln -s "$PWD/$W/outside/secret.txt" $W/share/link_out
LOG=build/test-virtiofs-linux.log
K='insmod /lib/fuse.ko; insmod /lib/virtiofs.ko; mkdir -p /mnt/s /mnt/r; mount -t virtiofs work /mnt/s && mount -t virtiofs ro /mnt/r && echo mounted-ok-$((2+3)); '
K="$K"'cat /mnt/s/hello.txt; echo written-by-guest > /mnt/s/guest.txt; mkdir /mnt/s/d; echo x > /mnt/s/d/f; mv /mnt/s/d/f /mnt/s/d/g; ls /mnt/s/d; '
K="$K"'dd if=/dev/zero of=/mnt/s/big bs=65536 count=64 2>/dev/null; md5sum /mnt/s/big; rm /mnt/s/big; '
K="$K"'cat /mnt/s/link_out || echo link-refused-$((2+3)); cat /mnt/s/../outside/secret.txt 2>/dev/null || echo dotdot-refused-$((2+3)); '
K="$K"'cat /mnt/r/ro.txt; echo no > /mnt/r/x || echo ro-refused-$((2+3)); ls -la /mnt/s; umount /mnt/s; umount /mnt/r; echo vfs-done-$((6*7)); poweroff -f\r'
for try in 1 2 3; do
    if build/vslop -share work=$W/share -share ro=$W/ro,ro -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz \
        -timeout 60 -settle 3000 -failon 'Kernel panic|end trace' -keys "$K" -expect 'vfs-done-42' </dev/null >$LOG 2>&1; then break; fi
    echo "virtiofs Linux test: boot $try failed$(grep -aq 'end trace' $LOG && echo ' (guest kernel crash)')"
done
if grep -aq mounted-ok-5 $LOG && grep -aq 'hello from the host' $LOG && grep -aq '^g' $LOG &&
   grep -aq 'link-refused-5' $LOG && grep -aq 'dotdot-refused-5' $LOG && grep -aq 'ro-refused-5' $LOG &&
   grep -aq '^read only' $LOG && grep -aq 'b5cfa9d6c8febd618f91ac2843d50a1c  /mnt/s/big' $LOG &&
   [ "$(cat $W/share/guest.txt)" = written-by-guest ] && [ -f $W/share/d/g ] && [ ! -e $W/share/big ] &&
   [ ! -e $W/ro/x ] && [ "$(cat $W/outside/secret.txt)" = SECRET ] && ! grep -aq '^SECRET' $LOG; then
    echo "PASS: virtio-fs with Linux's virtiofs driver: mount, read, write, mkdir, rename, delete, 4 MB file, link and .. refused, read-only share"
else
    tail -n 40 $LOG
    echo "FAIL: virtiofs Linux test (full log: $LOG)"
    exit 1
fi
