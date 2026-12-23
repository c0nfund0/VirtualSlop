#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_bridge.* src/net/net_user.* src/host/host_posix.c
# Bridged networking (-net bridge,ifname=NAME: src/net/net_bridge.c and
# the TAP part of src/host/host_posix.c) without a hypervisor:
#   1. tests/test_net_bridge.c over a stand-in adapter (a SOCK_SEQPACKET
#      pair): the options, frames both ways, every bound, the poll budget,
#      a full queue, a failing adapter;
#   2. a real TAP device, made without root in a user and network
#      namespace of its own (unshare -rn): host_posix.c's open and its
#      refusals, then ARP and ping with that namespace's kernel through
#      the tap; then again with CAP_NET_ADMIN dropped (setpriv): a tap
#      owned by this user, as docs/BRIDGED_NET.md has it made, needs no
#      capability.
# Part 2 is skipped (said so) where unprivileged user namespaces, TAP or
# setpriv are not available; BRIDGE_TAP=1 makes that a failure.
# With ASan and UBSan when the compiler has them.
set -e
cd "$(dirname "$0")/.."
. tests/srcs.sh
B=build/net-bridge-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -pthread -Isrc -Itests -o $B/test_net_bridge tests/test_net_bridge.c \
    $(srcs_except src/net/net_bridge.c) $HOST_FS_POSIX src/host/sandbox_posix.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 timeout 120 $RUN $B/test_net_bridge >$B/log 2>&1 || { cat $B/log; echo "FAIL: bridged networking (stand-in adapter)"; exit 1; }
grep -q 'the adapter failed on a write' $B/log || { cat $B/log; echo "FAIL: the failed adapter was not reported"; exit 1; }
echo "PASS: bridged networking, stand-in adapter: $(tail -n 1 $B/log)"

T=$PWD/$B/test_net_bridge
if unshare -rn sh -c 'ip tuntap add vsbr0 mode tap' 2>/dev/null && command -v setpriv >/dev/null; then
    ASAN_OPTIONS=detect_leaks=0 timeout 120 unshare -rn sh -c "
        ip tuntap add vsbr0 mode tap user 0 &&
        ip link set vsbr0 up && ip addr add 192.168.77.1/24 dev vsbr0 &&
        $RUN $T -tap vsbr0 && setpriv --inh-caps -all --bounding-set -net_admin $RUN $T -tap vsbr0" >$B/tap.log 2>&1 ||
        { cat $B/tap.log; echo "FAIL: bridged networking through a real TAP device"; exit 1; }
    echo "PASS: bridged networking through a real TAP device: $(grep -c '^tap: .* 0 failed' $B/tap.log) runs, $(grep '^bridge card' $B/tap.log | tail -n 1)"
elif [ "${BRIDGE_TAP:-}" = 1 ]; then
    echo "FAIL: BRIDGE_TAP=1 but no TAP device can be made here (unshare -rn, /dev/net/tun, setpriv)"; exit 1
else
    echo "SKIP: bridged networking through a real TAP device (needs unprivileged user namespaces, /dev/net/tun and setpriv)"
fi
