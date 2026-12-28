#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The virtio GPU (-vga virtio: src/dev/dev_virtio_gpu.c on src/dev/dev_virtio.c)
# without a hypervisor: tests/test_virtio_gpu.c drives it like Linux's
# virtio_gpu driver - PCI identity, queues, the 2D commands, formats, the
# cursor, what the windows draw - and with hostile requests (ids, sizes,
# wrapping rectangles, offsets, backing lists, RAM shrinking, short and
# unknown commands, the memory budget and resource limit); then -gpu3d
# venus's blobs (tests/test_virtio_gpu.c, VGPU_BLOB). ASan + UBSan.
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
# -gpu3d venus (blobs, context types, the host-visible region), hostile
# requests included: built with -DVGPU_BLOB, its own machine (the region's
# BAR exists from registration).
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -DVGPU_BLOB -Isrc -o $B/test_virtio_gpu_blob tests/test_virtio_gpu.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_virtio_gpu_blob >$B/blob.log 2>&1 ||
    { cat $B/blob.log; echo "FAIL: virtio GPU blob unit test"; exit 1; }
echo "PASS: virtio GPU blobs and Venus contexts: $(tail -n 1 $B/blob.log)"
# The render on a window's thread against the device on the vCPU's (review
# D8: copied under the lock, converted outside it), under TSan.
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/probe - 2>/dev/null; then
    cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -fsanitize=thread -DVGPU_RACE -Isrc -o $B/test_virtio_gpu_race \
        tests/test_virtio_gpu.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX -pthread
    RUN=""; setarch -R true 2>/dev/null && RUN="setarch -R"
    TSAN_OPTIONS="halt_on_error=1" $RUN $B/test_virtio_gpu_race >$B/race.log 2>&1 ||
        { cat $B/race.log; echo "FAIL: virtio GPU render race (TSan)"; exit 1; }
    echo "PASS: virtio GPU render against the device (TSan): $(tail -n 1 $B/race.log)"
else
    echo "SKIP: virtio GPU render race: no TSan"
fi
