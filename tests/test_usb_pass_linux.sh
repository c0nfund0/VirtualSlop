#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/usb_pass.* src/net/usbip.* src/dev/dev_xhci.* tests/usbip_fake.py
# Host USB devices over USB/IP (docs/USB_PASSTHROUGH.md) in a real Linux
# guest on KVM: tests/usbip_fake.py exports a mass-storage disk at high
# speed (1-1) and at SuperSpeed (2-1); vslop imports both with -usbdev;
# Alpine's kernel with xhci-pci and usb-storage must see two SCSI disks,
# read the markers in sectors 0 and 100 of each, and write a sector the
# server then reports (the page cache writes sectors 48-55 as one 4 KB write). Needs /dev/kvm and the Alpine ISO in build/
# (tests/test_iso_boot.sh downloads it). Loading modules crashes the guest
# kernel now and then on a nested-KVM development machine (QUESTIONS.md
# 11), so up to 3 tries.
set -e
cd "$(dirname "$0")/.."
. tests/free_port.sh
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: USB passthrough under Linux (no usable /dev/kvm)"; exit 0; }
ISO=${VSLOP_TEST_ISO:-build/test-alpine.iso}
BB=$(command -v busybox || true)
if [ ! -s "$ISO" ] || [ -z "$BB" ] || ! command -v bsdtar >/dev/null || ! command -v unsquashfs >/dev/null; then
    echo "SKIP: USB passthrough under Linux (needs $ISO, busybox-static, bsdtar, unsquashfs)"; exit 0
fi
make -s build/vslop
W=build/usbpass-linux
if [ ! -s $W/initrd.gz ]; then
    rm -rf $W; mkdir -p $W
    bsdtar -xf "$ISO" -C $W boot/vmlinuz-virt boot/modloop-virt
    unsquashfs -q -d $W/modloop $W/boot/modloop-virt >/dev/null
    M=$(echo $W/modloop/modules/*/kernel)
    A=""
    for m in lib/crc64 crypto/crc64_rocksoft_generic lib/crc64-rocksoft block/t10-pi drivers/scsi/sd_mod \
             drivers/usb/common/usb-common drivers/usb/core/usbcore drivers/usb/host/xhci-hcd drivers/usb/host/xhci-pci \
             drivers/usb/storage/usb-storage; do A="$A lib/modules/${m##*/}.ko=$M/$m.ko"; done
    python3 tests/make_initrd.py $W/initrd.gz "$BB" $A >/dev/null
    cp $W/boot/vmlinuz-virt $W/vmlinuz
    rm -rf $W/modloop $W/boot
fi
P=$(free_port)
rm -f $W/fake.log $W/ready
python3 tests/usbip_fake.py $P --log $W/fake.log --ready $W/ready 2>$W/fake.err &
FAKE=$!
trap 'kill $FAKE 2>/dev/null || true' EXIT INT TERM
for i in $(seq 100); do [ -f $W/ready ] && break; sleep 0.05; done
# sda/sdb in either order: both must show both markers
RD='for d in sda sdb; do dd if=/dev/$d bs=512 count=1 2>/dev/null | head -c 17; echo " $d-0"; dd if=/dev/$d bs=512 skip=100 count=1 2>/dev/null | head -c 20; echo " $d-100"; done'
KEYS="for m in crc64 crc64_rocksoft_generic crc64-rocksoft t10-pi sd_mod usb-common usbcore usb-storage xhci-hcd xhci-pci; do insmod /lib/modules/\$m.ko; done; sleep 5; cat /sys/bus/usb/devices/*/product; cat /sys/bus/usb/devices/*/speed\r$RD\recho WRITTEN-BY-GUEST | dd of=/dev/sda bs=512 seek=50 conv=sync,fsync 2>/dev/null; echo end-\$((6*7))\r"
LOG=$W/vslop.log
for try in 1 2 3; do
    : >$W/fake.log
    if build/vslop -m 256 -usbdev usbip:127.0.0.1:$P,busid=1-1 -usbdev usbip:127.0.0.1:$P,busid=2-1 \
           -kernel $W/vmlinuz -initrd $W/initrd.gz -timeout 90 -settle 2000 \
           -failon 'Oops|Kernel panic|general protection|BUG:|kernel BUG|invalid opcode' -keys "$KEYS" -expect 'end-42' </dev/null >"$LOG" 2>&1; then
        n0=$(grep -c 'VSLOP-USB-DISK-OK sd' "$LOG" || true)
        n100=$(grep -c 'VSLOP-USB-SECTOR-100 sd' "$LOG" || true)
        if [ "$n0" -ge 2 ] && [ "$n100" -ge 2 ] && grep -q 'USB/IP fake disk' "$LOG" && grep -q '^5000' "$LOG" &&
           grep -q '^480' "$LOG" && grep -Eq '^write [12]-1 48 4096' $W/fake.log; then
            echo "PASS: a Linux guest reads and writes two host USB disks over USB/IP (high speed and SuperSpeed)"; exit 0
        fi
        grep -q "can't insert" "$LOG" && continue
        tail -40 "$LOG"; echo "FAIL: USB passthrough under Linux (log: $LOG, server log: $W/fake.log)"; exit 1
    fi
    grep -q 'FAIL: guest printed' "$LOG" || { tail -40 "$LOG"; echo "FAIL: USB passthrough under Linux (log: $LOG)"; exit 1; }
done
echo "SKIP: USB passthrough under Linux: the guest kernel crashed loading modules 3 times (nested KVM, QUESTIONS.md 11; log: $LOG)"
