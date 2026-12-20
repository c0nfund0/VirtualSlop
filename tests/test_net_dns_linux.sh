#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_dns.* src/net/net_dnsctl.* src/net/net_dnshosts.* src/net/net_dnslog.* src/net/net_user.* src/ctl/control.c
# DNS control with a real Linux guest (src/net/net_dnsctl.c, net_dnslog.c):
# Alpine's kernel with virtio_net, a busybox initramfs, busybox nslookup
# and nc in the guest.
#  1. restrict=isolated + dns-hosts= + dns=sinkhole: + redirect= + dns-log=:
#     a hosts entry, a wildcard and a blocked name as the hosts file says,
#     any other name sinkholed to 192.0.2.80; the guest then fetches a page
#     from 192.0.2.80:80, which is an HTTP server on this host's
#     127.0.0.1 (redirect=, TCP), and asks 192.0.2.80:53 directly, which is
#     a small DNS server on this host's 127.0.0.1 (redirect=, UDP: its
#     reply comes back from 192.0.2.80); 192.0.2.80:81 stays refused.
#     The log file's lines, `dns log` and `stat` on the control port, and
#     `dns reload` with a changed file (the guest sees the new entry).
#  2. Normal mode, only dns-log: a name the host's resolver answers
#     (localhost) is logged with its answer and source resolver.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3 and
# Alpine's ISO (build/test-alpine.iso, as tests/test_iso_boot.sh downloads
# it). Skips (exit 0) without them. Not part of `make test` (module
# loading, docs/QUESTIONS.md 11): each boot is tried up to 3 times.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: DNS control guest test (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: DNS control guest test (needs a static busybox)"; exit 0; }
command -v bsdtar >/dev/null && command -v unsquashfs >/dev/null || { echo "SKIP: DNS control guest test (needs bsdtar and unsquashfs)"; exit 0; }
[ -s "$ISO" ] || { echo "SKIP: DNS control guest test (no $ISO; tests/test_iso_boot.sh downloads it)"; exit 0; }
make -s build/vslop
W=build/netdns-test
rm -rf $W; mkdir -p $W/iso $W/www
bsdtar -xf $ISO -C $W/iso boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/mods $W/iso/boot/modloop-virt >/dev/null
AP=$(find $W/mods -name af_packet.ko | head -1)
KO="$(find $W/mods -name failover.ko | head -1) $(find $W/mods -name net_failover.ko | head -1) $(find $W/mods -name virtio_net.ko | head -1)"
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" "$AP" $KO >/dev/null
rm -rf $W/mods $W/iso/boot/modloop-virt

