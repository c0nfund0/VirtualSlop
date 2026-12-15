#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Boots Alpine Linux's installer ISO the way a user would - the built-in BIOS,
# El Torito, ISOLINUX - to the login prompt on the VGA text console, logs in
# with the keyboard and runs commands that show the CD (IDE/ATAPI), PCI and
# interrupts in use. Exercises nearly the whole machine. Needs a usable
# /dev/kvm; downloads the ISO (about 64 MB) into build/ once.
#
# Not part of `make test`: on a development machine that is itself a VM,
# nested KVM can corrupt the guest kernel while it loads modules (see
# docs/QUESTIONS.md), which this boot does many times. CI runs it.
set -e
cd "$(dirname "$0")/.."
URL=https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/x86_64/alpine-virt-3.20.8-x86_64.iso
ISO=${VSLOP_TEST_ISO:-build/test-alpine.iso}

[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: ISO boot test (no usable /dev/kvm)"; exit 0; }
make -s build/vslop
if [ ! -s "$ISO" ]; then
    curl -sSfL -m 600 -o "$ISO.part" "$URL" && mv "$ISO.part" "$ISO" ||
        { rm -f "$ISO.part"; echo "SKIP: ISO boot test (could not download the ISO)"; exit 0; }
fi

LOG=build/test-iso-boot.log
if build/vslop -cdrom "$ISO" -boot d -m 512 -timeout 120 -settle 3000 -waitfor 'login:' -failon 'Call Trace:' \
       -keys 'root\rgrep -c -E "ata_piix|IO-APIC" /proc/interrupts; ls /sys/bus/pci/devices; mount | grep -c iso9660; echo vslop-$((6*7))\r' \
       -expect 'vslop-42' >"$LOG" 2>&1; then
    echo "PASS: Alpine ISO boots through the BIOS to a login and a shell"
else
    tail -30 "$LOG"
    echo "FAIL: ISO boot test (full log: $LOG)"
    exit 1
fi
