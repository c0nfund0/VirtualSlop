#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_cpuhp.* src/dev/acpi_cpuhp_aml.h src/core/cpu_throttle.* src/ctl/ctl_cpu.* src/vslop_kvm.c
# A real Linux guest's CPUs changed while it is busy (KVM, Alpine's kernel,
# -smp 2 -max-cpus 4). After each change the guest runs a busy loop per CPU
# for 3 s, and it is held to a quarter of the host throughout, so the test
# does not take the computer over:
#   - `cpu count` up to 4 and down to 1, over and over: the guest's kernel
#     brings each CPU up, and gives it back, and counts it in /proc/cpuinfo
#   - asked while paused: done after the resume
#   - a snapshot taken with 3 CPUs loads into the machine when it has 1
#   - `cpu limit`: the CPU time the VM gets, measured over 2 s, is the
#     limit's; the guest's clock keeps the host's pace meanwhile
#   - a reset has the count asked for last
#   - no stall, lockup, warning or ACPI error in the guest's log
# Needs /dev/kvm, a static busybox, bsdtar, python3 and
# build/test-alpine.iso (tests/test_iso_boot.sh downloads it). Skips
# without. CPU_HOTPLUG_DIR: where its files go (about 280 MB with the
# snapshot; build/ by default). CPU_HOTPLUG_KERNEL: another x86-64 bzImage.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: CPU hot-plug on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: CPU hot-plug on KVM (needs a static busybox)"; exit 0; }
for c in bsdtar python3; do command -v $c >/dev/null || { echo "SKIP: CPU hot-plug on KVM (needs $c)"; exit 0; }; done
[ -s "$ISO" ] || { echo "SKIP: CPU hot-plug on KVM (no $ISO)"; exit 0; }
make -s build/vslop
W=${CPU_HOTPLUG_DIR:-build}/cpu-hotplug-linux
rm -rf "$W"; mkdir -p "$W/snap"
VM=""
trap 'RC=$?; [ -z "$VM" ] || kill $VM 2>/dev/null || true; [ $RC != 0 ] || rm -rf "$W"' EXIT
bsdtar -xf $ISO -C "$W" boot/vmlinuz-virt
KERNEL=${CPU_HOTPLUG_KERNEL:-$W/boot/vmlinuz-virt}
python3 tests/make_initrd.py "$W/initrd.gz" "$BB" >/dev/null

. tests/free_port.sh; PORT=$(free_port); TOK=cpuhotplug$$
ctl() { python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK "$@" 2>&1 || true; }
log() { tr -d '\r' <"$W/run.log"; }
FAILS=0
bad() { echo "FAIL: $*"; FAILS=$((FAILS + 1)); }
want() {   # REPLY PREFIX WHAT
    case "$1" in "$2"*) ;; *) bad "$3: $1";; esac
}
SEEN=0
guest_has() {   # N WHAT: a new "hp-cpus N" line within 20 s
    for i in $(seq 1 40); do
        k=$(log | grep -ac '^hp-cpus')
        [ "$k" -gt "$SEEN" ] && log | grep -a '^hp-cpus' | tail -n 1 | grep -q "^hp-cpus $1 " && { SEEN=$k; return 0; }
        kill -0 $VM 2>/dev/null || break
        sleep 0.5
    done
    bad "$2: the guest does not see $1 CPUs: $(log | grep -a '^hp-cpus' | tail -n 1)"
}
val() { ctl cpu | sed -n "s/^$1 //p"; }
cpus100() { awk "BEGIN{printf \"%d\", ${1:-0} * 100}"; }
tick() { log | sed -n 's/^hp-t \([0-9]*\).*/\1/p' | tail -n 1; }

# the guest: busy loops, and a loop that switches on every CPU it is given
KEYS="busy() { timeout 3 sh -c 'while :; do :; done' & }; echo hp-kernel \$(uname -r)\r\
errs() { dmesg | grep -v mitigation | grep -iE 'stall|lockup|BUG:|WARNING:|Call Trace|ACPI.*Error' >/tmp/e; [ -n \"\$1\" ] && sed 's/^/hp-err /' /tmp/e || grep -c . /tmp/e; }; n=0; S=/sys/devices/system/cpu\r\
while :; do for c in \$S/cpu[1-9]; do [ \"\$(cat \$c/online 2>/dev/null)\" = 0 ] && echo 1 > \$c/online; done; k=\$(grep -c ^processor /proc/cpuinfo); [ \$k = \$n ] || { echo; echo hp-cpus \$k errors \$(errs); errs -v; }; [ \$k = \$n ] || for i in \$(seq \$k); do busy; done; n=\$k; echo hp-t \$(cut -d. -f1 /proc/uptime); sleep 1; done 2>/dev/null\r"
build/vslop -m 192 -smp 2 -max-cpus 4 -kernel "$KERNEL" -initrd "$W/initrd.gz" -snapdir "$W/snap" -control 127.0.0.1:$PORT,token=$TOK \
    -cpu-limit 25 -timeout 115 -settle 2500 -failon 'Kernel panic' -keys "$KEYS" </dev/null >"$W/run.log" 2>&1 &
