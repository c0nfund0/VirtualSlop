#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# VSLOP_DEBUG=boot (src/core/boot_trace.c): tests/test_boot_trace.c on the stub platform, with ASan and UBSan, then with TSan (CPU threads racing the milestones).
# covers: src/core/boot_trace.c src/core/boot_trace.h src/core/exit_stats.c src/dev/uart.c src/core/bus.c src/dev/dev_virtio.c src/dev/dev_nvme.c src/dev/dev_ahci.c src/bios/bios_disk.c
set -e
cd "$(dirname "$0")/.."
B=build/boot-trace-test
rm -rf $B; mkdir -p $B
. tests/srcs.sh
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -pthread -Isrc"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc $CF $SAN -o $B/test_boot_trace tests/test_boot_trace.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_boot_trace $B/stderr.txt >$B/log 2>&1 || { cat $B/log; echo "FAIL: boot trace unit test"; exit 1; }
msg="$(tail -n 1 $B/log)"
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/probe - 2>/dev/null && $RUN $B/probe 2>/dev/null; then
    cc $CF -DSTUB_REAL_TIME -fsanitize=thread -o $B/test_boot_trace_tsan tests/test_boot_trace.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
    TSAN_OPTIONS=halt_on_error=1 $RUN $B/test_boot_trace_tsan $B/stderr-tsan.txt >$B/tlog 2>&1 || { cat $B/tlog; echo "FAIL: boot trace under TSan"; exit 1; }
    msg="$msg; TSan clean"
fi
echo "PASS: $msg"
