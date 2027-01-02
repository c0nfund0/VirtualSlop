#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# A crashed machine keeps vslop running (WP-G, SECURITY.md SEC-009), on KVM:
#  1. tests/crash_mmio.S makes KVM's instruction emulator fail (PCMPESTRI on
#     the I/O APIC's page: KVM_EXIT_INTERNAL_ERROR). With -on-crash exit
#     vslop ends at once with exit code 2, as before WP-G.
#  2. The same with -control (-on-crash defaults to stop; -smp 2, so the
#     second CPU parks too): the process stays; `stat` starts with
#     "crashed: KVM internal error ..."; `resume` is refused; regs, read,
#     text, screen (PNG) and snapshot save work; `reset` starts the guest
#     again (it crashes again the same way: a fresh crash, reported again);
#     `poweroff` ends vslop with a nonzero exit code (2).
#  3. VSLOP_DEBUG=crashtest through the control port's `debug` (a simulated
#     unhandled exit) on bootdemo: crashed; `reset` brings it back running
#     (the hook fires once per debug change), `stat` no longer says crashed,
#     and `poweroff` then exits 0.
# Needs /dev/kvm, gcc -m16, ld, python3. Skips (exit 0) without them.
set -e
cd "$(dirname "$0")/.."
TIDY="build/crashtest"; . tests/tidy.sh
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: crashed state on KVM (no usable /dev/kvm)"; exit 0; }
command -v python3 >/dev/null || { echo "SKIP: crashed state on KVM (needs python3)"; exit 0; }
make -s build/vslop
W=build/crashtest
rm -rf $W; mkdir -p $W
gcc -m16 -c tests/crash_mmio.S -o $W/crash.o 2>/dev/null &&
    ld -m elf_i386 -Ttext 0x7C00 --oformat binary -o $W/crash.img $W/crash.o 2>/dev/null ||
    { echo "SKIP: crashed state on KVM (cannot assemble tests/crash_mmio.S: needs gcc -m16 and ld)"; rm -rf $W; exit 0; }
truncate -s 1474560 $W/crash.img
cp tests/bootdemo.img $W/bootdemo.img
unset DISPLAY WAYLAND_DISPLAY
fails=0
ok() { echo "  ok: $1"; }
bad() { echo "  FAIL: $1"; fails=$((fails + 1)); }

# 1. -on-crash exit: the old behaviour
set +e
timeout 30 build/vslop -fda $W/crash.img -on-crash exit </dev/null >$W/exit.log 2>&1
rc=$?
set -e
if [ $rc = 2 ] && grep -q 'internal error' $W/exit.log; then ok "-on-crash exit: vslop ended, exit code 2"
else bad "-on-crash exit: exit code $rc"; cat $W/exit.log; fi

. tests/free_port.sh; PORT=$(free_port)
TOK=crash-$$-token
CTL="python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK"
start() {   # start LOG ARGS...: vslop in the background, $pid; waits for the control port
    log=$1; shift
    timeout 120 build/vslop "$@" -control 127.0.0.1:$PORT,token=$TOK </dev/null >"$log" 2>&1 &
    pid=$!
    i=0
    until $CTL help >/dev/null 2>&1 || [ $i -ge 100 ]; do sleep 0.1; i=$((i + 1)); done
}
wait_stat() {   # wait_stat PATTERN: until stat matches (10 s)
    i=0
    until $CTL stat 2>/dev/null | grep -q "$1" || [ $i -ge 100 ]; do sleep 0.1; i=$((i + 1)); done
    $CTL stat 2>/dev/null | grep -q "$1"
}

# 2. a real crash: KVM's emulator gives up
start $W/stop.log -fda $W/crash.img -smp 2 -snapdir $W
if wait_stat '^crashed: KVM internal error, suberror 1 (instruction emulation failed)'; then ok "stat: $($CTL stat | head -1)"
else bad "stat does not say crashed"; $CTL stat || true; fi
kill -0 $pid 2>/dev/null && ok "the process is still there" || bad "vslop ended"
$CTL stat | grep -q '^paused 1, 2 CPUs' && ok "stat: paused, 2 CPUs" || bad "stat: not paused"
r=$($CTL resume 2>&1 || true)
echo "$r" | grep -q '^ERR crashed' && ok "resume refused" || bad "resume: $r"
$CTL regs | grep -q 'cs 0008' && ok "regs (protected mode, CS 08h)" || bad "regs"
$CTL read 7c00 2 | grep -qi 'fa' && ok "read" || bad "read"
$CTL text | grep -q 'crash test: about to touch' && ok "text screen" || bad "text"
$CTL screen $W/shot.png >/dev/null && [ "$(head -c 4 $W/shot.png | tail -c 3)" = PNG ] && ok "screen (PNG)" || bad "screen"
$CTL snapshot save crashed.snap >/dev/null && [ -s $W/crashed.snap ] && ok "snapshot save" || bad "snapshot save"
r=$($CTL snapshot load crashed.snap 2>&1 || true)
echo "$r" | grep -q 'ERR snapshot load: the machine crashed' && ok "snapshot load refused" || bad "snapshot load: $r"
r=$($CTL reset 2>&1 || true)
echo "$r" | grep -q '^OK reset (was crashed)' && ok "reset" || bad "reset: $r"
i=0; until [ "$(grep -c 'CRASHED:' $W/stop.log)" -ge 2 ] || [ $i -ge 100 ]; do sleep 0.1; i=$((i + 1)); done
[ "$(grep -c 'CRASHED:' $W/stop.log)" -ge 2 ] && wait_stat '^crashed:' && ok "after reset the guest ran and crashed again" ||
    bad "no second crash after reset"
$CTL poweroff >/dev/null || true
set +e; wait $pid; rc=$?; set -e
[ $rc = 2 ] && ok "poweroff while crashed: exit code 2" || bad "poweroff while crashed: exit code $rc"
grep -q 'ended while crashed' $W/stop.log && ok "console: ended while crashed" || bad "no 'ended while crashed'"

# 3. the debug hook, and a reset that recovers
start $W/hook.log -fda $W/bootdemo.img
sleep 1
$CTL debug crashtest >/dev/null
if wait_stat '^crashed: Unhandled KVM exit reason .* (simulated: VSLOP_DEBUG=crashtest)'; then ok "crashtest: $($CTL stat | head -1)"
else bad "crashtest did not crash"; fi
$CTL reset >/dev/null
sleep 1
if $CTL stat | grep -q '^paused 0' && ! $CTL stat | grep -q '^crashed'; then ok "reset recovered: running"
else bad "still crashed after reset"; $CTL stat | head -2; fi
$CTL text | grep -q 'vslop test' && ok "bootdemo runs again" || bad "bootdemo screen after reset"
$CTL poweroff >/dev/null || true
set +e; wait $pid; rc=$?; set -e
[ $rc = 0 ] && ok "poweroff after recovery: exit code 0" || bad "poweroff after recovery: exit code $rc"

if [ $fails = 0 ]; then
    echo "PASS: crashed state on KVM (real emulation failure, debug hook; control port, reset, exit codes)"
    rm -rf $W
else
    echo "FAIL: crashed state on KVM: $fails checks (logs in $W)"
    exit 1
fi
