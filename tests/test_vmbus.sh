#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/vmbus.* src/dev/dev_gpupv.* src/dev/dev_acpi.c src/core/vslop_snap_dev.c
# The VMBus host (src/dev/vmbus.c) and the GPU-PV logging device
# (src/dev/dev_gpupv.c, VSLOP_DEBUG=gpup) without a hypervisor:
# tests/test_vmbus.c is a fake guest - version negotiation, offers, GPADLs,
# open, ring traffic with wraparound, the device's completions, close,
# teardown, unload - with hostile input at each step. ASan + UBSan.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/vmbus-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_vmbus tests/test_vmbus.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_vmbus >$B/log 2>&1 ||
    { grep -E "FAIL|ERROR|runtime error" $B/log | head -40; tail -n 5 $B/log; echo "FAIL: vmbus unit test (log: $B/log)"; exit 1; }
echo "PASS: vmbus: $(tail -n 1 $B/log)"
