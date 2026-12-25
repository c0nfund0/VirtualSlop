#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/linux_boot.* src/dev/pic_pit.* src/dev/uart.* src/dev/cmos.* src/dev/dev_acpi.* src/dev/dev_pm.*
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
        -keys 'echo vslop-$((6*7)); echo x2apic-cpus-$(grep -c -w x2apic /proc/cpuinfo); grep -E "timer|ttyS0|LOC" /proc/interrupts; poweroff -f\r' \
        -expect 'vslop-42' </dev/null >"$log" 2>&1
}
# Default: local APIC (hypervisor) and I/O APIC (vslop), found through ACPI;
# two CPUs; "poweroff" switches the machine off through ACPI (S5).
# x2APIC is on by default: both CPUs show it in CPUID (Linux itself stays
# in xAPIC mode: no interrupt remapping); -x2apic off: neither does.
# Then -noapic: the 8259 PIC alone and no ACPI, so the kernel just halts.
# Then, if OVMF is installed, the same kernel started by UEFI firmware
# (-bios), which gets it and the ACPI tables through fw_cfg.
OVMF=/usr/share/ovmf/OVMF.fd
LOG3=build/test-linux-boot-uefi.log
LOG4=build/test-linux-boot-nox2apic.log
if boot "$LOG" -smp 2 && grep -q 'IO-APIC *2-edge *timer' "$LOG" && grep -q 'Brought up 1 node, 2 CPUs' "$LOG" &&
   grep -q 'ACPI: Interpreter enabled' "$LOG" && grep -q 'guest powered off' "$LOG" && grep -q 'x2apic-cpus-2' "$LOG" &&
   boot "$LOG4" -smp 2 -x2apic off && grep -q 'Brought up 1 node, 2 CPUs' "$LOG4" && grep -q 'x2apic-cpus-0' "$LOG4" &&
   grep -q 'guest powered off' "$LOG4" &&
   boot "$LOG2" -noapic && grep -q 'XT-PIC *timer' "$LOG2" && grep -q 'guest halted' "$LOG2" &&
   { [ ! -f "$OVMF" ] || { boot "$LOG3" -bios "$OVMF" -smp 2 && grep -q 'efi: EFI v' "$LOG3" &&
                          grep -q 'ACPI: Interpreter enabled' "$LOG3" && grep -q 'guest powered off' "$LOG3" &&
                          ! grep -q 'no compatible bridge window' "$LOG3"; }; }; then
    # Not a pass/fail condition: whether the kernel managed to time the CPU
    # against the PIT. It rejects the measurement if any poll was delayed,
    # which host scheduling noise causes now and then (often, when this
    # machine is itself a VM); it then runs on a coarser clock.
    grep -q 'Switched to clocksource tsc' "$LOG" && C="TSC calibrated" || C="TSC calibration rejected by the kernel this run"
    [ -f "$OVMF" ] && U=", and through UEFI (OVMF)" || U=" (OVMF not installed: UEFI boot not tried)"
    echo "PASS: Linux boots to a shell with ACPI, the APIC and 2 CPUs (x2APIC in CPUID, and not with -x2apic off), and with the PIC only$U ($(grep -a -o 'Linux version [^ ]*' "$LOG" | head -1); $C)"
else
    tail -n 25 "$LOG" "$LOG4" "$LOG2" "$LOG3" 2>/dev/null
    echo "FAIL: Linux boot test (full log: $LOG)"
    exit 1
fi

# The MP table (src/dev/dev_ioapic.c) alone, without ACPI: Alpine's "virt"
# kernel has no MP table parser (CONFIG_X86_MPPARSE), so this needs
# Ubuntu's kernel, as tests/test_tpm_ppi_linux.sh does (build/ubk/vmlinuz,
# or VSLOP_MP_KERNEL=bzImage). 4 CPUs (I/O APIC id 4) and 16 (id 0: no
# free 4-bit id left) must all come up from the MP table.
MK=${VSLOP_MP_KERNEL:-build/ubk/vmlinuz}
if [ -s "$MK" ]; then
    for n in 4 16; do
        L=build/test-linux-boot-mptable-$n.log
        [ $n = 4 ] && ID=4 || ID=0
        if build/vslop -smp $n -append "console=ttyS0 acpi=off" -kernel "$MK" -initrd build/test-initrd.gz -timeout 120 -settle 2500 \
               -failon 'Oops|Kernel panic|general protection fault|BUG: unable to handle' \
               -keys 'echo vslop-$((6*7)); poweroff -f\r' -expect 'vslop-42' </dev/null >"$L" 2>&1 &&
           grep -a -q 'Intel MultiProcessor Specification v1.4' "$L" && ! grep -a -q 'MPTABLE: checksum error' "$L" &&
           grep -a -q "IOAPIC\[0\]: apic_id $ID," "$L" && grep -a -q "Brought up 1 node, $n CPUs" "$L"; then :; else
            tail -n 25 "$L"; echo "FAIL: Linux does not find $n CPUs through the MP table (acpi=off; log $L)"; exit 1
        fi
    done
    echo "PASS: Linux with acpi=off finds 4 and 16 CPUs and the I/O APIC through the MP table"
else
    echo "SKIP: MP table boot (needs a kernel with CONFIG_X86_MPPARSE in $MK; see tests/test_tpm_ppi_linux.sh)"
fi
