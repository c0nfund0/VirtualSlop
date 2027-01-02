#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/vslop_snap.c src/core/snap_fmt.* src/vslop_kvm.c src/ctl/control.c tests/nested_svm.S
# Snapshots with a hypervisor running in the guest (-nested, format 7) on
# KVM, with tests/nested_svm.S - a boot floppy that is a tiny AMD-V
# hypervisor (the guest is the third level when this machine is itself a
# VM):
#  1. While its SVM is on and idle (EFER.SVME, VM_HSAVE_PA): "snapshot
#     check" says possible, the save works (format 7), and a vslop started
#     afresh loads it - the load tried on CPUs whose own guest already has
#     SVM on - and the guest goes on: its SVM state is still there, it
#     runs a nested guest (VMRUN, #VMEXIT by VMMCALL).
#  2. While that nested guest runs (its second VMRUN, waiting on the RTC
#     in guest mode): saved, loaded into another fresh vslop, and the
#     nested guest finishes and returns to its hypervisor ("done ok").
#  3. Refusals that change nothing: the second snapshot with its nested
#     VMCB's ASID made 0 (KVM refuses the state; registers as before and
#     the guest goes on), with its nested-state block's size field wrong
#     (damaged), and in a vslop without -nested.
# Needs /dev/kvm on an AMD host whose kvm_amd has nested=1, gcc -m16 and
# ld; skips without. (Intel: the VMX side of the code is the same apart
# from KVM's own format; no VMX test guest is written.)
set -e
cd "$(dirname "$0")/.."
TIDY="build/nested-snap"; . tests/tidy.sh
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: nested snapshots (no usable /dev/kvm)"; exit 0; }
grep -q -w svm /proc/cpuinfo || { echo "SKIP: nested snapshots (not an AMD-V host; the test guest is AMD's)"; exit 0; }
case "$(cat /sys/module/kvm_amd/parameters/nested 2>/dev/null)" in 1|Y) ;; *) echo "SKIP: nested snapshots (kvm_amd nested=0)"; exit 0;; esac
make -s build/vslop
W=build/nested-snap
rm -rf $W; mkdir -p $W
unset DISPLAY WAYLAND_DISPLAY
gcc -m16 -c tests/nested_svm.S -o $W/s.o 2>/dev/null && ld -m elf_i386 -Ttext 0x7C00 --oformat binary -o $W/s.img $W/s.o 2>/dev/null ||
    { echo "SKIP: nested snapshots (gcc -m16 / ld cannot build tests/nested_svm.S)"; exit 0; }
truncate -s 1474560 $W/s.img
fails=0
ok() { echo "  ok: $1"; }
bad() { echo "  FAIL: $1"; fails=$((fails + 1)); }
. tests/free_port.sh
TOK=nested-snap-$$-token
PID=
start() {   # start LOG ARGS...: a vslop on the test floppy, its control port in $CTL
    log=$1; shift
    PORT=$(free_port)
    CTL="timeout 30 python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK"
    timeout 120 build/vslop -m 16 -fda $W/s.img -snapdir $W "$@" -control 127.0.0.1:$PORT,token=$TOK </dev/null >"$log" 2>&1 &
    PID=$!
    i=0; until $CTL version >/dev/null 2>&1 || [ $i -ge 100 ]; do sleep 0.1; i=$((i + 1)); done
}
stop() { $CTL poweroff >/dev/null 2>&1 || true; wait $PID 2>/dev/null || true; }
trap 'kill $PID 2>/dev/null || true' EXIT
waitfor() {   # waitfor TEXT SECONDS: the screen shows TEXT
    i=0; until $CTL text 2>/dev/null | grep -q "$1" || [ $i -ge $(($2 * 10)) ]; do sleep 0.1; i=$((i + 1)); done
    $CTL text 2>/dev/null | grep -q "$1"
}
fmt() { od -An -tu4 -j4 -N4 "$1" | tr -d ' '; }

# 1. SVM on, idle
start $W/a.log -nested
if waitfor 'nested test: SVM idle' 10; then
    $CTL pause >/dev/null
    r=$($CTL snapshot check 2>&1 || true)
    [ "$r" = "OK snapshot possible" ] && ok "SVM idle: snapshot check: $r" || bad "SVM idle: snapshot check: $r"
    r=$($CTL snapshot save idle.snap 2>&1 || true)
    efer=$($CTL regs | grep -o 'efer [0-9a-f]*')
    [ "${r#OK snapshot saved}" != "$r" ] && [ "$(fmt $W/idle.snap)" = 7 ] && [ "$efer" = "efer 0000000000001000" ] &&
        ok "SVM idle: saved, format 7 ($efer)" || bad "SVM idle: $r / format $(fmt $W/idle.snap 2>/dev/null) / $efer"
elif $CTL text | grep -q 'nested test: none'; then
    echo "SKIP: nested snapshots (the guest sees no SVM: -nested off on this host)"; stop; exit 0
