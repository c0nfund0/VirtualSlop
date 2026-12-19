#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# -nested without a hypervisor: the CPUID/MSR decisions (tests/test_nested.c),
# that both platform files apply them, and that the Windows headers name the
# partition property with the value Microsoft documents (4).
set -e
cd "$(dirname "$0")/.."
B=build/nested-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra $SAN -Isrc -o $B/test_nested tests/test_nested.c
$B/test_nested
for f in src/vslop.c src/vslop_kvm.c; do
    grep -q 'cpuid_nested_filter(' $f || { echo "FAIL: $f does not filter CPUID for -nested"; exit 1; }
    grep -q 'vm_opts.nested' $f || { echo "FAIL: $f does not look at -nested (vm_opts.nested)"; exit 1; }
done
grep -q '"-nested"' src/core/options.c || { echo "FAIL: src/core/options.c has no -nested option"; exit 1; }
if command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 && [ -e build/whp-shim/WinHvPlatform.h ]; then
    printf '#include <windows.h>\n#include <WinHvPlatform.h>\n_Static_assert(WHvPartitionPropertyCodeNestedVirtualization == 4, "value");\n_Static_assert(sizeof(((WHV_CAPABILITY *)0)->ProcessorFeaturesBanks.AsUINT64) == 16, "banks");\n' \
        | x86_64-w64-mingw32-gcc -Ibuild/whp-shim -fsyntax-only -x c - && echo "test_nested: WHP header values OK"
else
    echo "test_nested: SKIP header check (no MinGW-w64 build)"
fi
echo "test_nested.sh: PASS"
