#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# NVMe (-hd-bus nvme: src/dev/dev_nvme.c) without a hypervisor:
# tests/test_nvme.c drives it like a guest driver against a real image
# file - Identify, features, queues, reads and writes through PRP lists
# (direct and bounced), Flush, Write Zeroes, Dataset Management, hostile
# commands and doorbells, MSI-X and INTx, the per-doorbell budget, a full
# host drive (held, paused, retried), snapshots (round trip, truncated and
# hostile sections), shadow doorbells and doorbell events (with a thread
# for the doorbell thread). ASan + UBSan, then TSan.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/nvme-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -pthread -Isrc -Itests"
cc $CF $SAN -o $B/test_nvme tests/test_nvme.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_nvme $B >$B/log 2>&1 ||
    { grep -a 'FAIL\|ERROR\|runtime error\|die' $B/log | head -30; tail -n 5 $B/log; echo "FAIL: NVMe unit test (log $B/log)"; exit 1; }
rm -f $B/disk.raw
msg="$(tail -n 1 $B/log)"
# the doorbell thread's part (and the rest) under TSan
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/probe - 2>/dev/null && $RUN $B/probe 2>/dev/null; then
    cc $CF -fsanitize=thread -o $B/test_nvme_tsan tests/test_nvme.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
    TSAN_OPTIONS=halt_on_error=1 $RUN $B/test_nvme_tsan $B >$B/tlog 2>&1 ||
        { grep -a 'FAIL\|WARNING: ThreadSanitizer' -A12 $B/tlog | head -40; echo "FAIL: NVMe under TSan (log $B/tlog)"; exit 1; }
    rm -f $B/disk.raw
    msg="$msg; TSan clean"
fi
echo "PASS: NVMe: $msg"
