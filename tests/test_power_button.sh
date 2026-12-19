#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_pm.* src/dev/dev_acpi.* src/ctl/control.*
# The ACPI power button (dev_pm.h) and the control port's "shutdown
# [SECONDS]" (control.h), with a real Linux kernel on KVM:
#  1. Linux's ACPI button driver (button.ko) enables the fixed power-button
#     event; "shutdown 30" presses it; a shell loop in the guest - standing
#     in for logind/acpid - sees the kernel count the event and powers off;
#     vslop exits with "guest powered off" well before the 30 s.
#  2. Without that loop, "shutdown 3": the guest ignores the button, so
#     vslop switches the machine off itself after 3 s.
# Needs /dev/kvm, a static busybox, build/test-alpine.iso (for the kernel
# and its button.ko), bsdtar and unsquashfs; skips (exit 0) without.
set -e
cd "$(dirname "$0")/.."
ISO=${VSLOP_TEST_ISO:-build/test-alpine.iso}
BB=$(command -v busybox || true)
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: power button test (no usable /dev/kvm)"; exit 0; }
if [ ! -s "$ISO" ] || [ -z "$BB" ] || ! file -L "$BB" | grep -q 'statically linked' ||
   ! command -v bsdtar >/dev/null || ! command -v unsquashfs >/dev/null; then
    echo "SKIP: power button test (needs $ISO, busybox-static, bsdtar, unsquashfs)"; exit 0
fi
make -s build/vslop
W=build/pwrbtn-test
if [ ! -s $W/initrd.gz ]; then
    rm -rf $W; mkdir -p $W
    bsdtar -xf "$ISO" -C $W boot/vmlinuz-virt boot/modloop-virt
    unsquashfs -q -d $W/modloop $W/boot/modloop-virt 'modules/*/kernel/drivers/acpi/button.ko' >/dev/null
    python3 tests/make_initrd.py $W/initrd.gz "$BB" lib/modules/button.ko=$(echo $W/modloop/modules/*/kernel/drivers/acpi/button.ko) >/dev/null
    mv $W/boot/vmlinuz-virt $W/vmlinuz
    rm -rf $W/boot $W/modloop
fi

. tests/free_port.sh; PORT=$(free_port)
TOK=pwrbtn-$$-token
CTL="python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK"
# run LOG SECONDS GUEST-SCRIPT: boot, wait for "ready-2", "shutdown SECONDS",
# wait for vslop to end; its exit status is left in $LOG.
run() {
    log=$1; sec=$2; script=$3
    build/vslop -kernel $W/vmlinuz -initrd $W/initrd.gz -m 256 -control 127.0.0.1:$PORT,token=$TOK -timeout 90 -waitfor '/ # ' \
        -settle 1500 -failon 'Oops|Kernel panic' -keys "$script" </dev/null >"$log" 2>&1 &
    pid=$!
    i=0
    touch "$log"
    while ! grep -q 'ready-2' "$log" && kill -0 $pid 2>/dev/null && [ $i -lt 600 ]; do sleep 0.1; i=$((i + 1)); done
    t0=$(date +%s)
    $CTL shutdown "$sec" >>"$log" 2>&1 || true
    wait $pid || true
    echo "vslop ran $(( $(date +%s) - t0 )) s after shutdown" >>"$log"
}
# The loop runs in the foreground: the batch run does not end while it waits.
WAITLOOP='insmod /lib/modules/button.ko; echo ready-$((1+1)); while [ "$(tr -s " " </sys/firmware/acpi/interrupts/ff_pwr_btn | cut -d" " -f2)" = 0 ]; do sleep 0.1; done; echo pwrbtn-$((6*7)); poweroff -f\r'
L1=$W/honoured.log
L2=$W/ignored.log
run $L1 30 "$WAITLOOP"
# (printing keeps the screen changing, so the batch run does not end as quiet)
run $L2 3 'insmod /lib/modules/button.ko; echo ready-$((1+1)); while :; do echo tick $(cat /proc/uptime); sleep 0.3; done\r'
if grep -q 'Power Button' $L1 && grep -q 'pwrbtn-42' $L1 && grep -q 'guest powered off' $L1 &&
   ! grep -q 'did not shut down in time' $L1 &&
   grep -q 'did not shut down in time' $L2 && ! grep -q 'pwrbtn-42' $L2; then
    echo "PASS: ACPI power button: Linux saw it and powered off ($(grep -o 'ran [0-9]* s' $L1)); ignored, vslop switched off after 3 s ($(grep -o 'ran [0-9]* s' $L2))"
else
    tail -n 20 $L1 $L2
    echo "FAIL: power button test (logs: $L1, $L2)"
    exit 1
fi
