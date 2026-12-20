#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_dns.* src/net/net_dnsctl.* src/net/net_user.*
# DNS control in the NAT (dns-hosts=, dns=sinkhole:, redirect=, dns reload:
# src/net/net_dnsctl.c, net_dns.c) without a hypervisor: tests/test_net_dns.c
# with the NAT built in and real hosts files in a scratch folder. With ASan
# and UBSan when the compiler has them.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/net-dns-test
rm -rf $B; mkdir -p $B/files
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -pthread -Isrc -o $B/test_net_dns tests/test_net_dns.c $(srcs_except src/net/net_user.c) $HOST_FS_POSIX src/host/sandbox_posix.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 timeout 120 $RUN $B/test_net_dns $PWD/$B/files >$B/log 2>&1 || { cat $B/log; echo "FAIL: DNS control"; exit 1; }
# the reload thread against the "vCPU", under ThreadSanitizer when the compiler has it
TS=""
if echo 'int main(void){return 0;}' | cc -fsanitize=thread -x c -o $B/probe-tsan - 2>/dev/null && setarch -R $B/probe-tsan 2>/dev/null; then
    cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function -fsanitize=thread -pthread -Isrc -o $B/test_net_dns_tsan tests/test_net_dns.c $(srcs_except src/net/net_user.c) $HOST_FS_POSIX src/host/sandbox_posix.c
    TSAN_OPTIONS=halt_on_error=1 timeout 300 setarch -R $B/test_net_dns_tsan $PWD/$B/files race >$B/tsan.log 2>&1 || { cat $B/tsan.log; echo "FAIL: DNS control's reload race (TSan)"; exit 1; }
    TS="; TSan: $(tail -n 1 $B/tsan.log)"
fi
echo "PASS: DNS control (hosts file, sinkhole, redirect, reload): $(tail -n 1 $B/log)$TS"
