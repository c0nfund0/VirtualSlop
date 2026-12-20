#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# AHCI's worker thread (src/dev/dev_ahci.c, review D14/D15) with real
# threads and a real device lock, no hypervisor (tests/test_ahci_worker.c):
# small commands inline, large ones on the worker with the lock let go
# between chunks, NCQ, ATAPI, resets in the middle of a command, a held
# write retried. Built with ASan+UBSan, then with TSan.
set -e
cd "$(dirname "$0")/.."
B=build/ahci-worker-test
rm -rf $B; mkdir -p $B
. tests/srcs.sh
SUM=""
for SAN in "-fsanitize=address,undefined -fno-sanitize-recover=undefined" "-fsanitize=thread"; do
    if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then
        SUM="$SUM ($SAN: not available here);"; continue
    fi
    cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -pthread -Isrc -Itests -DAHCI_QUIESCE_WAIT_MS=1000 -DSTUB_REAL_TIME -o $B/test_ahci_worker \
        tests/test_ahci_worker.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
    RUN=""; setarch -R true 2>/dev/null && RUN="setarch -R"
    if ! ASAN_OPTIONS=detect_leaks=0 TSAN_OPTIONS="halt_on_error=1" $RUN $B/test_ahci_worker $B >$B/log 2>&1; then
        grep -a 'FAIL\|ERROR\|WARNING\|die\|runtime error' $B/log | head -30; tail -n 5 $B/log
        echo "FAIL: AHCI worker test ($SAN; log $B/log)"; exit 1
    fi
    SUM="$SUM $(echo "$SAN" | sed 's/ .*//;s/-fsanitize=//'): $(tail -n 1 $B/log);"
done
rm -rf $B
echo "PASS: AHCI worker thread:$SUM"
