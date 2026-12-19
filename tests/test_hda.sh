#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# HD Audio (-audio: src/dev/dev_hda.c) without a hypervisor:
# tests/test_hda.c drives the controller and codec like snd-hda-intel -
# codec discovery, CORB/RIRB, playback, capture, interrupts, snapshot -
# and with hostile descriptor lists, buffers and register writes; then
# -audio's option and -profile secure's refusal. ASan + UBSan.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/hda-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_hda tests/test_hda.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_hda >$B/log 2>&1 ||
    { cat $B/log; echo "FAIL: HD Audio unit test"; exit 1; }
echo "PASS: HD Audio: $(tail -n 1 $B/log)"