VM=$!
for i in $(seq 1 60); do log | grep -aq '^hp-cpus 2 ' && break; sleep 1; done
guest_has 2 "at the start"
if [ $FAILS = 0 ]; then
    want "$(ctl cpu count 5)" "ERR cpu count: N is 1 to 4" "too many"
    for n in 4 1 3 2 4 1; do
        want "$(ctl cpu count $n)" "OK cpu: $n CPU" "count $n"
        guest_has $n "count $n"
    done
    ctl pause >/dev/null
    want "$(ctl cpu count 3)" "OK cpu: 1 CPU now, 3 asked for: done when the VM runs again" "asked while paused"
    ctl resume >/dev/null
    guest_has 3 "after the resume"
    ctl pause >/dev/null
    want "$(ctl snapshot save three.snap)" "OK" "a snapshot with 3 CPUs"
    ctl resume >/dev/null
    want "$(ctl cpu count 1)" "OK cpu: 1 CPU" "down to 1"
    guest_has 1 "down to 1"
    ctl pause >/dev/null
    want "$(ctl snapshot load three.snap)" "OK" "the snapshot with 3 CPUs loaded into a machine with 1"
    [ "$(val count)" = 3 ] || bad "after the load: $(val count) CPUs"
    ctl resume >/dev/null
    want "$(ctl cpu count 4)" "OK cpu: 4 CPUs" "the loaded guest goes on"
    guest_has 4 "the loaded guest goes on"
    MEASURED=""
fi
if [ $FAILS = 0 ]; then
    for l in 25 12; do
        n=$((l == 25 ? 3 : 4))
        want "$(ctl cpu limit $l)" "OK cpu: at most $l%" "limit $l"
        lim=$(cpus100 "$(val limit-cpus)")
        want "$(ctl cpu count $n)" "OK cpu: " "count $n under a limit"
        guest_has $n "count $n under a limit"   # and its busy loops start
        sleep 0.4
        a=$(awk '{print $14 + $15}' /proc/$VM/stat); ta=$(date +%s%N); ga=$(tick)
        sleep 2
        b=$(awk '{print $14 + $15}' /proc/$VM/stat); tb=$(date +%s%N)
        sleep 3
        gb=$(tick)
        got=$(( (b - a) * 1000000000 * 100 / $(getconf CLK_TCK) / (tb - ta) ))
        MEASURED="$MEASURED $l%: $got of $lim hundredths of a CPU,"
        # the helpers' own time (screen, timers) is on top; a busy host may give less
        [ $got -le $((lim * 115 / 100 + 8)) ] && [ $got -ge $((lim / 2)) ] || bad "limit $l%: the VM used $got hundredths of a CPU, its limit is $lim"
        [ $((gb - ga)) -ge 3 ] && [ $((gb - ga)) -le 7 ] || bad "limit $l%: the guest's clock went $((gb - ga)) s in 5 s"
    done
    want "$(ctl cpu count 2)" "OK cpu: " "the count under a limit"
    guest_has 2 "the count under a limit"
    want "$(ctl cpu limit off)" "OK cpu: no limit" "no limit"
    want "$(ctl cpu count 3)" "OK cpu: 3" "before the reset"
    guest_has 3 "before the reset"
    log | grep -a '^hp-cpus' | tail -n 1 | grep -q 'errors 0$' || bad "the guest logged errors: $(log | grep -a '^hp-cpus' | tail -n 1)"
    B=$(log | grep -ac 'Brought up .* 3 CPUs' || true)
    ctl reset >/dev/null
    for i in $(seq 1 30); do [ "$(log | grep -ac 'Brought up .* 3 CPUs')" -gt "$B" ] && break; sleep 1; done
    [ "$(val count)" = 3 ] && [ "$(log | grep -ac 'Brought up .* 3 CPUs')" -gt "$B" ] || bad "after a reset: $(val count) CPUs, the guest: $(log | grep -a 'Brought up' | tail -n 1)"
fi
KV=$(log | sed -n 's/^hp-kernel //p' | head -n 1)
kill $VM 2>/dev/null || true; wait $VM 2>/dev/null || true; VM=""
if [ $FAILS != 0 ]; then log | grep -v '^hp-t' | tail -n 60; cp "$W/run.log" build/cpu-hotplug-linux.log 2>/dev/null || true; exit 1; fi
echo "PASS: CPU hot-plug on KVM (Linux $KV): 1 to 4 CPUs added and given back under load, across a pause, a snapshot and a reset;$MEASURED the guest's clock kept pace"
