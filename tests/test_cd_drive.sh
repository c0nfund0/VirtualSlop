#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/drives.* src/bios/bios_disk.* src/dev/dev_ata.* src/dev/dev_ahci.* src/ctl/control.* src/core/machine.*
# The empty CD drive a machine without one gets (0.7, -cd-drive): where it
# goes on IDE and on AHCI, the control port's cdrom with it, and machine
# snapshots taken with and without it (tests/test_cd_drive.c), no
# hypervisor; with ASan+UBSan when the compiler has them.
set -e
cd "$(dirname "$0")/.."
B=build/cd-drive-test
rm -rf $B; mkdir -p $B
. tests/srcs.sh
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -Itests -o $B/test_cd_drive \
    tests/test_cd_drive.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
R=""
for bus in ide ahci; do
    mkdir -p $B/$bus
    if ! ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_cd_drive $B/$bus $bus >$B/$bus.log 2>&1; then
        grep -a 'FAIL\|ERROR\|runtime error\|die' $B/$bus.log | head -30; tail -n 3 $B/$bus.log
        echo "FAIL: CD drive test on $bus (log $B/$bus.log)"; exit 1
    fi
    R="$R $(tail -n 1 $B/$bus.log);"
done
echo "PASS: the empty CD drive (-cd-drive):$R"
rm -rf $B
