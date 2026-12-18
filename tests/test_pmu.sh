#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# src/core/cpu_pmu.h without a hypervisor: WHP guests see no performance counters
# (CPUID and the counter MSRs), and src/vslop.c applies it.
set -e
cd "$(dirname "$0")/.."
B=build/pmu-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra $SAN -Isrc -o $B/test_pmu tests/test_pmu.c
R=$($B/test_pmu) || { echo "$R"; echo "FAIL: performance counters"; exit 1; }
grep -q 'cpuid_pmu_filter(' src/vslop.c || { echo "FAIL: src/vslop.c does not filter CPUID for the PMU"; exit 1; }
grep -q 'msr_is_pmu(' src/vslop.c || { echo "FAIL: src/vslop.c keeps counter MSR writes"; exit 1; }
grep -q '0x80000022u' src/vslop.c || { echo "FAIL: src/vslop.c does not ask for CPUID 80000022h exits"; exit 1; }
echo "PASS: no performance counters on WHP: $R"
