#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/snap_fmt.* src/core/vslop_snap*
# Device-state snapshots (src/core/vslop_snap.c, docs/ROADMAP.md Stage V):
# tests/test_snapshot.c round-trips RAM and the Stage 2 device modules
# (PIC, PIT, port 61h, CMOS, i8042, UART) through snap_build()/snap_apply()
# entirely in memory, on the stub machine tests/control_stub.h builds for
# test_control.c. With ASan and UBSan when the compiler has them.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/snapshot-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -DSNAP_READ_CHUNK=4096u -Isrc -o $B/test_snapshot tests/test_snapshot.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_snapshot >$B/log 2>&1 || { cat $B/log; echo "FAIL: snapshot unit test"; exit 1; }
echo "PASS: snapshot save/load: $(tail -n 1 $B/log)"
