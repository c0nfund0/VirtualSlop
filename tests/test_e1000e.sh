#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The e1000e's TCP segmentation (src/dev/dev_e1000e.c) without a
# hypervisor: tests/test_e1000e.c puts TSO packets on the transmit ring
# like a driver and checks the frames the card hands on, including a
# context whose header length is too short for TCP; the network cable
# (src/net/net_link.c: link bits, LSC, no frames while out). ASan + UBSan.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/e1000e-test
rm -rf $B; mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -o $B/test_e1000e tests/test_e1000e.c $(srcs_except src/dev/dev_e1000e.c) $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_e1000e >$B/log 2>&1 ||
    { cat $B/log; echo "FAIL: e1000e unit test"; exit 1; }
echo "PASS: e1000e: $(tail -n 1 $B/log)"
rm -rf $B
