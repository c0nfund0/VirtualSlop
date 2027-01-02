#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/disk_vhd.* src/disk/drives.c src/bios/bios_disk.c src/dev/dev_virtio_blk.c src/dev/dev_ahci.c
# VHD disks with a real Linux guest on KVM (Alpine's kernel, its virtio_blk
# and sd_mod): one boot with
#   -drive ours.vhd,bus=virtio   -> vda: a dynamic VHD vhd_write_dynamic()
#                                   wrote (-engine hcs's conversion)
#   -drive fixed.vhd,bus=ahci    -> sda: a fixed VHD qemu-img wrote
# Each is 24 MB + 3 sectors: the guest must see exactly that many sectors
# (not the footer, not the headers), read each disk's first and last
# sector markers, and write a sector into a block the dynamic VHD has not
# stored (near its end) and one into the fixed VHD's last sector, with
# fsync. Afterwards qemu-img must read both VHDs as the raw images with
# those writes, and the fixed VHD's footer must be whole.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3, qemu-img
# and build/test-alpine.iso (tests/test_iso_boot.sh downloads it). Skips
# without. Images are small and go to $TMPDIR (tmpfs if set).
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: VHD on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: VHD on KVM (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3 qemu-img; do command -v $c >/dev/null || { echo "SKIP: VHD on KVM (needs $c)"; exit 0; }; done
[ -s "$ISO" ] || { echo "SKIP: VHD on KVM (no $ISO)"; exit 0; }
make -s build/vslop
B=build/vhd-test
mkdir -p $B
cc -std=gnu11 -O1 -Wall -Wextra -Werror -Isrc -Itests -o $B/test_vhd tests/test_vhd.c src/disk/disk_vhd.c src/disk/vhd_write.c
# one fixed folder in build/ (a killed test's is used again), its full path: the trap runs from any folder
W=$(pwd)/build/vhd-linux; [ -z "$TMPDIR" ] || W=$(cd "$TMPDIR" && pwd)/vhd-linux.$$
rm -rf $W; mkdir -p $W
trap 'RC=$?; [ $RC != 0 ] || rm -rf "$W"' EXIT
bsdtar -xf $ISO -C $W boot/vmlinuz-virt boot/modloop-virt
MODS="virtio_blk crc64 crc64_rocksoft_generic crc64-rocksoft t10-pi sd_mod"
KO=""
for m in $MODS; do
    unsquashfs -q -d $W/m$m $W/boot/modloop-virt "modules/*/kernel/*/$m.ko" "modules/*/kernel/*/*/$m.ko" "modules/*/kernel/*/*/*/$m.ko" "modules/*/kernel/*/*/*/*/$m.ko" "modules/*/kernel/*/*/*/*/*/$m.ko" >/dev/null 2>&1 || true
    f=$(find $W/m$m -name "$m.ko" | head -1)
    [ -n "$f" ] && KO="$KO $f"
done
rm -f $W/boot/modloop-virt
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" $KO >/dev/null
LOAD="for m in $MODS; do [ -f /lib/\$m.ko ] && insmod /lib/\$m.ko; done; sleep 2"

SEC=$(( (24 << 20) / 512 + 3 ))
for n in d f; do
    truncate -s $((SEC * 512)) $W/$n.raw
    printf 'vslop-vhd-%s-first' $n | dd of=$W/$n.raw conv=notrunc 2>/dev/null
    printf 'vslop-vhd-%s-last' $n | dd of=$W/$n.raw bs=512 seek=$((SEC - 1)) conv=notrunc 2>/dev/null
    head -c 300000 /dev/urandom | dd of=$W/$n.raw bs=512 seek=4000 conv=notrunc 2>/dev/null
done
$B/test_vhd make $W/d.raw $W/ours.vhd
qemu-img convert -q -f raw -O vpc -o subformat=fixed,force_size=on $W/f.raw $W/fixed.vhd
DW=$((SEC - 100))   # in the last 2 MB block, which the dynamic VHD does not store (zeros)
KEYS="$LOAD; for n in vda sda; do echo blk \$n \$(cat /sys/block/\$n/size) \$(head -c 20 /dev/\$n | tr -c 'a-z0-9-' _) \
\$(dd if=/dev/\$n bs=512 skip=$((SEC - 1)) count=1 2>/dev/null | head -c 19 | tr -c 'a-z0-9-' _); done; \
echo vslop-vhd-guest-wrote-d | dd of=/dev/vda bs=512 seek=$DW conv=notrunc,fsync 2>/dev/null; \
echo vslop-vhd-guest-wrote-f | dd of=/dev/sda bs=512 seek=$((SEC - 1)) conv=notrunc,fsync 2>/dev/null; \
echo vhd-done-\$((6*7)); poweroff -f\r"
ok=0
for try in 1 2 3; do
    if build/vslop -m 256 -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -timeout 120 -settle 2500 \
           -failon 'Kernel panic|end trace' -expect vhd-done-42 \
           -drive $W/ours.vhd,bus=virtio -drive $W/fixed.vhd,bus=ahci -keys "$KEYS" </dev/null >$W/run.log 2>&1; then ok=1; break; fi
    echo "  boot $try failed$(grep -aq 'end trace' $W/run.log && echo ' (guest kernel crash)')"
done
[ $ok = 1 ] || { tail -n 40 $W/run.log; cp $W/run.log build/vhd-linux.log; echo "FAIL: VHD guest run"; exit 1; }
tr -d '\r' <$W/run.log | grep -a '^blk ' | sort -u >$W/blk
grep -q "^blk vda $SEC vslop-vhd-d-first_* vslop-vhd-d-last" $W/blk && grep -q "^blk sda $SEC vslop-vhd-f-first_* vslop-vhd-f-last" $W/blk ||
    { cat $W/blk; echo "FAIL: the guest does not see the VHDs' sizes ($SEC sectors) or markers"; exit 1; }
echo vslop-vhd-guest-wrote-d | dd of=$W/d.raw bs=512 seek=$DW conv=notrunc 2>/dev/null   # the rest of the sector as it was
echo vslop-vhd-guest-wrote-f | dd of=$W/f.raw bs=512 seek=$((SEC - 1)) conv=notrunc 2>/dev/null
qemu-img compare -q -f vpc -F raw $W/ours.vhd $W/d.raw || { echo "FAIL: the dynamic VHD after the guest's write"; exit 1; }
qemu-img compare -q -f vpc -F raw $W/fixed.vhd $W/f.raw || { echo "FAIL: the fixed VHD after the guest's write"; exit 1; }
[ "$(tail -c 512 $W/fixed.vhd | head -c 8)" = conectix ] || { echo "FAIL: the fixed VHD's footer"; exit 1; }
echo "PASS: VHD on KVM: a dynamic VHD (vhd_write_dynamic's) on virtio-blk and a fixed one (qemu-img's) on AHCI, $SEC sectors each as the guest sees them, markers read, the guest's writes (a new block, the last sector) read back by qemu-img, the footer whole"
