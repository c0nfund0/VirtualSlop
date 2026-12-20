#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_ip6.* src/net/net_nohost.* src/net/net_user.*
# IPv6 in the NAT without a hypervisor (tests/test_net_ip6.c): the packet
# checks, NDP and Router Advertisements, IPv6 TCP and UDP to the host's
# sockets, refusals answered at once, the policy table, ipv6=off. With
# ASan and UBSan when the compiler has them.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/net-ip6-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -pthread -Isrc -o $B/test_net_ip6 tests/test_net_ip6.c \
    $(srcs_except src/net/net_user.c) $HOST_FS_POSIX src/host/sandbox_posix.c
R=$(ASAN_OPTIONS=detect_leaks=0 $B/test_net_ip6 2>$B/stderr) || { echo "$R"; cat $B/stderr; echo "FAIL: IPv6 in the NAT"; exit 1; }
echo "PASS: IPv6 in the NAT (parse, NDP/RA, TCP/UDP, policy, ipv6=off): $R"
