#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# -noapic and PCI interrupts (src/dev/dev_pci.c pci_bios_route(), the
# PIC's ELCR in src/dev/pic_pit.c) with a real guest on KVM: Alpine's
# kernel with -noapic (8259 PIC only, no ACPI, no MSI) and a virtio-blk
# disk (-hd-bus virtio). Linux must find the "$PIR" table and the PIIX
# router, give the disk IRQ 10 or 11 (XT-PIC, level), and the disk must
# work through it: a 16 MB write + read back with matching MD5, the IRQ's
# count in /proc/interrupts going up. Before the routing, such a device had
# no interrupt at all.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3 and
# build/test-alpine.iso (tests/test_iso_boot.sh downloads it); skips (exit
# 0) without them.
# covers: src/dev/dev_pci.c src/dev/pic_pit.c src/dev/fseg_layout.h
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: -noapic PCI interrupts (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: -noapic PCI interrupts (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3; do
    command -v $c >/dev/null || { echo "SKIP: -noapic PCI interrupts (needs $c)"; exit 0; }
done
[ -s "$ISO" ] || { echo "SKIP: -noapic PCI interrupts (no $ISO)"; exit 0; }
make -s build/vslop
W=build/pirq-linux
rm -rf $W; mkdir -p $W
trap 'rm -rf $W' EXIT
bsdtar -xf $ISO -C $W boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/m $W/boot/modloop-virt "modules/*/kernel/*/virtio_blk.ko" "modules/*/kernel/*/*/virtio_blk.ko" >/dev/null 2>&1 || true
KO=$(find $W/m -name virtio_blk.ko | head -1)
[ -n "$KO" ] || { echo "FAIL: virtio_blk.ko not in the ISO's modules"; exit 1; }
rm -f $W/boot/modloop-virt
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" "$KO" >/dev/null
truncate -s 64M $W/d.raw
KEYS="insmod /lib/virtio_blk.ko; sleep 1; \
echo before=\$(grep virtio /proc/interrupts | tr -s ' ' | cut -d' ' -f3 | head -1); \
dd if=/dev/urandom of=/tmp/f bs=1M count=16 2>/dev/null; md5sum /tmp/f; dd if=/tmp/f of=/dev/vda bs=1M 2>/dev/null; sync; \
echo 3 > /proc/sys/vm/drop_caches; dd if=/dev/vda bs=1M count=16 2>/dev/null | md5sum; \
grep virtio /proc/interrupts; echo after=\$(grep virtio /proc/interrupts | tr -s ' ' | cut -d' ' -f3 | head -1); echo pirq-done-\$((6*7)); poweroff -f\r"
ok=0
for try in 1 2 3; do
    if build/vslop -m 256 -noapic -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -hd-bus virtio -hda $W/d.raw -keys "$KEYS" \
           -timeout 120 -settle 2500 -failon 'Kernel panic|end trace' -expect pirq-done-42 </dev/null >$W/log 2>&1; then ok=1; break; fi
    echo "  boot $try failed"
done
L=$W/log
if [ $ok != 1 ]; then tail -n 30 $L; echo "FAIL: -noapic guest with a virtio disk did not finish"; exit 1; fi
M=$(grep -ao '^[0-9a-f]\{32\}  ' $L | sort -u | wc -l)
LINE=$(grep -a 'XT-PIC' $L | grep -a virtio | head -1)
B=$(grep -ao 'before=[0-9][0-9]*' $L | head -1 | cut -d= -f2)
A=$(grep -ao 'after=[0-9][0-9]*' $L | head -1 | cut -d= -f2)
if [ "$M" = 1 ] && [ -n "$LINE" ] && echo "$LINE" | grep -Eq '^ *1[01]:' && [ -n "$A" ] && [ "${A:-0}" -gt "${B:-0}" ]; then
    echo "PASS: -noapic PCI interrupts: virtio-blk on $(echo "$LINE" | tr -s ' ' | cut -d' ' -f2 | tr -d :) XT-PIC, $B -> $A interrupts, 16 MB MD5 equal"
else
    grep -a 'virtio\|md5\|before=\|after=\|PCI\|PIR\|  -' $L | head -20
    echo "FAIL: -noapic PCI interrupts (log kept in build/pirq-linux.log)"; cp $L build/pirq-linux.log; exit 1
fi
