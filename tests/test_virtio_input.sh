#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# virtio-input (-virtio-input: src/dev/dev_virtio_input.c on src/dev/dev_virtio.c)
# and the input routing (src/core/input.c) without a hypervisor:
# tests/test_virtio_input.c drives both devices like Linux's virtio_input
# driver - configuration, keys, tablet, status queue, snapshot - and with
# hostile use; then -profile secure's option checks and devices
# (src/core/profile.c). ASan + UBSan.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/virtio-input-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_virtio_input tests/test_virtio_input.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_virtio_input >$B/log 2>&1 ||
    { cat $B/log; echo "FAIL: virtio-input unit test"; exit 1; }
echo "PASS: virtio-input: $(tail -n 1 $B/log)"
