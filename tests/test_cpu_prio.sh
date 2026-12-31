#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/host/sandbox_win.c src/core/cpu_prio.c src/core/cpu_prio.h src/core/options.c src/core/vslop_config.h src/vslop.c src/vslop_kvm.c
# -priority without a host: the values and the auto rule
# (tests/test_cpu_prio.c); the option and vm.cfg key exist, the Windows
# build applies it in the guest CPUs' threads only, and the Linux build
# says it is Windows only. The option's parse through the shared tables
# is in tests/test_options.c.
set -e
cd "$(dirname "$0")/.."
B=build/cpu-prio-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror $SAN -Isrc -o $B/test_cpu_prio tests/test_cpu_prio.c src/core/cpu_prio.c
$B/test_cpu_prio
grep -q '"-priority"' src/core/options.c || { echo "FAIL: src/core/options.c has no -priority option"; exit 1; }
grep -q '"priority", CFG_VALUE' src/core/vslop_config.h || { echo "FAIL: vm.cfg has no priority key"; exit 1; }
grep -q '"-cpu-limit"' src/core/options.c || { echo "FAIL: src/core/options.c has no -cpu-limit option"; exit 1; }
grep -q '"cpu-limit", CFG_VALUE' src/core/vslop_config.h || { echo "FAIL: vm.cfg has no cpu-limit key"; exit 1; }
# -cpu-limit (0.7: it changes while the VM runs, so it is kept in the guest
# CPUs' loops, src/core/cpu_throttle.c, not by the sandbox's job object):
# looked at before every entry into the guest, by CPU 0 and the others
for f in src/vslop.c src/vslop_kvm.c; do
    [ "$(grep -c 'cpu_throttle_held()' $f)" -ge 2 ] || { echo "FAIL: $f: a guest CPU loop does not look at -cpu-limit"; exit 1; }
done
# Windows: set in the guest CPUs' own threads (CPU 0 and the APs), nowhere else
[ "$(grep -c 'HANDLE av = prio_enter();' src/vslop.c)" = 2 ] ||
    { echo "FAIL: src/vslop.c: prio_enter() is not called by exactly the two guest CPU thread functions"; exit 1; }
grep -A3 'WINAPI ap_thread' src/vslop.c | grep -q prio_enter &&
    grep -A4 'WINAPI vcpu_thread' src/vslop.c | grep -q prio_enter ||
    { echo "FAIL: src/vslop.c: the guest CPU threads do not take their priority"; exit 1; }
grep -q 'LoadLibraryExW(L"avrt.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32)' src/vslop.c ||
    { echo "FAIL: avrt.dll is not loaded from System32 only"; exit 1; }
grep -q 'is Windows only' src/vslop_kvm.c || { echo "FAIL: src/vslop_kvm.c says nothing about -priority"; exit 1; }
if [ -x build/vslop ]; then
    build/vslop -check-args -priority bogus 2>/dev/null | grep -q '^bad' ||
        { echo "FAIL: build/vslop -check-args takes -priority bogus"; exit 1; }
    build/vslop -check-args -priority above 2>/dev/null | grep -q "^ok	1	2	vm	-priority" ||
        { echo "FAIL: build/vslop -check-args: -priority above is not a VM setting"; exit 1; }
    build/vslop -check-args -cpu-limit 0 2>/dev/null | grep -q '^bad' ||
        { echo "FAIL: build/vslop -check-args takes -cpu-limit 0"; exit 1; }
    build/vslop -check-args -cpu-limit 30 2>/dev/null | grep -q "^ok	1	2	vm	-cpu-limit" ||
        { echo "FAIL: build/vslop -check-args: -cpu-limit 30 is not a VM setting"; exit 1; }
fi
echo "test_cpu_prio.sh: PASS"
