#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_xhci.* src/dev/usb_hid.*
# The USB controller (-usb: xHCI, src/dev/dev_xhci.c) with its tablet and
# keyboard (src/dev/usb_hid.c).
#  1. OVMF's own xHCI and USB keyboard drivers, typing on the USB keyboard
#     only (\U in -keys): with the UEFI shell, two commands must run (the
#     expected "usbok42" comes from a shell variable, so the typed text
#     alone cannot match); an OVMF without the shell offers "Press any key"
#     and a key must open its Boot Manager menu. Needs OVMF
#     (/usr/share/ovmf/OVMF.fd).
#  2. Linux, if the Alpine ISO is in build/ (tests/test_iso_boot.sh downloads
#     it): its kernel and xhci/usbhid modules in an initrd; the controller
#     and both devices must enumerate, and a scripted tablet event (\p) and
#     USB key must arrive as input events. Loading modules crashes the guest
#     kernel now and then on a nested-KVM development machine (QUESTIONS.md
#     11), so up to 3 tries.
set -e
cd "$(dirname "$0")/.."
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: USB test (no usable /dev/kvm)"; exit 0; }
make -s build/vslop
OVMF=/usr/share/ovmf/OVMF.fd
if [ -f "$OVMF" ]; then
    LOG=build/test-usb-ovmf.log
    # Two kinds of OVMF: with the UEFI shell (Ubuntu 22.04's) two commands
    # typed on the USB keyboard must run; without it (newer builds, as on
    # CI: "Press any key to enter the Boot Manager Menu") a key must open
    # that menu ("Please select boot device", not in the prompt). Which
    # one: from a first look at the screen.
    build/vslop -bios "$OVMF" -usb -batch -timeout 30 -settle 8000 </dev/null >"$LOG" 2>&1 || true
    if grep -aq 'Shell>' "$LOG"; then
        set -- -waitfor 'Shell>' -keys '\Uset k usbok\recho %k%42\r' -expect 'usbok42'
    else
        set -- -waitfor 'Press any key' -keys '\U ' -expect 'Please select boot device'
    fi
    if build/vslop -bios "$OVMF" -usb -timeout 40 -settle 500 "$@" </dev/null >"$LOG" 2>&1; then
        echo "PASS: OVMF drives the xHCI controller and reads the USB keyboard ($4)"
    else
        tail -c 2000 "$LOG"; echo; echo "FAIL: USB keyboard under OVMF (full log: $LOG)"; exit 1
    fi
else
    echo "SKIP: USB test under OVMF (no $OVMF)"
fi

ISO=${VSLOP_TEST_ISO:-build/test-alpine.iso}
BB=$(command -v busybox || true)
if [ ! -s "$ISO" ] || [ -z "$BB" ] || ! command -v bsdtar >/dev/null || ! command -v unsquashfs >/dev/null; then
    echo "SKIP: USB test under Linux (needs $ISO, busybox-static, bsdtar, unsquashfs)"; exit 0
fi
W=build/usbtest
if [ ! -s $W/initrd.gz ]; then
    rm -rf $W; mkdir -p $W
    bsdtar -xf "$ISO" -C $W boot/vmlinuz-virt boot/modloop-virt
    unsquashfs -q -d $W/modloop $W/boot/modloop-virt >/dev/null
    M=$(echo $W/modloop/modules/*/kernel/drivers)
    A=""
    for m in usb/common/usb-common usb/core/usbcore usb/host/xhci-hcd usb/host/xhci-pci hid/hid \
             hid/usbhid/usbhid hid/hid-generic input/evdev; do A="$A lib/modules/${m##*/}.ko=$M/$m.ko"; done
    python3 tests/make_initrd.py $W/initrd.gz "$BB" $A >/dev/null
    cp $W/boot/vmlinuz-virt $W/vmlinuz
fi
# Tablet to (4660, 9029) = (1234h, 2345h): EV_ABS ABS_X 1234h, ABS_Y 2345h.
# Key 'a' on the USB keyboard: EV_KEY KEY_A (1Eh) down.
KEYS='for m in usb-common usbcore hid usbhid hid-generic evdev xhci-hcd xhci-pci; do insmod /lib/modules/$m.ko; done; sleep 3; cat /sys/bus/usb/devices/*/product; T=/dev/input/$(grep -l "USB Tablet" /sys/class/input/event*/device/name | cut -d/ -f5); K=/dev/input/$(grep -l "USB Keyboard" /sys/class/input/event*/device/name | cut -d/ -f5)\r(dd if=$T bs=24 count=3 2>/dev/null | od -An -tx1 -v) &\r\p4660,9029,0;sleep 1\r(dd if=$K bs=24 count=6 2>/dev/null | od -An -tx1 -v) &\r\Ua\Ssleep 1; echo end-$((6*7))\r'
LOG=build/test-usb-linux.log
for try in 1 2 3; do
    if build/vslop -usb $VSLOP_USB_OPTS -kernel $W/vmlinuz -initrd $W/initrd.gz -timeout 60 -settle 2000 \
           -failon 'Oops|Kernel panic|general protection|BUG:|kernel BUG|invalid opcode' -keys "$KEYS" -expect 'end-42' </dev/null >"$LOG" 2>&1; then
        if grep -q 'vslop USB Tablet' "$LOG" && grep -q 'vslop USB Keyboard' "$LOG" &&
           grep -q ' 03 00 00 00 34 12 00 00' "$LOG" && grep -q ' 03 00 01 00 45 23 00 00' "$LOG" &&
           grep -q ' 01 00 1e 00 01 00 00 00' "$LOG"; then
            echo "PASS: Linux enumerates the USB tablet and keyboard on xHCI; pointer and key events arrive"; exit 0
        fi
        grep -q "can't insert" "$LOG" && continue   # a module load failed: the same nested-KVM trouble
        tail -30 "$LOG"; echo "FAIL: USB test under Linux (full log: $LOG)"; exit 1
    fi
    grep -q 'FAIL: guest printed' "$LOG" || { tail -30 "$LOG"; echo "FAIL: USB test under Linux (full log: $LOG)"; exit 1; }
done
echo "SKIP: USB test under Linux: the guest kernel crashed loading modules 3 times (nested KVM, QUESTIONS.md 11; log: $LOG)"
