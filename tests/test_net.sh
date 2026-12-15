#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Network card (e1000e) and user-mode NAT (-net user): boots Alpine's kernel
# with the e1000e driver module, gets an address by DHCP, pings the gateway,
# resolves a name through 10.0.2.3, and downloads a 16 MB file from an HTTP
# server on this host (reached as 10.0.2.2) and checks its MD5.
#
# Needs /dev/kvm, a static busybox, bsdtar and unsquashfs, python3, and
# Alpine's ISO (build/test-alpine.iso, as tests/test_iso_boot.sh downloads
# it): its kernel and modules must match. Skips (exit 0) without them.
# Not part of `make test`: on the development machine (nested KVM under
# VirtualBox) Linux guests crash intermittently while loading modules
# (docs/QUESTIONS.md 11), so each boot is tried up to 3 times.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: network test (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: network test (needs a static busybox)"; exit 0; }
command -v bsdtar >/dev/null && command -v unsquashfs >/dev/null || { echo "SKIP: network test (needs bsdtar and unsquashfs)"; exit 0; }
[ -s "$ISO" ] || { echo "SKIP: network test (no $ISO; tests/test_iso_boot.sh downloads it)"; exit 0; }
make -s build/vslop
W=build/nettest
rm -rf $W; mkdir -p $W/iso $W/www
bsdtar -xf $ISO -C $W/iso boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/mods $W/iso/boot/modloop-virt >/dev/null
KO=$(find $W/mods -name e1000e.ko | head -1); AP=$(find $W/mods -name af_packet.ko | head -1)
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" "$AP" "$KO" >/dev/null
head -c 16000000 /dev/urandom > $W/www/big
SUM=$(md5sum < $W/www/big | cut -d' ' -f1)
PORT=18080
python3 -m http.server $PORT --bind 127.0.0.1 --directory $W/www >/dev/null 2>&1 &
HTTP=$!
trap 'kill $HTTP 2>/dev/null' EXIT
sleep 1
LOG=build/test-net.log
for try in 1 2 3; do
    if build/vslop -net user -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz -timeout 60 -settle 3000 \
        -failon 'Kernel panic|end trace' \
        -keys "netup; ping -c 2 10.0.2.2; nslookup localhost 10.0.2.3; wget -q -O - http://10.0.2.2:$PORT/big | md5sum; echo net-done-\$((6*7)); poweroff -f\r" \
        -expect 'net-done-42' </dev/null >$LOG 2>&1; then break; fi
    echo "network test: boot $try failed$(grep -aq 'end trace' $LOG && echo ' (guest kernel crash)')"
done
if grep -aq 'lease of 10.0.2.15 obtained' $LOG && grep -aq '64 bytes from 10.0.2.2' $LOG &&
   grep -aq 'Address:.*127.0.0.1' $LOG && grep -aq "$SUM" $LOG; then
    echo "PASS: network: e1000e driver, DHCP, ping, DNS, 16 MB HTTP download with matching MD5"
else
    tail -n 30 $LOG
    echo "FAIL: network test (full log: $LOG)"
    exit 1
fi
