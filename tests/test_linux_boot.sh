#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Boots a real Linux kernel with `vslop -kernel` to a BusyBox shell on the
# serial console, types a command, and checks its output. Exercises the direct
# kernel loader, PIC + PIT interrupt delivery, and two-way serial I/O in
# vslop_core.h. Needs /dev/kvm and a static busybox; skips (exit 0) without.
#
# The kernel is Alpine Linux's "virt" netboot kernel, downloaded once into
# build/ (about 11 MB). Set VSLOP_TEST_KERNEL to use another bzImage.
set -e
cd "$(dirname "$0")/.."
KURL=https://dl-cdn.alpinelinux.org/alpine/v3.20/releases/x86_64/netboot/vmlinuz-virt
K=${VSLOP_TEST_KERNEL:-build/test-vmlinuz}

[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: Linux boot test (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' ||
    { echo "SKIP: Linux boot test (needs a statically linked busybox)"; exit 0; }
make -s build/vslop
if [ ! -s "$K" ]; then
    curl -sSfL -m 300 -o "$K.part" "$KURL" && mv "$K.part" "$K" ||
        { rm -f "$K.part"; echo "SKIP: Linux boot test (could not download a kernel)"; exit 0; }
fi
python3 tests/make_initrd.py build/test-initrd.gz "$BB" >/dev/null

LOG=build/test-linux-boot.log
LOG2=build/test-linux-boot-noapic.log
boot() {  # $1 = log, then extra vslop options
    log=$1; shift
    build/vslop "$@" -kernel "$K" -initrd build/test-initrd.gz -timeout 90 -settle 2500 \
        -failon 'Oops|Kernel panic|general protection fault|BUG: unable to handle' \
        -keys 'echo vslop-$((6*7)); grep -E "timer|ttyS0|LOC" /proc/interrupts; poweroff -f\r' \
        -expect 'vslop-42' </dev/null >"$log" 2>&1
}
# Default: local APIC (hypervisor) and I/O APIC (vslop), found through ACPI;
# two CPUs; "poweroff" switches the machine off through ACPI (S5).
# Then -noapic: the 8259 PIC alone and no ACPI, so the kernel just halts.
# Then, if OVMF is installed, the same kernel started by UEFI firmware
# (-bios), which gets it and the ACPI tables through fw_cfg.
OVMF=/usr/share/ovmf/OVMF.fd
LOG3=build/test-linux-boot-uefi.log
if boot "$LOG" -smp 2 && grep -q 'IO-APIC *2-edge *timer' "$LOG" && grep -q 'Brought up 1 node, 2 CPUs' "$LOG" &&
   grep -q 'ACPI: Interpreter enabled' "$LOG" && grep -q 'guest powered off' "$LOG" &&
   boot "$LOG2" -noapic && grep -q 'XT-PIC *timer' "$LOG2" && grep -q 'guest halted' "$LOG2" &&
   { [ ! -f "$OVMF" ] || { boot "$LOG3" -bios "$OVMF" -smp 2 && grep -q 'efi: EFI v' "$LOG3" &&
                          grep -q 'ACPI: Interpreter enabled' "$LOG3" && grep -q 'guest powered off' "$LOG3"; }; }; then
    # Not a pass/fail condition: whether the kernel managed to time the CPU
    # against the PIT. It rejects the measurement if any poll was delayed,
    # which host scheduling noise causes now and then (often, when this
    # machine is itself a VM); it then runs on a coarser clock.
    grep -q 'Switched to clocksource tsc' "$LOG" && C="TSC calibrated" || C="TSC calibration rejected by the kernel this run"
    [ -f "$OVMF" ] && U=", and through UEFI (OVMF)" || U=" (OVMF not installed: UEFI boot not tried)"
    echo "PASS: Linux boots to a shell with ACPI, the APIC and 2 CPUs, and with the PIC only$U ($(grep -a -o 'Linux version [^ ]*' "$LOG" | head -1); $C)"
else
    tail -n 25 "$LOG" "$LOG2" "$LOG3" 2>/dev/null
    echo "FAIL: Linux boot test (full log: $LOG)"
    exit 1
fi
