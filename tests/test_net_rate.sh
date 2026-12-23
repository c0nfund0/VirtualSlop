#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_rate.* src/net/net_user.*
# Bandwidth limits per card (src/net/net_rate.c: rate=, rate-in=,
# rate-out=) without a hypervisor: tests/test_net_rate.c - the token
# bucket and the queue on their own, the options, and a measured transfer
# through the real NAT (src/net/net_user.c) over real UDP sockets on
# 127.0.0.1 with two cards at different rates. With ASan and UBSan when
# the compiler has them.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/net-rate-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -pthread -Isrc -Itests -o $B/test_net_rate tests/test_net_rate.c \
    $(srcs_except src/net/net_user.c) $HOST_FS_POSIX src/host/sandbox_posix.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 timeout 120 $RUN $B/test_net_rate >$B/log 2>&1 || { cat $B/log; echo "FAIL: bandwidth limits"; exit 1; }
echo "PASS: bandwidth limits: $(tail -n 1 $B/log); $(grep '^card 0' $B/log); $(grep '^card 1' $B/log)"
