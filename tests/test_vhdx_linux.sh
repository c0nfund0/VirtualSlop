#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/disk_vhdx.* src/disk/disk_vhdx_host.* src/disk/drives.c src/bios/bios_disk.c src/dev/dev_virtio_blk.c src/dev/dev_ahci.c
# VHDX disks with a real Linux guest on KVM (Alpine's kernel, its virtio_blk
# and sd_mod): one boot with
#   -drive ours.vhdx,bus=virtio  -> vda: a dynamic VHDX `vslop -create`
#                                   made (qemu-img wrote the data into it)
#   -drive fixed.vhdx,bus=ahci   -> sda: a fixed VHDX qemu-img wrote
# 96 MB and 24 MB + 3 sectors: the guest must see exactly that many
# sectors, read each disk's first and last sector markers, and write a
# sector into a block the dynamic VHDX has not stored (a new block: its BAT
# entry through the log) and one into the fixed VHDX's last sector, with
# fsync.
# Afterwards qemu-img must check both and read them as the raw images with
# those writes.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3, qemu-img
# and build/test-alpine.iso (tests/test_iso_boot.sh downloads it). Skips
# without. Images are small and go to $TMPDIR (tmpfs if set).
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: VHDX on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: VHDX on KVM (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3 qemu-img; do command -v $c >/dev/null || { echo "SKIP: VHDX on KVM (needs $c)"; exit 0; }; done
[ -s "$ISO" ] || { echo "SKIP: VHDX on KVM (no $ISO)"; exit 0; }
make -s build/vslop
B=build/vhdx-test
mkdir -p $B
# one fixed folder in build/ (a killed test's is used again), its full path: the trap runs from any folder
W=$(pwd)/build/vhdx-linux; [ -z "$TMPDIR" ] || W=$(cd "$TMPDIR" && pwd)/vhdx-linux.$$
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

SD=$(( (96 << 20) / 512 ))         # ours: three 32 MB blocks, the middle one never stored
SF=$(( (24 << 20) / 512 + 3 ))      # fixed: a size in part MB
for n in d f; do
    [ $n = d ] && SEC=$SD || SEC=$SF
    truncate -s $((SEC * 512)) $W/$n.raw
    printf 'vslop-vhx-%s-first' $n | dd of=$W/$n.raw conv=notrunc 2>/dev/null
    printf 'vslop-vhx-%s-last' $n | dd of=$W/$n.raw bs=512 seek=$((SEC - 1)) conv=notrunc 2>/dev/null
    head -c 300000 /dev/urandom | dd of=$W/$n.raw bs=512 seek=4000 conv=notrunc 2>/dev/null
done
build/vslop -create $W/ours.vhdx 96 >/dev/null
qemu-img convert -q -n -f raw -O vhdx $W/d.raw $W/ours.vhdx
qemu-img convert -q -f raw -O vhdx -o subformat=fixed $W/f.raw $W/fixed.vhdx
DW=$(( (48 << 20) / 512 ))         # the middle block: a new block, its BAT entry through the log
KEYS="$LOAD; for n in vda:$SD sda:$SF; do s=\${n#*:}; n=\${n%:*}; echo blk \$n \$(cat /sys/block/\$n/size) \$(head -c 20 /dev/\$n | tr -c 'a-z0-9-' _) \
\$(dd if=/dev/\$n bs=512 skip=\$((s - 1)) count=1 2>/dev/null | head -c 19 | tr -c 'a-z0-9-' _); done; \
echo vslop-vhx-guest-wrote-d | dd of=/dev/vda bs=512 seek=$DW conv=notrunc,fsync 2>/dev/null; \
echo vslop-vhx-guest-wrote-f | dd of=/dev/sda bs=512 seek=$((SF - 1)) conv=notrunc,fsync 2>/dev/null; \
echo vhx-done-\$((6*7)); poweroff -f\r"
ok=0
for try in 1 2 3; do
    if build/vslop -m 256 -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -timeout 120 -settle 2500 \
           -failon 'Kernel panic|end trace' -expect vhx-done-42 \
           -drive $W/ours.vhdx,bus=virtio -drive $W/fixed.vhdx,bus=ahci -keys "$KEYS" </dev/null >$W/run.log 2>&1; then ok=1; break; fi
    echo "  boot $try failed$(grep -aq 'end trace' $W/run.log && echo ' (guest kernel crash)')"
done
[ $ok = 1 ] || { tail -n 40 $W/run.log; cp $W/run.log build/vhdx-linux.log; echo "FAIL: VHDX guest run"; exit 1; }
tr -d '\r' <$W/run.log | grep -a '^blk ' | sort -u >$W/blk
grep -q "^blk vda $SD vslop-vhx-d-first_* vslop-vhx-d-last" $W/blk && grep -q "^blk sda $SF vslop-vhx-f-first_* vslop-vhx-f-last" $W/blk ||
    { cat $W/blk; echo "FAIL: the guest does not see the VHDXs' sizes ($SD, $SF sectors) or markers"; exit 1; }
echo vslop-vhx-guest-wrote-d | dd of=$W/d.raw bs=512 seek=$DW conv=notrunc 2>/dev/null   # the rest of the sector as it was
echo vslop-vhx-guest-wrote-f | dd of=$W/f.raw bs=512 seek=$((SF - 1)) conv=notrunc 2>/dev/null
qemu-img check -q -f vhdx $W/ours.vhdx || { echo "FAIL: qemu-img check of the dynamic VHDX after the guest"; exit 1; }
qemu-img check -q -f vhdx $W/fixed.vhdx || { echo "FAIL: qemu-img check of the fixed VHDX after the guest"; exit 1; }
qemu-img compare -q -f vhdx -F raw $W/ours.vhdx $W/d.raw || { echo "FAIL: the dynamic VHDX after the guest's write"; exit 1; }
qemu-img compare -q -f vhdx -F raw $W/fixed.vhdx $W/f.raw || { echo "FAIL: the fixed VHDX after the guest's write"; exit 1; }
echo "PASS: VHDX on KVM: a dynamic VHDX (vslop -create's) on virtio-blk and a fixed one (qemu-img's) on AHCI as the guest sees their sizes, markers read, the guest's writes (one into a new block) read back and checked by qemu-img"
