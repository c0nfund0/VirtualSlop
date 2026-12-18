#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The virtio GPU (-vga virtio: src/dev/dev_virtio_gpu.c on src/dev/dev_virtio.c)
# without a hypervisor: tests/test_virtio_gpu.c drives it like Linux's
# virtio_gpu driver - PCI identity, queues, the 2D commands, formats, the
# cursor, what the windows draw - and with hostile requests (ids, sizes,
# wrapping rectangles, offsets, backing lists, RAM shrinking, short and
# unknown commands, the memory budget and resource limit). ASan + UBSan.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/virtio-gpu-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_virtio_gpu tests/test_virtio_gpu.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_virtio_gpu >$B/log 2>&1 ||
    { cat $B/log; echo "FAIL: virtio GPU unit test"; exit 1; }
echo "PASS: virtio GPU (2D): $(tail -n 1 $B/log)"
