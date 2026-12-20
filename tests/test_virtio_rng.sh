#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# virtio-rng (-rng: src/dev/dev_virtio_rng.c on src/dev/dev_virtio.c) without
# a hypervisor: tests/test_virtio_rng.c drives it like Linux's virtio_rng
# driver - requests, the per-doorbell budget and the rate limit, a failing
# random source, snapshot - and with hostile use. ASan + UBSan.
# covers: src/dev/dev_virtio_rng.c src/dev/dev_virtio.c src/core/profile.c
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/virtio-rng-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_virtio_rng tests/test_virtio_rng.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_virtio_rng >$B/log 2>&1 ||
    { cat $B/log; echo "FAIL: virtio-rng unit test"; exit 1; }
echo "PASS: virtio-rng: $(tail -n 1 $B/log)"
