#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/ctl/control.* src/ctl/gdbstub.* src/disk/disk_guard.*
# Parked CPUs wait on an event instead of polling (src/ctl/control.c
# "Waiting parked"): tests/test_park_wait.c runs four CPU threads on the
# stub platform (tests/control_stub.h) and checks that every pause, resume,
# CPU 0 request, snapshot, debugger step, held disk write, reset, CPU stop
# and poweroff wakes them (with waits that never time out), that a paused
# CPU looks only a few times a second, and that a change made without a wake
# still gets through. Plain, ASan+UBSan and TSan builds.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/park-wait-test
mkdir -p $B
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -pthread -Isrc"
SRCS="tests/test_park_wait.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX"
run() {   # run NAME [CFLAGS...]
    n=$1; shift
    cc $CF "$@" -o $B/test_park_wait_$n $SRCS
    R=""; case "$*" in *sanitize*) setarch -R true 2>/dev/null && R="setarch -R";; esac
    if ! (cd $B && ASAN_OPTIONS=detect_leaks=0 TSAN_OPTIONS="halt_on_error=1 suppressions=$PWD/../../tests/test_park_wait.tsan" \
          timeout 300 $R ./test_park_wait_$n >$n.log 2>&1); then
        cat $B/$n.log; echo "FAIL: parked CPUs' wait ($n)"; exit 1
    fi
    RESULT="$RESULT; $n: $(tail -n 1 $B/$n.log)"
}
RESULT=""
run plain
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then run asan $SAN; fi
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/probe - 2>/dev/null && setarch -R true 2>/dev/null; then
    run tsan -fsanitize=thread
fi
echo "PASS: parked CPUs wait on an event${RESULT}"
