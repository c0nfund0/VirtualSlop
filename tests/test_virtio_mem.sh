#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# virtio-mem (-mem-max: src/dev/dev_virtio_mem.c) and memory set without
# a hypervisor: tests/test_virtio_mem.c drives it like Linux's driver -
# blocks plugged and given back, a host without memory, resets, snapshots,
# the control command - and with hostile use. ASan + UBSan.
# covers: src/dev/dev_virtio_mem.* src/ctl/ctl_memory.* src/core/guest_mem.* src/core/vslop_snap.c src/dev/dev_acpi.c
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/virtio-mem-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_virtio_mem tests/test_virtio_mem.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_virtio_mem >$B/log 2>&1 ||
    { cat $B/log; echo "FAIL: virtio-mem unit test"; exit 1; }
echo "PASS: virtio-mem: $(tail -n 1 $B/log)"
