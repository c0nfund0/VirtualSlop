#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/tsc_sync.h
# Snapshots' TSCs as of one moment across the CPUs' turns (src/core/tsc_sync.h,
# used by src/vslop.c on WHP): tests/test_tsc_sync.c. No hypervisor needed.
set -e
cd "$(dirname "$0")/.."
B=build/tsc-sync-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -o $B/test_tsc_sync tests/test_tsc_sync.c
$B/test_tsc_sync >$B/log 2>&1 || { cat $B/log; echo "FAIL: TSC sync unit test"; exit 1; }
echo "PASS: snapshot TSCs as of one moment: $(tail -n 1 $B/log)"
