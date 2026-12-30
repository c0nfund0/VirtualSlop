#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: tools/gpup-relay-control/relay_seam.* src/dev/dev_gpupv.*
# test1-relay-control's relay seam (tools/gpup-relay-control/relay_seam.c):
# D3DKMT-shaped calls turned into dev_gpupv.c's guest commands over a fake
# VMBus, answered by a fake host - handles, private data both ways, GPU VA,
# residency, monitored fences, CPU waits, submissions, the fuse. ASan + UBSan.
set -e
cd "$(dirname "$0")/.."
B=build/gpup-relay-test
rm -rf $B; mkdir -p $B
T=tools/gpup-relay-control
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -I$T -o $B/test_relay_seam $T/test_relay_seam.c $T/relay_seam.c src/dev/dev_gpupv.c src/dev/dev_gpupv_present.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_relay_seam >$B/log 2>&1 ||
    { grep -E "FAIL|ERROR|runtime error" $B/log | head -40; tail -n 5 $B/log; echo "FAIL: gpup relay seam (log: $B/log)"; exit 1; }
echo "PASS: gpup relay seam: $(tail -n 1 $B/log)"
