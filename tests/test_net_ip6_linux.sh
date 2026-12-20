#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_ip6.* src/net/net_user.* src/net/net_nohost.* src/net/net_dns.* src/net/net_dnsctl.* src/net/net_dnshosts.* tests/pcap_check.py
# IPv6 in the NAT (src/net/net_ip6.c) with a real Linux guest: Alpine's
# kernel with virtio_net, a busybox initramfs.
#  1. -net user,host,model=virtio,dns-hosts=FILE,capture=FILE: the guest
#     takes an address of fd56:736c:6f70:2::/64 by SLAAC, pings the
#     gateway ::2 and the router fe80::2, resolves an IPv6 hosts entry
#     (AAAA) through the NAT's DNS ::3, fetches a page from an HTTP server
#     on this host's ::1 through ::2. When this host has no IPv6 route,
#     the guest gets no default route, and a connection to an outside
#     IPv6 address fails at once - also after the guest adds a default
#     route itself (the NAT resets it): the time is measured in the guest.
#     The capture holds IPv6 frames both ways and the Router
#     Advertisement (tests/pcap_check.py --ipv6).
#  2. restrict=internet: a ULA (the LAN) and the gateway refused at once.
#  3. ipv6=off: no IPv6 address, the gateway does not answer.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3, IPv6 on
# this host's loopback and Alpine's ISO (build/test-alpine.iso, as
# tests/test_iso_boot.sh downloads it). Skips (exit 0) without them. Not
# part of `make test` (module loading, docs/QUESTIONS.md 11): each boot
# is tried up to 3 times.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: IPv6 guest test (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: IPv6 guest test (needs a static busybox)"; exit 0; }
command -v bsdtar >/dev/null && command -v unsquashfs >/dev/null || { echo "SKIP: IPv6 guest test (needs bsdtar and unsquashfs)"; exit 0; }
[ -s "$ISO" ] || { echo "SKIP: IPv6 guest test (no $ISO; tests/test_iso_boot.sh downloads it)"; exit 0; }
HPORT=$(python3 -I -c '
import socket
s = socket.socket(socket.AF_INET6); s.bind(("::1", 0)); print(s.getsockname()[1])' 2>/dev/null) ||
    { echo "SKIP: IPv6 guest test (no IPv6 on this host's loopback)"; exit 0; }
# does this host have an IPv6 route to the internet? (what the NAT asks too)
HOST6=$(python3 -I -c '
import socket
try:
    s = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM); s.connect(("2001:4860:4860::8888", 53)); print(1)
except OSError:
    print(0)')
make -s build/vslop
W=build/netip6-test
rm -rf $W; mkdir -p $W/iso $W/www
bsdtar -xf $ISO -C $W/iso boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/mods $W/iso/boot/modloop-virt >/dev/null
AP=$(find $W/mods -name af_packet.ko | head -1)
KO="$(find $W/mods -name failover.ko | head -1) $(find $W/mods -name net_failover.ko | head -1) $(find $W/mods -name virtio_net.ko | head -1)"
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" "$AP" $KO >/dev/null
rm -rf $W/mods $W/iso/boot/modloop-virt

python3 -m http.server $HPORT --bind ::1 --directory $W/www >/dev/null 2>&1 &
HTTP=$!
trap 'kill $HTTP 2>/dev/null || true' EXIT
echo host6-page > $W/www/index.html
printf '2001:db8::42 six.test\n10.9.9.9 six.test\n' > $W/hosts

# what the guest runs: wait for SLAAC; T0/T1 time a command in 10 ms steps
WAIT6="for i in 1 2 3 4 5 6 7 8; do ip -6 addr show dev eth0 | grep 'inet6 fd56' | grep -qv tentative && break; sleep 1; done"
T0="t0=\$(tr -d . </proc/uptime | cut -d' ' -f1)"
T1="t1=\$(tr -d . </proc/uptime | cut -d' ' -f1)"
boot() {   # boot LOG NETOPT KEYS EXPECT
    for try in 1 2 3; do
        if build/vslop -m 512 -net "$2" -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz \
            -timeout 60 -settle 3000 -failon 'Kernel panic|end trace' -keys "$3" -expect "$4" </dev/null >"$1" 2>&1; then return 0; fi
        echo "$(basename "$1" .log): boot $try failed$(grep -aq 'end trace' "$1" && echo ' (guest kernel crash)')"
    done
    return 1
}
cs_of() { grep -ao "^$2=[0-9-]*" "$1" | head -1 | cut -d= -f2; }
ms() { if [ "$1" = 0 ]; then echo "under 10 ms"; else echo "$(($1 * 10)) ms"; fi; }

# ---- 1: ,host, a hosts entry, captured
LOG=$W/host.log
FB2=""
[ "$HOST6" = 0 ] && FB2="ip -6 route add default via fe80::2 dev eth0; $T0; nc -w 5 2001:db8::7 80 </dev/null; echo rc-rst=\$?; $T1; echo fb2-cs=\$((t1-t0)); "
boot $LOG "user,host,model=virtio,dns-hosts=$W/hosts,capture=$W/cap.pcap" \
    "netup; $WAIT6; ip -6 addr show dev eth0; ping6 -c 1 -W 3 fd56:736c:6f70:2::2; ping6 -c 1 -W 3 -I eth0 fe80::2; nslookup six.test fd56:736c:6f70:2::3; printf 'GET /index.html HTTP/1.0\\\\n\\\\n' | nc -w 5 fd56:736c:6f70:2::2 $HPORT; echo rc-host=\$?; echo routes-\$(ip -6 route show default | grep -c via); $T0; nc -w 5 2001:db8::7 80 </dev/null; echo rc-noroute=\$?; $T1; echo fb1-cs=\$((t1-t0)); ${FB2}echo h6-done-\$((6*7)); poweroff -f\r" \
    'h6-done-42' || { tail -n 30 $LOG; echo "FAIL: IPv6 guest test, run 1 did not finish (log: $LOG)"; exit 1; }
FB1=$(cs_of $LOG fb1-cs); FB2V=$(cs_of $LOG fb2-cs)
WANT_ROUTES=$HOST6
if grep -aq 'inet6 fd56:736c:6f70:2:5054:ff:fe12:3456/64' $LOG && grep -aq 'bytes from fd56:736c:6f70:2::2' $LOG &&
   grep -aq 'bytes from fe80::2' $LOG && grep -aq '2001:db8::42' $LOG && grep -aq 'host6-page' $LOG && grep -aq 'rc-host=0' $LOG &&
   grep -aq "routes-$WANT_ROUTES" $LOG && { [ "$HOST6" = 1 ] || { grep -aq 'rc-noroute=[1-9]' $LOG && [ "${FB1:-999}" -lt 50 ] &&
   grep -aq 'rc-rst=[1-9]' $LOG && [ "${FB2V:-999}" -lt 50 ]; }; }; then
    if [ "$HOST6" = 1 ]; then
        echo "PASS: IPv6 with ,host: SLAAC, ping6 ::2 and fe80::2, AAAA from dns-hosts over ::3, HTTP from this host's ::1; this host has IPv6: the guest got a default route"
    else
        echo "PASS: IPv6 with ,host: SLAAC, ping6 ::2 and fe80::2, AAAA from dns-hosts over ::3, HTTP from this host's ::1; this host has no IPv6 route: no default route in the guest, an outside connection failed in $(ms $FB1), with the guest's own default route reset in $(ms $FB2V)"
    fi
else
    tail -n 40 $LOG
    echo "FAIL: IPv6 with ,host (full log: $LOG)"
    exit 1
fi
R=$(python3 -I tests/pcap_check.py $W/cap.pcap --ipv6) || { echo "$R"; echo "FAIL: the capture (tests/pcap_check.py --ipv6)"; exit 1; }
echo "PASS: capture=: $R"

# ---- 2: restrict=internet: the LAN (a ULA) and the gateway refused at once
LOG2=$W/internet.log
boot $LOG2 "user,model=virtio,restrict=internet" \
    "netup; $WAIT6; ip -6 route add default via fe80::2 dev eth0; $T0; nc -w 5 fd12::1 80 </dev/null; echo rc-lan=\$?; $T1; echo lan-cs=\$((t1-t0)); nc -w 5 fd56:736c:6f70:2::2 $HPORT </dev/null; echo rc-gw=\$?; echo in6-done-\$((6*7)); poweroff -f\r" \
    'in6-done-42' || { tail -n 30 $LOG2; echo "FAIL: IPv6 guest test, run 2 did not finish (log: $LOG2)"; exit 1; }
LAN=$(cs_of $LOG2 lan-cs)
if grep -aq 'rc-lan=[1-9]' $LOG2 && [ "${LAN:-999}" -lt 50 ] && grep -aq 'rc-gw=[1-9]' $LOG2; then
    echo "PASS: restrict=internet over IPv6: a ULA refused in $(ms $LAN), the gateway refused"
else
    tail -n 30 $LOG2
    echo "FAIL: restrict=internet over IPv6 (full log: $LOG2)"
    exit 1
fi

# ---- 3: ipv6=off
LOG3=$W/off.log
boot $LOG3 "user,host,model=virtio,ipv6=off" \
    "netup; sleep 3; echo addrs-\$(ip -6 addr show dev eth0 | grep -c 'inet6 fd56'); ping6 -c 1 -W 2 -I eth0 fe80::2; echo off-done-\$((6*7)); poweroff -f\r" \
    'off-done-42' || { tail -n 30 $LOG3; echo "FAIL: IPv6 guest test, run 3 did not finish (log: $LOG3)"; exit 1; }
if grep -aq 'addrs-0' $LOG3 && ! grep -aq 'bytes from fe80::2' $LOG3; then
    echo "PASS: ipv6=off: no address, the router does not answer"
else
    tail -n 30 $LOG3
    echo "FAIL: ipv6=off (full log: $LOG3)"
    exit 1
fi
rm -rf $W/iso
