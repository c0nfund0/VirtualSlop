#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# NVMe (-hd-bus nvme: src/dev/dev_nvme.c) without a hypervisor:
# tests/test_nvme.c drives it like a guest driver against a real image
# file - Identify, features, queues, reads and writes through PRP lists
# (direct and bounced), Flush, Write Zeroes, Dataset Management, hostile
# commands and doorbells, MSI-X and INTx, the per-doorbell budget, a full
# host drive (held, paused, retried), snapshots (round trip, truncated and
# hostile sections). ASan + UBSan.
set -e
cd "$(dirname "$0")/.."
TIDY="build/nvme-test"; . tests/tidy.sh
. tests/srcs.sh
B=build/nvme-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -Itests -o $B/test_nvme tests/test_nvme.c \
    $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_nvme $B >$B/log 2>&1 ||
    { grep -a 'FAIL\|ERROR\|runtime error\|die' $B/log | head -30; tail -n 5 $B/log; echo "FAIL: NVMe unit test (log $B/log)"; exit 1; }
rm -f $B/disk.raw
echo "PASS: NVMe: $(tail -n 1 $B/log)"
