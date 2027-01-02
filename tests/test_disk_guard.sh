#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Disk safety without a hypervisor (tests/test_disk_guard.c, ASan+UBSan):
# a host write that fails at every step of VDI block allocation and TRIM
# leaves a consistent image; a guest write through IDE (PIO, DMA) or AHCI
# (DMA, NCQ) or NVMe to a "full" host drive is held, pauses the machine, and
# completes with the data intact on retry or resume; the free-space floor
# (-disk-reserve); -werror report; TRIM (ATA DATA SET MANAGEMENT, NVMe
# Dataset Management) releasing
# space in the image file; vslop -compact on raw and VDI images (checked
# with qemu-img when it is there).
set -e
cd "$(dirname "$0")/.."
TIDY="build/disk-guard-test"; . tests/tidy.sh
B=build/disk-guard-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
. tests/srcs.sh
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -Itests -o $B/test_disk_guard tests/test_disk_guard.c \
    $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
SUM=""
for part in vdi ide ahci nvme compact; do
    mkdir -p $B/$part
    if ! ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_disk_guard $B/$part $part >$B/$part.log 2>&1; then
        grep -a 'FAIL\|ERROR\|die\|runtime error' $B/$part.log | head -30; tail -n 5 $B/$part.log
        echo "FAIL: disk safety unit test ($part; log $B/$part.log)"; exit 1
    fi
    SUM="$SUM $(tail -n 1 $B/$part.log);"
done
if command -v qemu-img >/dev/null; then
    qemu-img check -q -f vdi $B/compact/c.vdi || { echo "FAIL: qemu-img check of the compacted VDI"; exit 1; }
    SUM="$SUM qemu-img checks the compacted VDI;"
fi
grep -a 'host writes in the sequence' $B/vdi.log
rm -rf $B
echo "PASS: disk safety:$SUM"
