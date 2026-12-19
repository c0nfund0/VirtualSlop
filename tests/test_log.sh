#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The logger (vlog(), log_once(), log_limit(), log_debug() in
# src/core/log.c): tests/test_log.c on the stub platform, with ASan and
# UBSan, then with TSan for the threads racing on one log_once().
# covers: src/core/log.c src/core/log.h src/core/base.c
set -e
cd "$(dirname "$0")/.."
B=build/log-test
rm -rf $B; mkdir -p $B
. tests/srcs.sh
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -pthread -Isrc"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc $CF $SAN -o $B/test_log tests/test_log.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_log $B/stderr.txt >$B/log 2>&1 || { cat $B/log $B/stderr.txt; echo "FAIL: logger unit test"; exit 1; }
msg="$(tail -n 1 $B/log)"
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/probe - 2>/dev/null && $RUN $B/probe 2>/dev/null; then
    cc $CF -fsanitize=thread -o $B/test_log_tsan tests/test_log.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
    TSAN_OPTIONS=halt_on_error=1 $RUN $B/test_log_tsan $B/stderr-tsan.txt >$B/tlog 2>&1 || { cat $B/tlog; echo "FAIL: logger under TSan"; exit 1; }
    msg="$msg; TSan clean"
fi
echo "PASS: $msg"
