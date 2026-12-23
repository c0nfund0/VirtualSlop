#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/cmos.* src/dev/pic_pit.* src/dev/dev_ioapic.* tools/guest-agent/*
# The RTC's IRQ 8 in a real Linux guest on KVM (Alpine's kernel, rtc_cmos
# built in): tests/rtc_probe.c in the initramfs waits on /dev/rtc0 for the
# update interrupts `hwclock --hctosys` waits for (Linux runs them on the
# alarm), an RTC wake alarm 3 s ahead, and the periodic interrupt (Linux
# runs that one on a timer of its own); then /proc/interrupts must count
# the first four (3 + 1) on rtc0. Through the I/O APIC (the
# default, -smp 2) and through the PIC (-noapic). Until 0.5 only an
# all-"don't care" alarm rang: uie=0, rtc0 0 (owner's DEV guest on WHP,
# 2026-12-23). Then the Linux clock service (vslop-agent --clock-service,
# tests/test_rtc_clock.py). Needs /dev/kvm, a static busybox, bsdtar, cc -static and
# build/test-alpine.iso (tests/test_iso_boot.sh downloads it); skips
# (exit 0) without them.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: RTC guest (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: RTC guest (needs a static busybox)"; exit 0; }
command -v bsdtar >/dev/null || { echo "SKIP: RTC guest (needs bsdtar)"; exit 0; }
[ -s "$ISO" ] || { echo "SKIP: RTC guest (no $ISO)"; exit 0; }
make -s build/vslop
W=build/rtc-linux
rm -rf $W; mkdir -p $W
cc -static -O1 -Wall -Werror -o $W/rtc_probe tests/rtc_probe.c 2>$W/cc.log || { cat $W/cc.log; echo "SKIP: RTC guest (no static libc to build tests/rtc_probe.c)"; exit 0; }
bsdtar -xf $ISO -C $W boot/vmlinuz-virt
make -s build/vslop-agent
python3 tests/make_initrd.py $W/initrd.gz "$BB" bin/rtc_probe=$W/rtc_probe bin/vslop-agent=build/vslop-agent >/dev/null
KEYS="rtc_probe; grep -a rtc /proc/interrupts | tr -s ' ' | sed 's/^/irq: /'; echo rtc-done-\$((6*7)); poweroff -f\r"
OUT=""
for opt in "-smp 2" "-noapic"; do
    L=$W/log$(echo $opt | tr -d ' -')
    ok=0
    for try in 1 2; do
        # shellcheck disable=SC2086
        build/vslop -m 256 $opt -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -append console=ttyS0 -keys "$KEYS" \
            -timeout 90 -settle 2500 -failon 'Kernel panic|end trace' -expect rtc-done-42 </dev/null >$L 2>&1 && { ok=1; break; }
        echo "  boot $try failed ($opt)"
    done
    [ $ok = 1 ] || { tail -n 30 $L; echo "FAIL: RTC guest did not finish ($opt)"; exit 1; }
    UIE=$(grep -ao 'uie=[0-9]*/3' $L | head -1)
    AL=$(grep -ao 'alarm=[a-z]* [0-9]*' $L | head -1)
    PIE=$(grep -ao 'pie=[0-9]*/16' $L | head -1)
    IRQ=$(grep -a '^irq: ' $L | grep -v 'grep' | head -1 | tr -d '\r')
    CNT=$(echo "$IRQ" | awk '{ s = 0; for (i = 3; i <= NF; i++) if ($i ~ /^[0-9]+$/) s += $i; else break; print s }')
    if [ "$UIE" = uie=3/3 ] && [ "${AL%% *}" = alarm=ok ] && [ "$PIE" = pie=16/16 ] && [ "${CNT:-0}" -ge 4 ]; then
        OUT="$OUT; $opt: $UIE, $AL ms, $PIE, rtc0 $CNT interrupts"
    else
        grep -a 'uie=\|alarm=\|pie=\|irq: \|rtc' $L | head -20
        echo "FAIL: RTC guest ($opt): '$UIE' '$AL' '$PIE' rtc0 '$CNT' (log in $L)"; exit 1
    fi
done
# 3. the clock service (tests/test_rtc_clock.py): requests from a user,
# and the clock moved on after the guest stood still (a snapshot loaded
# 20 s after it was saved)
. tests/free_port.sh; SP=$(free_port); CP=$(free_port)
TOK=rtcclock0123456789abcdef
build/vslop -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -m 256 -append console=ttyS0 \
    -serial tcp:127.0.0.1:$SP -control 127.0.0.1:$CP,token=$TOK -snapdir $W </dev/null >$W/svc.log 2>&1 &
VP=$!
trap 'kill $VP 2>/dev/null || true' EXIT
python3 tests/test_rtc_clock.py 127.0.0.1:$SP 127.0.0.1:$CP $TOK >$W/clock.log 2>&1 && R=0 || R=1
kill $VP 2>/dev/null || true; wait $VP 2>/dev/null || true
[ $R = 0 ] || { cat $W/clock.log; tail -n 20 $W/svc.log; echo "FAIL: RTC guest: the clock service"; exit 1; }
echo "PASS: RTC guest${OUT#;}; $(sed -n 's/^PASS-CLOCK: //p' $W/clock.log)"
