#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The NAT probes a guest's zero receive window, and its passes made on
# another thread (tests/test_nat_persist.c); ASan + UBSan, then TSan.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/nat-persist-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-function $SAN -pthread -Isrc -o $B/test_nat_persist tests/test_nat_persist.c $(srcs_except src/net/net_user.c) $HOST_FS_POSIX src/host/sandbox_posix.c
R=$(ASAN_OPTIONS=detect_leaks=0 $B/test_nat_persist) || { echo "$R"; echo "FAIL: NAT zero-window probe"; exit 1; }
MSG="$R"
# the watching thread's passes under TSan
RUN=""; setarch -R true 2>/dev/null && RUN="setarch -R"
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/probe - 2>/dev/null && $RUN $B/probe 2>/dev/null; then
    cc -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-function -fsanitize=thread -pthread -Isrc -o $B/test_nat_persist_tsan tests/test_nat_persist.c $(srcs_except src/net/net_user.c) $HOST_FS_POSIX src/host/sandbox_posix.c
    TSAN_OPTIONS=halt_on_error=1 $RUN $B/test_nat_persist_tsan >$B/tlog 2>&1 || { head -60 $B/tlog; echo "FAIL: NAT watcher passes under TSan"; exit 1; }
    MSG="$MSG; TSan clean"
fi
echo "PASS: NAT zero-window probe: $MSG"
