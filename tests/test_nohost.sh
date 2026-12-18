#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# -net user,nohost (src/net/net_nohost.c) without a hypervisor: tests/test_nohost.c
# hands the NAT guest frames and checks which reach the host's sockets. With
# ASan and UBSan when the compiler has them.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/nohost-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -pthread -Isrc -o $B/test_nohost tests/test_nohost.c $MACHINE_SRCS src/ctl/agent.c src/ctl/agent_proto.c $HOST_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_nohost >$B/log 2>&1 || { cat $B/log; echo "FAIL: -net user,nohost"; exit 1; }
echo "PASS: -net user,nohost: $(tail -n 1 $B/log)"
