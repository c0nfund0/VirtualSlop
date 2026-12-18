#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# src/core/cpu_topo.h without a hypervisor: -smp CPUs are cores of one package
# in CPUID, and both platform files apply it (the WHP build also asks for
# CPUID exits on those leaves).
set -e
cd "$(dirname "$0")/.."
B=build/topo-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra $SAN -Isrc -o $B/test_topo tests/test_topo.c
R=$($B/test_topo) || { echo "$R"; echo "FAIL: CPU topology"; exit 1; }
for f in src/vslop.c src/vslop_kvm.c; do
    grep -q 'cpuid_topology(' $f || { echo "FAIL: $f does not set the CPU topology"; exit 1; }
done
grep -q 'CPUID_TOPO_LEAVES\[i\]' src/vslop.c || { echo "FAIL: src/vslop.c does not ask for exits on the topology leaves"; exit 1; }
echo "PASS: one package with -smp cores: $R"
