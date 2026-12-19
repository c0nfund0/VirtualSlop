#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The GDB stub (src/ctl/gdbstub.c) without a hypervisor:
#  1. tests/test_gdb.c: packets on the stub platform (tests/control_stub.h),
#     with ASan and UBSan when the compiler has them; the target
#     description it writes is parsed as XML here.
#  2. tests/test_gdb_net.c + stock gdb, when installed: real sockets and
#     threads, tools/vslop_ctl.py gdb-proxy in between, gdb in batch mode
#     reading registers and memory, breaking, stepping, detaching.
#     GDB_WINE=1: also the Windows build of that side (src/host/host_win.c)
#     under Wine, as for tests/test_control_net.sh.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/gdb-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function"
cc $CF $SAN -Isrc -o $B/test_gdb tests/test_gdb.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_gdb $B/target.xml >$B/log 2>&1 || { cat $B/log; echo "FAIL: GDB stub unit test"; exit 1; }
python3 - $B/target.xml <<'PY' || { echo "FAIL: GDB stub target description"; exit 1; }
import sys, xml.dom.minidom
d = xml.dom.minidom.parse(sys.argv[1])
regs = d.getElementsByTagName('reg')
names = [r.getAttribute('name') for r in regs]
assert names[:18] == 'rax rbx rcx rdx rsi rdi rbp rsp r8 r9 r10 r11 r12 r13 r14 r15 rip eflags'.split(), names[:18]
assert names[-7:] == 'k_gs_base cr0 cr2 cr3 cr4 cr8 efer'.split(), names[-7:]
assert sum(int(r.getAttribute('bitsize')) for r in regs) == 608 * 8
PY
UNIT=$(tail -n 1 $B/log)

# AUD-12: gdb-proxy's relay port has no token, so it must bind a literal
# loopback IP only - a name like 127.evil.com must be refused before any bind.
python3 - <<'PY' || { echo "FAIL: gdb-proxy loopback-literal check (AUD-12)"; exit 1; }
import importlib.util, sys
spec = importlib.util.spec_from_file_location("vslop_ctl", "tools/vslop_ctl.py")
m = importlib.util.module_from_spec(spec)
spec.loader.exec_module(m)
for bad in ("127.evil.com:5999", "localhost:5999", "example.com:5999", "10.0.0.1:5999", "8.8.8.8:5999"):
    try:
        m.gdb_proxy("127.0.0.1", "tok", bad)   # must raise before binding anything
        print("FAIL: gdb-proxy accepted", bad); sys.exit(1)
    except m.CtlError:
        pass
print("gdb-proxy: literal-loopback-only check OK")
PY

if ! command -v gdb >/dev/null 2>&1; then
    echo "PASS: GDB stub: $UNIT (no gdb installed: the end-to-end test skipped)"
    exit 0
fi
cc $CF -pthread -Isrc -o $B/test_gdb_net tests/test_gdb_net.c $MACHINE_SRCS $CTL_SRCS $HOST_POSIX

