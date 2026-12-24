#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/drives.* src/dev/dev_ahci.* src/core/vslop_config.* src/ctl/control.*
# Disk hot-plug (0.6): `disk attach|detach` on the control port, the drive
# list and AHCI's SATA hot-plug, through the AHCI registers as a guest
# driver sees them, no hypervisor (tests/test_disk_hotplug.c); with
# ASan+UBSan when the compiler has them.
set -e
cd "$(dirname "$0")/.."
B=build/disk-hotplug-test
rm -rf $B; mkdir -p $B
. tests/srcs.sh
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -Itests -o $B/test_disk_hotplug \
    tests/test_disk_hotplug.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
if ! ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_disk_hotplug $B >$B/log 2>&1; then
    grep -a 'FAIL\|ERROR\|runtime error\|die' $B/log | head -30; tail -n 3 $B/log
    echo "FAIL: disk hot-plug test (log $B/log)"; exit 1
fi
echo "PASS: disk hot-plug: $(tail -n 1 $B/log)"
rm -rf $B
