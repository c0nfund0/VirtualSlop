#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/* src/dev/dev_e1000e.* src/dev/dev_virtio_net.* src/dev/dev_virtio.*
# Network card (e1000e) and user-mode NAT (-net user): boots Alpine's kernel
# with the e1000e driver module, gets an address by DHCP, pings the gateway,
# resolves a name through 10.0.2.3, and downloads a 16 MB file from an HTTP
# server on this host (reached as 10.0.2.2) and checks its MD5; then
# uploads 16 MB to it (HTTP POST) and checks the MD5 the host saw. That run
# has -net user,host (the guest may reach this host); a second, short run
# with plain -net user (the default since 2026-12-18: no host access) checks
# that 10.0.2.2 is refused while DHCP and DNS still work.
# NET_MODEL=virtio runs the same with virtio-net (-net user,model=virtio,
# Linux's virtio_net: checksum offload, TSO both ways, mergeable buffers).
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
AP=$(find $W/mods -name af_packet.ko | head -1)
MODEL=${NET_MODEL:-e1000e}
if [ "$MODEL" = virtio ]; then
    KO="$(find $W/mods -name failover.ko | head -1) $(find $W/mods -name net_failover.ko | head -1) $(find $W/mods -name virtio_net.ko | head -1)"
else
    KO=$(find $W/mods -name e1000e.ko | head -1)
fi
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" "$AP" $KO >/dev/null
head -c 16000000 /dev/urandom > $W/www/big
SUM=$(md5sum < $W/www/big | cut -d' ' -f1)
PORT=18080
python3 -m http.server $PORT --bind 127.0.0.1 --directory $W/www >/dev/null 2>&1 &
HTTP=$!
# the upload's sink: MD5 of what one connection on PORT+1 sent, into $W/up
python3 -I -c '
import hashlib, socket, sys
s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", int(sys.argv[1]))); s.listen(1); s.settimeout(120)
c, _ = s.accept(); h = hashlib.md5()
while True:
    b = c.recv(1 << 16)
    if not b: break
    h.update(b)
open(sys.argv[2], "w").write("up-md5 %s\n" % h.hexdigest())
' $((PORT + 1)) $W/up &
SINK=$!
trap 'kill $HTTP $SINK 2>/dev/null || true' EXIT
sleep 1
LOG=build/test-net.log
for try in 1 2 3; do
    if build/vslop -net user,host,model=$MODEL -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz -timeout 60 -settle 3000 \
        -failon 'Kernel panic|end trace' \
        -keys "netup; ping -c 2 10.0.2.2; nslookup localhost 10.0.2.3; wget -q -O - http://10.0.2.2:$PORT/big | md5sum; wget -q -O /tmp/b http://10.0.2.2:$PORT/big; nc 10.0.2.2 $((PORT + 1)) < /tmp/b; echo net-done-\$((6*7)); poweroff -f\r" \
        -expect 'net-done-42' </dev/null >$LOG 2>&1; then break; fi
    echo "network test: boot $try failed$(grep -aq 'end trace' $LOG && echo ' (guest kernel crash)')"
done
if grep -aq 'lease of 10.0.2.15 obtained' $LOG && grep -aq '64 bytes from 10.0.2.2' $LOG &&
   grep -aq 'Address:.*127.0.0.1' $LOG && grep -aq "$SUM  -" $LOG && grep -q "up-md5 $SUM" $W/up 2>/dev/null; then
    echo "PASS: network ($MODEL, ,host): DHCP, ping, DNS, 16 MB HTTP download and upload with matching MD5"
else
    tail -n 30 $LOG
    echo "FAIL: network test (full log: $LOG)"
    exit 1
fi

# the default: the same guest, no way to this host
LOG2=build/test-net-nohost.log
for try in 1 2 3; do
    if build/vslop -net user,model=$MODEL -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz -timeout 60 -settle 3000 \
        -failon 'Kernel panic|end trace' \
        -keys "netup; nslookup localhost 10.0.2.3; wget -q -T 5 -O - http://10.0.2.2:$PORT/big | md5sum; nc -w 3 10.0.2.2 $((PORT + 1)) </dev/null; echo nohost-done-\$((6*7)); poweroff -f\r" \
        -expect 'nohost-done-42' </dev/null >$LOG2 2>&1; then break; fi
    echo "network test (no host access): boot $try failed$(grep -aq 'end trace' $LOG2 && echo ' (guest kernel crash)')"
done
if grep -aq 'lease of 10.0.2.15 obtained' $LOG2 && grep -aq 'Address:.*127.0.0.1' $LOG2 && ! grep -aq "$SUM  -" $LOG2 &&
   grep -aqi 'refused' $LOG2 && grep -aq 'nohost-done-42' $LOG2; then
    echo "PASS: network ($MODEL, default): 10.0.2.2 refused, DHCP and DNS work"
else
    tail -n 30 $LOG2
    echo "FAIL: network test without host access (full log: $LOG2)"
    exit 1
fi
