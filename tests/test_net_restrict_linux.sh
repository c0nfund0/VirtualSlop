#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_user.* src/net/net_nohost.* src/net/net_dns.*
# The restricted modes with a real Linux guest
# (src/net/net_nohost.c, net_dns.c): Alpine's kernel with
# virtio_net, a busybox initramfs. HTTP by hand through busybox nc (this
# static busybox's wget crashes in the guest, with any network mode).
#  1. -net user,model=virtio,restrict=hostonly: the guest fetches a page
#     from an HTTP server on this host's 127.0.0.1 through 10.0.2.2, and an
#     outside address is refused (TCP reset at once).
#  2. -net user,host,restrict=isolated: DHCP works, the NAT's DNS answers
#     NXDOMAIN, and the guest reaches neither 10.0.2.2 (the same server)
#     nor an outside address.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3 and
# Alpine's ISO (build/test-alpine.iso, as tests/test_iso_boot.sh downloads
# it). Skips (exit 0) without them. Not part of `make test` (module
# loading, docs/QUESTIONS.md 11): each boot is tried up to 3 times.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: restricted network test (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: restricted network test (needs a static busybox)"; exit 0; }
command -v bsdtar >/dev/null && command -v unsquashfs >/dev/null || { echo "SKIP: restricted network test (needs bsdtar and unsquashfs)"; exit 0; }
[ -s "$ISO" ] || { echo "SKIP: restricted network test (no $ISO; tests/test_iso_boot.sh downloads it)"; exit 0; }
make -s build/vslop
W=build/netrestrict-test
rm -rf $W; mkdir -p $W/iso $W/www
bsdtar -xf $ISO -C $W/iso boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/mods $W/iso/boot/modloop-virt >/dev/null
AP=$(find $W/mods -name af_packet.ko | head -1)
KO="$(find $W/mods -name failover.ko | head -1) $(find $W/mods -name net_failover.ko | head -1) $(find $W/mods -name virtio_net.ko | head -1)"
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" "$AP" $KO >/dev/null
rm -rf $W/mods $W/iso/boot/modloop-virt

# a free port for this host's own server
HPORT=$(python3 -I -c '
import socket
s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
python3 -m http.server $HPORT --bind 127.0.0.1 --directory $W/www >/dev/null 2>&1 &
HTTP=$!
trap 'kill $HTTP 2>/dev/null || true' EXIT
echo host-page > $W/www/index.html

# ---- 1: host only
LOG=$W/hostonly.log
for try in 1 2 3; do
    if build/vslop -net user,model=virtio,restrict=hostonly -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz \
        -timeout 60 -settle 3000 -failon 'Kernel panic|end trace' \
        -keys "netup; printf 'GET /index.html HTTP/1.0\\\\n\\\\n' | nc -w 5 10.0.2.2 $HPORT; echo rc-host=\$?; nc -w 3 192.0.2.7 80 </dev/null; echo rc-out=\$?; echo ho-done-\$((6*7)); poweroff -f\r" \
        -expect 'ho-done-42' </dev/null >$LOG 2>&1; then break; fi
    echo "hostonly test: boot $try failed$(grep -aq 'end trace' $LOG && echo ' (guest kernel crash)')"
done
if grep -aq 'host-page' $LOG && grep -aq 'rc-host=0' $LOG && grep -aq 'rc-out=[1-9]' $LOG && grep -aq 'ho-done-42' $LOG; then
    echo "PASS: restrict=hostonly: this host's server reached through 10.0.2.2; the outside refused"
else
    tail -n 30 $LOG
    echo "FAIL: restrict=hostonly (full log: $LOG)"
    exit 1
fi

# ---- 2: an isolated guest
LOG2=$W/isolated.log
for try in 1 2 3; do
    if build/vslop -net user,host,model=virtio,restrict=isolated -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz \
        -timeout 60 -settle 3000 -failon 'Kernel panic|end trace' \
        -keys "netup; nslookup example.com 10.0.2.3; printf 'GET /index.html HTTP/1.0\\\\n\\\\n' | nc -w 4 10.0.2.2 $HPORT; echo rc-host=\$?; nc -w 3 192.0.2.7 80 </dev/null; echo rc-out=\$?; ping -c 1 -W 2 192.0.2.7; echo iso-done-\$((6*7)); poweroff -f\r" \
        -expect 'iso-done-42' </dev/null >$LOG2 2>&1; then break; fi
    echo "isolated test: boot $try failed$(grep -aq 'end trace' $LOG2 && echo ' (guest kernel crash)')"
done
if grep -aq 'lease of 10.0.2.15 obtained' $LOG2 && grep -aqi "NXDOMAIN\|can't resolve\|server can't find" $LOG2 &&
   ! grep -aq 'host-page' $LOG2 && grep -aq 'rc-host=[1-9]' $LOG2 && grep -aq 'rc-out=[1-9]' $LOG2 && grep -aq 'iso-done-42' $LOG2 &&
   ! grep -aq 'bytes from 192.0.2.7' $LOG2; then
    echo "PASS: restrict=isolated: DHCP and the NAT's DNS (NXDOMAIN); 10.0.2.2 and the outside unreachable"
else
    tail -n 30 $LOG2
    echo "FAIL: restrict=isolated (full log: $LOG2)"
    exit 1
fi