. tests/free_port.sh
HPORT=$(free_port)
python3 -m http.server $HPORT --bind 127.0.0.1 --directory $W/www >/dev/null 2>&1 &
HTTP=$!
# a DNS server on this host's 127.0.0.1: every A query answered 10.7.7.7
DPORT=$(python3 -I -c '
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
python3 -I -c '
import socket, struct, sys
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", int(sys.argv[1])))
while True:
    q, a = s.recvfrom(1500)
    if len(q) < 12: continue
    i = 12
    while i < len(q) and q[i]: i += q[i] + 1
    qt = q[i + 1:i + 3]
    r = q[:2] + b"\x81\x80" + q[4:6] + (b"\x00\x01" if qt == b"\x00\x01" else b"\x00\x00") + b"\x00\x00\x00\x00" + q[12:i + 5]
    if qt == b"\x00\x01": r += b"\xc0\x0c\x00\x01\x00\x01\x00\x00\x00\x3c\x00\x04" + bytes([10, 7, 7, 7])
    s.sendto(r, a)
' $DPORT &
DNSD=$!
trap 'kill $HTTP $DNSD 2>/dev/null || true' EXIT
echo redirected-page > $W/www/index.html
printf '10.1.1.1 own.example\n10.2.2.2 *.wild.example\nblock blocked.example\n' > $W/hosts

# ---- 1: isolated, entries, sinkhole, redirects, the log, the control port
CPORT=$(free_port)
export VSLOP_TOKEN=dns-linux-$$
CTL="python3 tools/vslop_ctl.py 127.0.0.1:$CPORT env"
LOG=$W/isolated.log
ok=0
for try in 1 2 3; do
    rm -f $W/dns.log
    printf '10.1.1.1 own.example\n10.2.2.2 *.wild.example\nblock blocked.example\n' > $W/hosts
    build/vslop -net user,model=virtio,restrict=isolated,dns-hosts=$W/hosts,dns=sinkhole:192.0.2.80,dns-log=$W/dns.log,redirect=192.0.2.80:80-$HPORT,redirect=192.0.2.80:53-$DPORT \
        -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz -control 127.0.0.1:$CPORT,token=$VSLOP_TOKEN \
        -timeout 90 -settle 3000 -failon 'Kernel panic|end trace' \
        -keys "netup; nslookup own.example 10.0.2.3; nslookup a.b.wild.example 10.0.2.3; nslookup blocked.example 10.0.2.3; nslookup anything.test 10.0.2.3; printf 'GET /index.html HTTP/1.0\\\\n\\\\n' | nc -w 5 192.0.2.80 80; echo rc-redir=\$?; nc -w 3 192.0.2.80 81 </dev/null; echo rc-81=\$?; nslookup direct.example 192.0.2.80; echo dns-go-\$((6*7)); sleep 6; nslookup own.example 10.0.2.3; echo dns-done-\$((6*7)); poweroff -f\r" \
        -expect 'dns-done-42' </dev/null >$LOG 2>&1 &
    VM=$!
    i=0
    while [ $i -lt 600 ] && ! grep -aq '^dns-go-42' $LOG && kill -0 $VM 2>/dev/null; do sleep 0.1; i=$((i+1)); done
    DL=$($CTL dns log 0 32 2>&1 || true)
    ST=$($CTL stat 2>&1 || true)
    printf '10.3.3.3 own.example\n' > $W/hosts
    RL=$($CTL dns reload 2>&1 || true)
    wait $VM && ok=1 || ok=0
    [ $ok = 1 ] && break
    echo "DNS control test: boot $try failed$(grep -aq 'end trace' $LOG && echo ' (guest kernel crash)')"
done
printf '%s\n' "dns log: $DL" "reload: $RL" "$ST" >$W/ctl-replies.log
F=$W/dns.log
if [ $ok = 1 ] && grep -aq 'Address[ 0-9]*: 10.1.1.1' $LOG && grep -aq 'Address[ 0-9]*: 10.2.2.2' $LOG && grep -aq "can't find blocked.example: NXDOMAIN" $LOG &&
   grep -aq 'Address[ 0-9]*: 192.0.2.80' $LOG && grep -aq 'redirected-page' $LOG && grep -aq 'rc-redir=0' $LOG && grep -aq 'rc-81=[1-9]' $LOG &&
   grep -aq 'Address[ 0-9]*: 10.7.7.7' $LOG && grep -aq 'Address[ 0-9]*: 10.3.3.3' $LOG; then
    echo "PASS: isolated guest: hosts entry, wildcard, block, sinkhole; TCP and UDP redirects to this host's 127.0.0.1; dns reload seen by the guest"
else
    tail -n 40 $LOG
    echo "FAIL: DNS control in the guest (log: $LOG)"
    exit 1
fi
if grep -q ' A own.example 10.1.1.1 hosts$' $F && grep -q ' A a.b.wild.example 10.2.2.2 hosts$' $F && grep -q ' A blocked.example NXDOMAIN hosts$' $F &&
   grep -q ' A anything.test 192.0.2.80 sinkhole$' $F && grep -q ' AAAA anything.test NODATA sinkhole$' $F && grep -q ' A own.example 10.3.3.3 hosts$' $F &&
   head -n 1 $F | grep -q '^# vslop DNS log of network card 0' && ! grep -q 'direct.example' $F; then
    echo "PASS: dns-log: every query to 10.0.2.3 with its answer and source ($(grep -vc '^#' $F) lines); the redirected server's not among them"
else
    cat $F
    echo "FAIL: the DNS log file ($F)"
    exit 1
fi
if echo "$DL" | grep -q ' A anything.test 192.0.2.80 sinkhole' && echo "$ST" | grep -q '^dns card 0: 3 hosts entries, sinkhole 192.0.2.80, 2 redirects' &&
   echo "$ST" | grep -q '^dns-log card 0: on, ' && echo "$RL" | grep -q '^OK card 0: 1 names from'; then
    echo "PASS: control port: dns log, stat's dns lines, dns reload"
else
    cat $W/ctl-replies.log
    echo "FAIL: control port dns commands ($W/ctl-replies.log)"
    exit 1
fi

# ---- 2: normal mode, only the log: the host's resolver answers
LOG2=$W/normal.log
for try in 1 2 3; do
    rm -f $W/dns2.log
    if build/vslop -net user,model=virtio,dns-log=$W/dns2.log -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz \
        -timeout 60 -settle 3000 -failon 'Kernel panic|end trace' \
        -keys "netup; nslookup localhost 10.0.2.3; echo nm-done-\$((6*7)); poweroff -f\r" \
        -expect 'nm-done-42' </dev/null >$LOG2 2>&1; then break; fi
    echo "normal-mode test: boot $try failed$(grep -aq 'end trace' $LOG2 && echo ' (guest kernel crash)')"
done
if grep -aq 'nm-done-42' $LOG2 && grep -q ' A localhost [0-9.]* resolver$' $W/dns2.log; then
    echo "PASS: dns-log in normal mode: $(grep ' A localhost ' $W/dns2.log | head -n 1)"
else
    tail -n 20 $LOG2; cat $W/dns2.log 2>/dev/null
    echo "FAIL: dns-log in normal mode (log: $LOG2)"
    exit 1
fi