else
    bad "the test guest did not start: $($CTL text | grep nested)"
fi
stop

# 1b. into a fresh vslop (whose guest has set SVM up itself by then: the load replaces it)
start $W/b.log -nested
waitfor 'nested test: SVM idle' 10 || true
$CTL pause >/dev/null
r=$($CTL snapshot load idle.snap 2>&1 || true)
$CTL resume >/dev/null
if [ "${r#OK snapshot loaded}" != "$r" ] && waitfor 'nested test: L2 waits' 15; then
    ok "SVM idle: loaded afresh; the guest's SVM state held, its nested guest runs"
    # 2. a nested guest running (its second VMRUN, in guest mode)
    $CTL pause >/dev/null
    r=$($CTL snapshot save l2.snap 2>&1 || true)
    scr=$($CTL text)
    if echo "$scr" | grep -q 'done ok'; then
        bad "nested guest: it had finished before the save (the test was too slow)"
    else
        [ "${r#OK snapshot saved}" != "$r" ] && [ "$(fmt $W/l2.snap)" = 7 ] &&
            ok "nested guest running: saved (format 7)" || bad "nested guest running: $r"
    fi
else
    bad "SVM idle: load: $r; screen: $($CTL text | grep nested | tr '\n' '|')"
fi
stop

# the second snapshot made hostile: the nested VMCB's ASID 0 (KVM refuses it), and the
# nested-state block's own size field wrong (vslop refuses it)
python3 - "$W/l2.snap" "$W/asid0.snap" "$W/size.snap" <<'EOF' || bad "could not make the hostile copies"
import struct, sys
b = bytearray(open(sys.argv[1], 'rb').read())
i = 20
while i < len(b):
    tag, n = struct.unpack_from('<IQ', b, i)
    if tag == int.from_bytes(b'CPU0', 'little') and struct.unpack_from('<I', b, i + 12)[0] == 0:
        break
    i += 12 + n
p = i + 12 + 4 + 16 * 8 + 2 * 8 + 6 * 8 + 8 * 16 + 2 * 8 + 2 * 2 + 6 * 8 + 1 + 1 + 8
nm, = struct.unpack_from('<I', b, p); p += 4 + nm * 12
for _ in range(3):
    k, = struct.unpack_from('<I', b, p); p += 4 + k
nx, = struct.unpack_from('<I', b, p); p += 4 + nx * 12
nn, = struct.unpack_from('<I', b, p); p += 4
assert nn == 128 + 4096 and struct.unpack_from('<H', b, p + 2)[0] == 1, (nn, b[p:p + 8])
a = bytearray(b); struct.pack_into('<I', a, p + 128 + 0x58, 0)      # vmcb12 control: guest ASID
open(sys.argv[2], 'wb').write(a)
s = bytearray(b); struct.pack_into('<I', s, p + 4, 128)             # kvm_nested_state.size
open(sys.argv[3], 'wb').write(s)
EOF

# 2b and 3: the refusals first, then the good one, all into one fresh vslop
start $W/c.log -nested
waitfor 'nested test: SVM idle' 10 || true
$CTL pause >/dev/null
before=$($CTL regs)
r=$($CTL snapshot load asid0.snap 2>&1 || true)
echo "$r" | grep -q 'KVM refused the state of the hypervisor that ran in the guest' && echo "$r" | grep -q 'nothing was changed' &&
    [ "$($CTL regs)" = "$before" ] && ok "a VMCB KVM refuses: load refused, registers as before ($(echo "$r" | cut -c1-90)...)" ||
    bad "a VMCB KVM refuses: $r"
r=$($CTL snapshot load size.snap 2>&1 || true)
echo "$r" | grep -q 'nested virtualization state is damaged' && [ "$($CTL regs)" = "$before" ] &&
    ok "a wrong size field: refused as damaged" || bad "a wrong size field: $r"
r=$($CTL snapshot load l2.snap 2>&1 || true)
$CTL resume >/dev/null
[ "${r#OK snapshot loaded}" != "$r" ] && waitfor 'nested test: done ok' 15 &&
    ok "nested guest running: loaded afresh, it finished and returned to its hypervisor (done ok)" ||
    bad "nested guest running: load: $r; screen: $($CTL text | grep nested | tr '\n' '|')"
stop

# 3b. without -nested
start $W/d.log
$CTL pause >/dev/null
before=$($CTL regs)
r=$($CTL snapshot load l2.snap 2>&1 || true)
echo "$r" | grep -q 'start it with -nested' && [ "$($CTL regs)" = "$before" ] &&
    ok "without -nested: refused, nothing changed" || bad "without -nested: $r"
stop

if [ $fails = 0 ]; then
    echo "PASS: nested snapshots on KVM (SVM idle and a nested guest running, each saved and loaded into a fresh vslop; refusals change nothing)"
    rm -rf $W
else
    echo "FAIL: nested snapshots on KVM: $fails checks (logs in $W)"
    exit 1
fi
