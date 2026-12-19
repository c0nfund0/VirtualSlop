#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# -mem-pages without a hypervisor: the decision, alignment, smaps count,
# stat line and explanations (tests/test_mem_pages.c); that both platform
# files allocate through it; the option and config key exist.
# covers: src/core/mem_pages.c src/core/mem_pages.h
set -e
cd "$(dirname "$0")/.."
B=build/mem-pages-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra $SAN -Isrc -o $B/test_mem_pages tests/test_mem_pages.c src/core/mem_pages.c src/core/log.c
$B/test_mem_pages >$B/out.txt 2>&1 || { cat $B/out.txt; exit 1; }
cat $B/out.txt
for f in src/vslop.c src/vslop_kvm.c; do
    grep -q 'mp_decide(g_mem_pages' $f || { echo "FAIL: $f does not decide through mp_decide()"; exit 1; }
    grep -q 'mem_pages_report()' $f || { echo "FAIL: $f does not report the result"; exit 1; }
done
grep -q 'MEM_LARGE_PAGES' src/vslop.c || { echo "FAIL: src/vslop.c does not ask for MEM_LARGE_PAGES"; exit 1; }
grep -q 'SE_PRIVILEGE_REMOVED' src/vslop.c || { echo "FAIL: src/vslop.c does not drop SeLockMemoryPrivilege"; exit 1; }
grep -q 'MADV_HUGEPAGE' src/vslop_kvm.c || { echo "FAIL: src/vslop_kvm.c does not ask for huge pages"; exit 1; }
grep -q '"-mem-pages"' src/core/options.c || { echo "FAIL: no -mem-pages option"; exit 1; }
grep -q '"mem-pages"' src/core/vslop_config.h || { echo "FAIL: no mem-pages config key"; exit 1; }
grep -q '"-mem-pages"' tools/vslop_mgr.py || { echo "FAIL: vslop_mgr.py does not pass -mem-pages"; exit 1; }
echo "test_mem_pages.sh: PASS"
