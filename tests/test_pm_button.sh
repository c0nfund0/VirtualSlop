#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_pm.*
# The power button's delayed press and the switch-off deadline
# (src/dev/dev_pm.c) happen once, whichever thread gets there (SEC-016):
# tests/test_pm_button.c under ASan + UBSan, then under TSan.
set -e
cd "$(dirname "$0")/.."
B=build/pm-button-test
rm -rf $B; mkdir -p $B
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -pthread -Isrc"
SRC="tests/test_pm_button.c src/core/snap_fmt.c"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc $CF $SAN -o $B/t $SRC
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 timeout 120 $RUN $B/t >$B/log 2>&1 || { grep -v '^vslop:' $B/log; echo "FAIL: power button timers"; exit 1; }
msg="$(tail -n 1 $B/log)"
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/probe - 2>/dev/null && $RUN $B/probe 2>/dev/null; then
    cc $CF -fsanitize=thread -o $B/t_tsan $SRC
    TSAN_OPTIONS=halt_on_error=1 timeout 120 $RUN $B/t_tsan >$B/tlog 2>&1 || { grep -v '^vslop:' $B/tlog | head -40; echo "FAIL: power button timers under TSan"; exit 1; }
    msg="$msg; TSan clean"
fi
echo "PASS: power button timers: $msg"
