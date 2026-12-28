#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# HD Audio (-audio: src/dev/dev_hda.c) without a hypervisor:
# tests/test_hda.c drives the controller and codec like snd-hda-intel -
# codec discovery, CORB/RIRB, playback, capture, interrupts, snapshot -
# and with hostile descriptor lists, buffers and register writes; then
# -audio's option and -profile secure's refusal. ASan + UBSan. Then
# tests/test_mic.c: the microphone's capture thread (src/host/host_audio.c,
# -mic tone) with real threads - opened only while on and recording,
# closed when either ends - plainly and under TSan.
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

MIC="tests/test_mic.c $MACHINE_SRCS $CTL_SRCS $HOST_POSIX src/host/host_audio.c"
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -pthread -Isrc -o $B/test_mic $MIC
$B/test_mic >$B/mic.log 2>&1 || { cat $B/mic.log; echo "FAIL: the microphone's capture thread"; exit 1; }
echo "PASS: microphone capture thread: $(tail -n 1 $B/mic.log)"
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/tsan-probe - 2>/dev/null && setarch -R $B/tsan-probe 2>/dev/null; then
    cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -pthread -fsanitize=thread -Isrc -o $B/test_mic_tsan $MIC
    TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1" setarch -R $B/test_mic_tsan >$B/mic-tsan.log 2>&1 ||
        { grep -A30 'WARNING: ThreadSanitizer' $B/mic-tsan.log | head -60; tail -5 $B/mic-tsan.log; echo "FAIL: the microphone under TSan"; exit 1; }
    echo "PASS: microphone capture thread under TSan: no data races"
else
    echo "SKIP: TSan run of the microphone (no -fsanitize=thread here)"
fi
