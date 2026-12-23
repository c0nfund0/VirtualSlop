#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/cmos.*
# The CMOS RTC's interrupts with an injected clock (tests/test_rtc.c):
# status C, IRQ 8's level, the periodic and update-ended interrupts, and the
# alarm as Linux sets it for hwclock. ASan + UBSan.
set -e
cd "$(dirname "$0")/.."
B=build/rtc-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -o $B/test_rtc tests/test_rtc.c src/dev/cmos.c src/core/snap_fmt.c 2>$B/cc.log ||
    { cat $B/cc.log; echo "FAIL: RTC unit test (build)"; exit 1; }
$B/test_rtc >$B/log 2>&1 || { cat $B/log; echo "FAIL: RTC unit test"; exit 1; }
echo "PASS: RTC: $(tail -n 1 $B/log)"
