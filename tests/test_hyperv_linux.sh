#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/cpu_hyperv.h src/core/options.c src/core/vslop_snap.c
# -hyperv with real guests on KVM (the WHP side is the bench's: see
# docs/HYPERV_ENLIGHTENMENTS.md "Bench experiment"):
#  1. Alpine's kernel with -hyperv: Linux says "Hypervisor detected:
#     Microsoft Hyper-V" and offers hyperv_clocksource_tsc_page; with a
#     named list, -smp 2 and -nested the same, and vslop names what the
#     guest got;
#     without -hyperv, no Hyper-V in the guest.
#  2. Refusals: an unknown feature, a list missing what a feature needs,
#     -noapic with a feature that needs the APIC; -noapic -hyperv on starts
#     with a note instead.
#  3. "snapshot save" is refused while -hyperv is on (bootdemo, control
#     port), and works without it.
# Needs /dev/kvm; part 1 build/test-vmlinuz + build/test-initrd.gz
# (tests/test_linux_boot.sh).
set -e
cd "$(dirname "$0")/.."
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: -hyperv on KVM (no usable /dev/kvm)"; exit 0; }
make -s build/vslop
W=build/hyperv-linux
rm -rf $W; mkdir -p $W
unset DISPLAY WAYLAND_DISPLAY
fails=0
ok() { echo "  ok: $1"; }
bad() { echo "  FAIL: $1"; fails=$((fails + 1)); }

# 1. what Linux sees
if [ -s build/test-vmlinuz ] && [ -s build/test-initrd.gz ]; then
    KEYS='dmesg | grep -E "Hypervisor detected|Hyper-V: "; echo C$(cat /sys/devices/system/clocksource/clocksource0/available_clocksource | tr " " _)C; echo vslop-$((6*7)); poweroff -f\r'
    boot() {   # boot LOG ARGS...
        log=$1; shift
        timeout 120 build/vslop "$@" -kernel build/test-vmlinuz -initrd build/test-initrd.gz -timeout 90 -settle 2500 \
            -failon 'Kernel panic' -keys "$KEYS" -expect 'vslop-42' </dev/null >"$log" 2>&1 || true
    }
    boot $W/on.log -hyperv
    grep -a -q 'Hypervisor detected: Microsoft Hyper-V' $W/on.log && grep -a -q 'Chyperv_clocksource_tsc_page' $W/on.log &&
        grep -q 'vslop: Hyper-V enlightenments: relaxed,vpindex' $W/on.log &&
        ok "-hyperv: Linux detects Hyper-V, has the TSC page clock ($(grep -o 'Hyper-V enlightenments: [a-z,-]*' $W/on.log))" ||
        bad "-hyperv: $(grep -a -E 'Hypervisor detected|enlightenments|^C' $W/on.log | tr '\n' ' ')"
    LIST=relaxed,vpindex,time,synic,stimer,frequencies
    boot $W/list.log -hyperv $LIST -smp 2 -nested
    grep -a -q 'Hypervisor detected: Microsoft Hyper-V' $W/list.log && grep -q "vslop: Hyper-V enlightenments: $LIST\$" $W/list.log &&
        grep -a -q 'vslop-42' $W/list.log &&
        ok "-hyperv $LIST -smp 2 -nested: exactly those, Linux up" || bad "-hyperv $LIST -smp 2 -nested: $(grep -a -E 'Hypervisor detected|enlightenments' $W/list.log | tr '\n' ' ')"
    boot $W/off.log
    ! grep -a -q 'Microsoft Hyper-V' $W/off.log && ! grep -q 'enlightenments' $W/off.log && grep -a -q 'vslop-42' $W/off.log &&
        ok "no -hyperv: no Hyper-V in the guest" || bad "no -hyperv: $(grep -a -E 'Hypervisor detected|enlightenments' $W/off.log)"
    boot $W/noapic.log -noapic -hyperv on
    grep -q 'note: -hyperv: left out synic,stimer,stimer-direct,vapic,ipi,tlbflush' $W/noapic.log &&
        grep -a -q 'Hypervisor detected: Microsoft Hyper-V' $W/noapic.log &&
        ok "-noapic -hyperv on: starts without what needs the APIC, says so" || bad "-noapic -hyperv on: $(grep -a -E 'Hyper|hyperv' $W/noapic.log | head -3 | tr '\n' ' ')"
else
    echo "  skip: part 1 (needs build/test-vmlinuz and build/test-initrd.gz: run tests/test_linux_boot.sh)"
fi

# 2. refusals (before any guest runs)
refused() {   # refused WHAT EXPECTED ARGS...
    what=$1; want=$2; shift 2
    set +e; timeout 20 build/vslop "$@" -fda tests/bootdemo.img -timeout 5 </dev/null >$W/ref.log 2>&1; rc=$?; set -e
    [ $rc != 0 ] && grep -q -- "$want" $W/ref.log && ok "$what: refused ($(grep -m1 -o -- "$want.*" $W/ref.log | cut -c1-70))" ||
        bad "$what: exit $rc, $(head -3 $W/ref.log | tr '\n' ' ')"
}
refused "-hyperv fast" 'unknown feature "fast"' -hyperv fast
refused "-hyperv synic" 'synic needs vpindex' -hyperv synic
refused "-hyperv relaxed,relaxed" 'relaxed named twice' -hyperv relaxed,relaxed
refused "-noapic -hyperv vpindex,synic" 'synic and -noapic: that needs the APIC' -noapic -hyperv vpindex,synic
# -hyperv before a bare disk name (the Linux build's -fda) does not eat it
set +e; timeout 20 build/vslop -hyperv off tests/bootdemo.img -keys 'hi\e' -expect 'vslop test OK' -timeout 20 </dev/null >$W/bare.log 2>&1; rc=$?; set -e
[ $rc = 0 ] && ok "-hyperv off DISK: the disk stays a disk" || bad "-hyperv off DISK: exit $rc $(tail -2 $W/bare.log)"

# 3. snapshot save refused with -hyperv
. tests/free_port.sh
snaptry() {   # snaptry LOG NAME ARGS...: $r = the answer to "snapshot save"
    log=$1; name=$2; shift 2
    PORT=$(free_port); TOK=hyperv-$$-token
    CTL="python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK"
    timeout 60 build/vslop -fda tests/bootdemo.img -snapdir $W "$@" -control 127.0.0.1:$PORT,token=$TOK </dev/null >"$log" 2>&1 &
    pid=$!
    i=0; until $CTL text 2>/dev/null | grep -q 'vslop' || [ $i -ge 100 ]; do sleep 0.1; i=$((i + 1)); done
    $CTL pause >/dev/null 2>&1 || true
    r=$($CTL snapshot save $name 2>&1 || true)
    $CTL poweroff >/dev/null 2>&1 || true
    wait $pid 2>/dev/null || true
}
snaptry $W/snap-on.log hv.snap -hyperv
echo "$r" | grep -q 'ERR snapshot save: Hyper-V enlightenments are on (-hyperv)' && [ ! -e $W/hv.snap ] &&
    ok "-hyperv: snapshot save refused" || bad "-hyperv: snapshot save: $r"
snaptry $W/snap-off.log plain.snap
echo "$r" | grep -q '^OK snapshot saved' && [ -s $W/plain.snap ] && ok "no -hyperv: snapshot saved" || bad "no -hyperv: snapshot save: $r"

[ $fails = 0 ] || { echo "test_hyperv_linux.sh: $fails FAILED"; exit 1; }
echo "test_hyperv_linux.sh: PASS"
