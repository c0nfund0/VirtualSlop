#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The virtio-net (-net user,model=virtio: src/dev/dev_virtio_net.c on src/dev/dev_virtio.c)
# without a hypervisor: tests/test_virtio_net.c drives it like Linux's
# virtio_net driver - PCI identity, features, queues with EVENT_IDX and
# MSI-X, checksum offload, TSO (whole to the NAT, or cut into segments),
# mergeable receive buffers, GSO frames to the guest, kick and interrupt
# suppression - and with hostile packets. ASan + UBSan.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/virtio-net-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_virtio_net tests/test_virtio_net.c $(srcs_except src/dev/dev_virtio_net.c) $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_virtio_net >$B/log 2>&1 ||
    { cat $B/log; echo "FAIL: virtio-net unit test"; exit 1; }
echo "PASS: virtio-net: $(tail -n 1 $B/log)"
