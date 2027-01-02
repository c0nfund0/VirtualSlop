#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/cpu_hyperv.h src/core/options.c src/core/vslop_snap.c src/core/snap_fmt.*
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
#  3. Snapshots (format 6): "snapshot check" says possible, save and load
#     with -hyperv (bootdemo, control port), format 5 without it; a load
#     refused when the -hyperv features differ (none, or another list);
#     a Linux guest on Hyper-V's clock and synthetic timers, 2 CPUs, saved
#     and loaded live (tests/test_snapshot_linux.sh) and into a vslop
#     started afresh (tests/test_hyperv_snap_linux.py: its clock goes on
#     from the saved time, the timers fire on every CPU).
# Needs /dev/kvm; part 1 build/test-vmlinuz + build/test-initrd.gz
# (tests/test_linux_boot.sh).
set -e
cd "$(dirname "$0")/.."
TIDY="build/hyperv-linux"; . tests/tidy.sh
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

# 3. snapshots with -hyperv (format 6)
. tests/free_port.sh
TOK=hyperv-$$-token
ctlrun() {   # ctlrun LOG "CMD;CMD..." ARGS...: bootdemo (16 MB: small files), paused; $r = each command's answer, one per line
    log=$1; cmds=$2; shift 2
    PORT=$(free_port)
    CTL="python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK"
    timeout 60 build/vslop -fda tests/bootdemo.img -m 16 -snapdir $W "$@" -control 127.0.0.1:$PORT,token=$TOK </dev/null >"$log" 2>&1 &
    pid=$!
    i=0; until $CTL text 2>/dev/null | grep -q 'vslop' || [ $i -ge 100 ]; do sleep 0.1; i=$((i + 1)); done
    $CTL pause >/dev/null 2>&1 || true
    r=$(echo "$cmds" | tr ';' '\n' | while read -r c; do $CTL $c 2>&1 || true; done)
    $CTL poweroff >/dev/null 2>&1 || true
    wait $pid 2>/dev/null || true
}
fmt() { od -An -tu4 -j4 -N4 "$1" | tr -d ' '; }   # a snapshot file's format number
ctlrun $W/snap-on.log "snapshot check;snapshot save hv.snap;snapshot load hv.snap" -hyperv
echo "$r" | grep -q '^OK snapshot possible' && echo "$r" | grep -q '^OK snapshot saved' && echo "$r" | grep -q '^OK snapshot loaded' &&
    [ "$(fmt $W/hv.snap)" = 6 ] && ok "-hyperv: snapshot check says possible; saved (format 6) and loaded" ||
    bad "-hyperv: snapshot check/save/load: $r (format $(fmt $W/hv.snap 2>/dev/null))"
ctlrun $W/snap-off.log "snapshot save plain.snap" -hyperv off
echo "$r" | grep -q '^OK snapshot saved' && [ "$(fmt $W/plain.snap)" = 5 ] && ok "no -hyperv: snapshot saved as format 5 (older vslops load it)" ||
    bad "no -hyperv: snapshot save: $r"
ctlrun $W/ld1.log "snapshot load hv.snap"
echo "$r" | grep -q 'ERR snapshot load: hv.snap: the snapshot was taken with Hyper-V enlightenments on' &&
    ok "a -hyperv snapshot is refused without -hyperv" || bad "a -hyperv snapshot without -hyperv: $r"
ctlrun $W/ld2.log "snapshot load plain.snap" -hyperv
echo "$r" | grep -q 'ERR snapshot load: plain.snap: the snapshot was taken without Hyper-V enlightenments' &&
    ok "a snapshot without -hyperv is refused with it" || bad "a plain snapshot with -hyperv: $r"
ctlrun $W/ld3.log "snapshot load hv.snap" -hyperv relaxed,vpindex,time
echo "$r" | grep -q "ERR snapshot load: .*the snapshot's Hyper-V enlightenments (-hyperv relaxed,vpindex,runtime" &&
    ok "a different -hyperv list is refused, naming both" || bad "a different -hyperv list: $r"
if [ -s build/test-vmlinuz ] && [ -s build/test-initrd.gz ]; then
    # a running Linux on Hyper-V's clock and timers, 2 CPUs: saved, run on, loaded back twice (the
    # Stage V test), then into a vslop started afresh
    SNAP_OPTS="-smp 2 -hyperv" SNAP_AFTER='cat /sys/devices/system/clocksource/clocksource0/current_clocksource; grep HVS /proc/interrupts' \
        SNAP_AFTER_RX='hyperv_clocksource_tsc_page.*HVS:' sh tests/test_snapshot_linux.sh >$W/live.log 2>&1 &&
        ok "Linux -hyperv -smp 2: $(grep -a 'PASS' $W/live.log | cut -c1-110)" || { bad "Linux -hyperv -smp 2:"; tail -20 $W/live.log; }
    D=$W/cold; mkdir -p $D
    coldrun() {   # coldrun PHASE: a fresh vslop with -hyperv, the .py's PHASE against it
        SP=$(free_port); CP=$(free_port)
        timeout 120 build/vslop -kernel build/test-vmlinuz -initrd build/test-initrd.gz -smp 2 -m 256 -hyperv -append console=ttyS0 \
            -serial tcp:127.0.0.1:$SP -control 127.0.0.1:$CP,token=$TOK -snapdir $D </dev/null >$D/$1-vslop.log 2>&1 &
        vp=$!
        python3 tests/test_hyperv_snap_linux.py $1 127.0.0.1:$SP 127.0.0.1:$CP $TOK $D/state >$D/$1.log 2>&1; rc=$?
        kill $vp 2>/dev/null; wait $vp 2>/dev/null
        return $rc
    }
    rm -f $D/s1
    if coldrun save && sleep 3 && coldrun load; then ok "$(grep -a PASS $D/load.log | cut -c7-200)"
    else bad "-hyperv across a cold start:"; tail -5 $D/save.log $D/load.log $D/load-vslop.log; fi
    rm -f $D/s1
fi
rm -f $W/hv.snap $W/plain.snap

[ $fails = 0 ] || { echo "test_hyperv_linux.sh: $fails FAILED"; exit 1; }
echo "test_hyperv_linux.sh: PASS"
