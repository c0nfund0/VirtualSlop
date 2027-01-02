#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# virtio-blk (-hd-bus virtio: src/dev/dev_virtio_blk.c on src/dev/dev_virtio.c)
# without a hypervisor: tests/test_virtio_blk.c drives it like a guest
# driver against a real image file - reads and writes (direct and bounced),
# GET_ID, FLUSH, DISCARD, WRITE_ZEROES, hostile requests, the per-kick
# budget, a full host drive (held, paused, retried), snapshots. ASan + UBSan.
set -e
cd "$(dirname "$0")/.."
TIDY="build/virtio-blk-test"; . tests/tidy.sh
. tests/srcs.sh
B=build/virtio-blk-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -Itests -o $B/test_virtio_blk tests/test_virtio_blk.c \
    $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_virtio_blk $B >$B/log 2>&1 ||
    { grep -a 'FAIL\|ERROR\|runtime error\|die' $B/log | head -30; tail -n 5 $B/log; echo "FAIL: virtio-blk unit test (log $B/log)"; exit 1; }
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_virtio_blk $B empty >$B/log2 2>&1 ||
    { grep -a 'FAIL\|ERROR\|runtime error\|die' $B/log2 | head -30; tail -n 5 $B/log2; echo "FAIL: virtio-blk -virtio-blk-empty (log $B/log2)"; exit 1; }
rm -f $B/disk.raw
echo "PASS: virtio-blk: $(tail -n 1 $B/log); -virtio-blk-empty: $(tail -n 1 $B/log2)"
