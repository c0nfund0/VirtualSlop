#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_virtio_blk.c src/dev/dev_nvme.c src/bios/bios_disk.c src/core/vslop_snap_dev.c
# The virtio-blk and NVMe worker threads (docs/DISK_LOCKING.md) with real
# threads, a real device lock and a slow stub host disk, no hypervisor
# (tests/test_disk_worker.c): a vCPU's register access is not held up by a
# slow host write or flush, flushes wait for the writes before them, a reset
# in the middle of either, snapshot quiesce, a held write or flush retried;
# random requests on every image format beside INT 13h, another disk and
# `disk grow`; a grow in a write and in a flush; memory unplugged in a
# transfer (-mem-max). Then
# with VSLOP_DEBUG=diskinline (no worker), where the vCPU must wait: the
# test sees the 0.6 behaviour. Built with ASan+UBSan, then with TSan.
set -e
cd "$(dirname "$0")/.."
B=build/disk-worker-test
rm -rf $B; mkdir -p $B
. tests/srcs.sh
SUM=""
for SAN in "-fsanitize=address,undefined -fno-sanitize-recover=undefined" "-fsanitize=thread"; do
    if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then
        SUM="$SUM ($SAN: not available here);"; continue
    fi
    cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -pthread -Isrc -Itests -DSTUB_REAL_TIME -o $B/test_disk_worker \
        tests/test_disk_worker.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
    RUN=""; setarch -R true 2>/dev/null && RUN="setarch -R"
    S=$(echo "$SAN" | sed 's/ .*//;s/-fsanitize=//')
    for DEV in virtio nvme; do
        if ! ASAN_OPTIONS=detect_leaks=0 TSAN_OPTIONS="halt_on_error=1" $RUN $B/test_disk_worker $B $DEV >$B/log 2>&1; then
            grep -a 'FAIL\|ERROR\|WARNING\|die\|runtime error' $B/log | head -30; tail -n 5 $B/log
            echo "FAIL: disk worker test ($DEV, $SAN; log $B/log)"; exit 1
        fi
        SUM="$SUM $DEV $S: $(tail -n 1 $B/log) ($(grep -a 'the slowest key' $B/log));"
        for FMT in raw vdi vhd vhdx vhdxdiff mem; do
            if ! ASAN_OPTIONS=detect_leaks=0 TSAN_OPTIONS="halt_on_error=1" $RUN $B/test_disk_worker $B $DEV $FMT >$B/log 2>&1; then
                grep -a 'FAIL\|ERROR\|WARNING\|die\|runtime error\|: byte' $B/log | head -30; tail -n 5 $B/log
                echo "FAIL: disk worker test ($DEV on $FMT, $SAN; log $B/log)"; exit 1
            fi
        done
        if ! VSLOP_DEBUG=diskinline ASAN_OPTIONS=detect_leaks=0 TSAN_OPTIONS="halt_on_error=1" $RUN $B/test_disk_worker $B $DEV inline >$B/log 2>&1; then
            grep -a 'FAIL\|ERROR\|WARNING\|die\|runtime error' $B/log | head -30; tail -n 5 $B/log
            echo "FAIL: disk worker test ($DEV inline, $SAN; log $B/log)"; exit 1
        fi
    done
done
rm -rf $B
echo "PASS: disk worker threads (raw, VDI, VHD, VHDX and differencing images too):$SUM"
