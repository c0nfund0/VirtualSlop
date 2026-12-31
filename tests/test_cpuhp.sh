#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/cpu_throttle.* src/dev/dev_cpuhp.* src/dev/acpi_cpuhp_aml.h src/ctl/ctl_cpu.* src/core/vslop_config.*
# The CPU limit and CPU hot-plug (0.7) without a hypervisor: the limit's
# budget, the ACPI hot-plug ports against a hostile guest, the firmware
# tables, snapshots, `cpu` on the control port and its vm.cfg edits
# (tests/test_cpuhp.c); with ASan+UBSan when the compiler has them.
set -e
cd "$(dirname "$0")/.."
B=build/cpuhp-test
rm -rf $B; mkdir -p $B
. tests/srcs.sh
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -Itests -o $B/test_cpuhp \
    tests/test_cpuhp.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
if ! ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_cpuhp $B >$B/log 2>&1; then
    grep -a 'FAIL\|ERROR\|runtime error\|die' $B/log | head -30; tail -n 3 $B/log
    echo "FAIL: CPU limit and hot-plug test (log $B/log)"; exit 1
fi
echo "PASS: CPU limit and hot-plug: $(tail -n 1 $B/log)"
rm -rf $B