# run_gdb NAME COMMAND...: the guest side is COMMAND CTLPORT TOKEN SECONDS
run_gdb() {
    NAME=$1; shift
    PORTS=$(python3 -c 'import socket
s = [socket.socket() for _ in range(2)]
for x in s: x.bind(("127.0.0.1", 0))
print(" ".join(str(x.getsockname()[1]) for x in s))')
    P1=${PORTS% *}; P2=${PORTS#* }
    TOKEN=gdb-test-$$-token
    "$@" $P1 $TOKEN 120 >$B/net-$NAME.log 2>&1 &
    PID=$!
    python3 tools/vslop_ctl.py 127.0.0.1:$P1 $TOKEN gdb-proxy $P2 >$B/proxy.log 2>&1 &
    PROXY=$!
    trap 'kill $PID $PROXY 2>/dev/null || true' EXIT
    for i in $(seq 300); do grep -q ready $B/net-$NAME.log && grep -q listening $B/proxy.log && break; sleep 0.1; done
    fail() { echo "FAIL: GDB stub with gdb ($NAME): $*"; echo "--- gdb:"; cat $B/gdb.log; echo "--- guest:"; cat $B/net-$NAME.log; echo "--- proxy:"; cat $B/proxy.log; exit 1; }
    timeout 60 gdb -nx -batch \
        -ex 'set pagination off' -ex 'set confirm off' \
        -ex "target remote 127.0.0.1:$P2" \
        -ex 'info threads' \
        -ex 'printf "RIP=%lx\n", $rip' \
        -ex 'x/s 0xffffffff81000100' \
        -ex 'printf "CR3=%lx EFER=%lx\n", $cr3, $efer' \
        -ex 'break *0xffffffff81000040' \
        -ex 'info breakpoints' \
        -ex 'continue' \
        -ex 'printf "AT=%lx\n", $rip' \
        -ex 'stepi' \
        -ex 'printf "STEP=%lx\n", $rip' \
        -ex 'set $rax = 0x1234abcd' \
        -ex 'printf "RAX=%lx\n", $rax' \
        -ex 'monitor phys' \
        -ex 'x/s 0x170100' \
        -ex 'monitor virt' \
        -ex 'monitor v2p ffffffff81000100' \
        -ex 'hbreak *0xffffffff81000060' \
        -ex 'continue' \
        -ex 'printf "HW=%lx\n", $rip' \
        -ex 'thread 2' \
        -ex 'printf "T2PC=%lx\n", $pc' \
        -ex 'delete' \
        -ex 'detach' >$B/gdb.log 2>&1 || fail "gdb exited with an error"
    grep -q 'Thread 2 ' $B/gdb.log || fail "two threads"
    grep -q '^RIP=ffffffff81000000' $B/gdb.log || fail "rip"
    grep -q 'vslop-gdb-test' $B/gdb.log || fail "memory through the page tables"
    grep -q '^CR3=30000 EFER=d01' $B/gdb.log || fail "system registers"
    grep -q 'Breakpoint 1 at 0xffffffff81000040' $B/gdb.log || fail "break"
    grep -q '^AT=ffffffff81000040' $B/gdb.log || fail "stopped at the breakpoint"
    grep -q '^STEP=ffffffff81000041' $B/gdb.log || fail "stepi"
    grep -q '^RAX=1234abcd' $B/gdb.log || fail "register write"
    grep -q 'physical 170100' $B/gdb.log || fail "monitor v2p"
    [ "$(grep -c 'vslop-gdb-test' $B/gdb.log)" -ge 2 ] || fail "physical memory"
    grep -q '^HW=ffffffff81000060' $B/gdb.log || fail "hardware breakpoint"
    grep -q '^T2PC=7c' $B/gdb.log || fail "second CPU"
    grep -q 'Remote target) detached' $B/gdb.log || fail "detach"
    wait $PID || fail "the guest side did not see the end it expected"
    trap - EXIT
    kill $PROXY 2>/dev/null || true
    RESULT="$RESULT; $NAME: $(tail -n 1 $B/net-$NAME.log | tr -d '\r')"
}

RESULT=""
run_gdb linux $B/test_gdb_net
if [ "$GDB_WINE" = 1 ]; then
    command -v wine >/dev/null || { echo "FAIL: GDB_WINE=1 but no wine"; exit 1; }
    x86_64-w64-mingw32-gcc $CF -Isrc -o $B/test_gdb_net.exe tests/test_gdb_net.c $MACHINE_SRCS $CTL_SRCS $HOST_WIN -lws2_32 -lbcrypt
    WINEDEBUG=-all; export WINEDEBUG
    run_gdb windows-wine wine $B/test_gdb_net.exe
fi
echo "PASS: GDB stub: $UNIT; stock gdb through vslop_ctl.py gdb-proxy$RESULT"
