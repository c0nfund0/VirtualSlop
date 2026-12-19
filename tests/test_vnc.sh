#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# The VNC server's protocol (src/ctl/vnc.c) with no sockets and no
# hypervisor: tests/test_vnc.c (DES vectors, handshakes, pixel formats,
# updates, input, malformed input, keysyms, -vnc's rules). With ASan and
# UBSan when the compiler has them. A real guest over a real socket:
# tests/test_vnc_linux.sh.
set -e
cd "$(dirname "$0")/.."
B=build/vnc-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
. tests/srcs.sh
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -Itests -o $B/test_vnc tests/test_vnc.c $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_vnc >$B/log 2>&1 || { cat $B/log; echo "FAIL: VNC unit test"; exit 1; }
echo "PASS: VNC protocol: $(tail -n 1 $B/log)"
