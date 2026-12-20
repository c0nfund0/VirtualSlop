#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# -net user's policy (no host by default, ,host, ,restrict=internet|hostonly|isolated; src/net/net_nohost.c), the NAT's own DNS answers (src/net/net_dns.c) and the NAT's host-socket limits without a hypervisor: tests/test_nohost.c
# hands the NAT guest frames and checks which reach the host's sockets. With
# ASan and UBSan when the compiler has them.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/nohost-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -pthread -Isrc -o $B/test_nohost tests/test_nohost.c $MACHINE_SRCS $HOST_POSIX
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
rm -rf $B/socks; mkdir -p $B/socks
NOHOST_SOCKDIR=$PWD/$B/socks ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_nohost >$B/log 2>&1 || { cat $B/log; echo "FAIL: -net user policy and NAT limits"; exit 1; }
# AUD-25: the 9 local sockets it made are gone after its exit (only 4 were before)
left=$(ls $B/socks | wc -l)
[ "$left" = 0 ] || { ls -l $B/socks; echo "FAIL: $left local socket file(s) left behind at exit"; exit 1; }
echo "PASS: -net user policy (host, restrict), the NAT's DNS and NAT limits: $(tail -n 1 $B/log)"
