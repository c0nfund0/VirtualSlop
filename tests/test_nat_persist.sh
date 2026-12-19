#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The NAT probes a guest's zero receive window (tests/test_nat_persist.c).
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/nat-persist-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-function $SAN -pthread -Isrc -o $B/test_nat_persist tests/test_nat_persist.c $(srcs_except src/net/net_user.c) $HOST_FS_POSIX src/host/sandbox_posix.c
R=$(ASAN_OPTIONS=detect_leaks=0 $B/test_nat_persist) || { echo "$R"; echo "FAIL: NAT zero-window probe"; exit 1; }
echo "PASS: NAT zero-window probe: $R"
