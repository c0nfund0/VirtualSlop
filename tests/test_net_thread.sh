#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The NAT's sender thread (src/net/net_user.c) under load, no hypervisor:
# tests/test_net_thread.c plays a guest on several "vCPU" threads against
# the e1000e and the NAT, with the real sender thread and loopback sockets,
# connection churn, NAT resets, full sockets and a small buffer budget, and
# checks every byte. Runs:
#   1. optimised, the default load; many connections at once with no resets
#      (the buffer budget runs out: nobody may starve); with no sender
#      thread (-nothread)
#   2. AddressSanitizer + UBSan
#   3. ThreadSanitizer (if the compiler has it and it runs here)
# NET_THREAD_RUNS=N repeats each run N times (default 1).
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
NT_SRCS="$(srcs_except src/net/net_user.c) $HOST_FS_POSIX src/host/sandbox_posix.c"   # host_posix.c is #included; net_user.c: built in the test, with its knobs
B=build/net-thread-test
mkdir -p $B
N=${NET_THREAD_RUNS:-1}
CF="-std=gnu11 -g -Wall -Wextra -Werror -Wno-unused-function -pthread"
fail() { cat $B/log; echo "FAIL: network sender thread: $1"; exit 1; }
# setarch -R: the sanitizers' runtimes do not cope with every address layout here
R=""; setarch -R true 2>/dev/null && R="setarch -R"
cc -O2 $CF -Isrc -o $B/plain tests/test_net_thread.c $NT_SRCS
i=0; while [ $i -lt "$N" ]; do
    $B/plain >$B/log 2>&1 || fail "plain run"
    $B/plain -noreset -active 60 -conns 300 -stall 20 >$B/log 2>&1 || fail "run with the budget exhausted"
    $B/plain -nothread -conns 120 >$B/log 2>&1 || fail "run with no sender thread"
    i=$((i + 1))
done
summary="plain, budget-exhausted and no-thread runs"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
if echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then
    cc -O1 $CF $SAN -Isrc -o $B/asan tests/test_net_thread.c $NT_SRCS
    i=0; while [ $i -lt "$N" ]; do
        ASAN_OPTIONS=detect_leaks=0 $R $B/asan -conns 160 >$B/log 2>&1 || fail "AddressSanitizer run"
        i=$((i + 1))
    done
    summary="$summary, ASan+UBSan"
fi
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/probe - 2>/dev/null && TSAN_OPTIONS=report_bugs=0 $R $B/probe 2>/dev/null; then
    cc -O1 $CF -fsanitize=thread -Isrc -o $B/tsan tests/test_net_thread.c $NT_SRCS
    i=0; while [ $i -lt "$N" ]; do
        TSAN_OPTIONS=halt_on_error=1 $R $B/tsan -conns 80 -maxlen 300000 >$B/log 2>&1 || fail "ThreadSanitizer run"
        i=$((i + 1))
    done
    summary="$summary, ThreadSanitizer"
else
    summary="$summary (no ThreadSanitizer here)"
fi
echo "PASS: network sender thread: $summary ($N each)"
