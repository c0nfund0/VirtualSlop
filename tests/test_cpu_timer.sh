#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# src/core/cpu_timer.h without a hypervisor: WHP guests see ARAT in CPUID
# leaf 6 (Windows 11 on Intel needs it), and src/vslop.c applies it.
set -e
cd "$(dirname "$0")/.."
B=build/cpu-timer-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra $SAN -Isrc -o $B/test_cpu_timer tests/test_cpu_timer.c
R=$($B/test_cpu_timer) || { echo "$R"; echo "FAIL: CPUID 6 ARAT"; exit 1; }
grep -q 'cpuid_timer_filter(' src/vslop.c || { echo "FAIL: src/vslop.c does not filter CPUID leaf 6"; exit 1; }
grep -q 'leaves\[[^]]*\] = 6;' src/vslop.c || { echo "FAIL: src/vslop.c does not ask for CPUID leaf 6 exits"; exit 1; }
echo "PASS: ARAT in CPUID leaf 6 on WHP: $R"
