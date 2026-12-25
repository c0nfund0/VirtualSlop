#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/doorbell.c src/core/doorbell.h src/dev/dev_virtio.c src/dev/dev_virtio.h src/core/vslop_snap.c
# Queue notifies as doorbells (src/core/doorbell.c, KVM ioeventfd / WHP
# doorbell events) on the stub platform with a fake hypervisor:
# tests/test_doorbell.c under ASan + UBSan, then under TSan (a thread
# signalling while another moves slots and holds them for a snapshot).
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/doorbell-test
rm -rf $B; mkdir -p $B
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -pthread -Isrc"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc $CF $SAN -o $B/t tests/test_doorbell.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/t >$B/log 2>&1 || { cat $B/log; echo "FAIL: doorbell unit test"; exit 1; }
msg="$(tail -n 1 $B/log)"
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/probe - 2>/dev/null && $RUN $B/probe 2>/dev/null; then
    cc $CF -fsanitize=thread -o $B/t_tsan tests/test_doorbell.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
    TSAN_OPTIONS=halt_on_error=1 $RUN $B/t_tsan >$B/tlog 2>&1 || { cat $B/tlog; echo "FAIL: doorbells under TSan"; exit 1; }
    msg="$msg; TSan clean"
fi
echo "PASS: doorbells: $msg"
