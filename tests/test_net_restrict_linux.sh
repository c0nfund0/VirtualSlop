#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_user.* src/net/net_nohost.* src/net/net_dns.* src/net/net_pcap.* tests/pcap_check.py
# The restricted modes and packet capture with a real Linux guest
# (src/net/net_nohost.c, net_dns.c, net_pcap.c): Alpine's kernel with
# virtio_net, a busybox initramfs. HTTP by hand through busybox nc (this
# static busybox's wget crashes in the guest, with any network mode).
#  1. -net user,model=virtio,restrict=hostonly,capture=FILE: the guest
#     fetches a page from an HTTP server on this host's 127.0.0.1 through
#     10.0.2.2, and an outside address is refused (TCP reset at once).
#     The capture file is read back by tests/pcap_check.py: the pcap
#     header, every record, frames both ways, DHCP both ways.
#  2. -net user,host,restrict=isolated: DHCP works, the NAT's DNS answers
#     NXDOMAIN, and the guest reaches neither 10.0.2.2 (the same server)
#     nor an outside address.
#  3. The control port's `capture start NAME` / `capture stop` while the
#     guest pings 10.0.2.2, with the process sandbox on: the file in the
#     capture folder, `stat`'s line, a second start refused.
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

# ---- 1: host only, captured
LOG=$W/hostonly.log
for try in 1 2 3; do
    rm -f $W/cap.pcap
    if build/vslop -net user,model=virtio,restrict=hostonly,capture=$W/cap.pcap -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz \
        -timeout 60 -settle 3000 -failon 'Kernel panic|end trace' \
        -keys "netup; printf 'GET /index.html HTTP/1.0\\\\n\\\\n' | nc -w 5 10.0.2.2 $HPORT; echo rc-host=\$?; nc -w 3 192.0.2.7 80 </dev/null; echo rc-out=\$?; echo ho-done-\$((6*7)); poweroff -f\r" \
        -expect 'ho-done-42' </dev/null >$LOG 2>&1; then break; fi
    echo "hostonly test: boot $try failed$(grep -aq 'end trace' $LOG && echo ' (guest kernel crash)')"
done
if grep -aq 'host-page' $LOG && grep -aq 'rc-host=0' $LOG && grep -aq 'rc-out=[1-9]' $LOG && grep -aq 'ho-done-42' $LOG &&
   grep -aq "capturing card 0's frames into $W/cap.pcap" $LOG; then
    echo "PASS: restrict=hostonly: this host's server reached through 10.0.2.2; the outside refused"
else
    tail -n 30 $LOG
    echo "FAIL: restrict=hostonly (full log: $LOG)"
    exit 1
fi
R=$(python3 -I tests/pcap_check.py $W/cap.pcap --dhcp --min-frames 10) || { echo "$R"; echo "FAIL: the capture file (tests/pcap_check.py)"; exit 1; }
echo "PASS: capture=: $R"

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

# ---- 3: capture start/stop on the control port
. tests/free_port.sh; CPORT=$(free_port)
export VSLOP_TOKEN=cap-linux-$$
CTL="python3 tools/vslop_ctl.py 127.0.0.1:$CPORT env"
mkdir -p $W/caps
LOG3=$W/ctlcap.log
ok=0
for try in 1 2 3; do
    rm -f $W/caps/*
    build/vslop -net user,model=virtio -kernel $W/iso/boot/vmlinuz-virt -initrd $W/initrd.gz -capture-dir $W/caps \
        -control 127.0.0.1:$CPORT,token=$VSLOP_TOKEN -timeout 60 -settle 3000 -failon 'Kernel panic|end trace' \
        -keys "netup; echo cap-go-\$((6*7)); sleep 3; ping -c 3 10.0.2.2; sleep 3; echo cap-done-\$((6*7)); poweroff -f\r" \
        -expect 'cap-done-42' </dev/null >$LOG3 2>&1 &
    VM=$!
    i=0
    while [ $i -lt 400 ] && ! grep -aq '^cap-go-42' $LOG3 && kill -0 $VM 2>/dev/null; do sleep 0.1; i=$((i+1)); done
    S1=$($CTL capture start guest.pcap 2>&1 || true)
    S2=$($CTL capture start 0 again.pcap 2>&1 || true)
    sleep 5
    ST=$($CTL stat 2>&1 || true)
    S3=$($CTL capture stop 2>&1 || true)
    wait $VM && ok=1 || ok=0
    [ $ok = 1 ] && break
    echo "capture control test: boot $try failed$(grep -aq 'end trace' $LOG3 && echo ' (guest kernel crash)')"
done
printf '%s\n' "start: $S1" "second: $S2" "stop: $S3" "$ST" >$W/ctlcap-replies.log
if [ $ok = 1 ] && echo "$S1" | grep -q "capturing card 0's frames into .*/caps/guest.pcap" && echo "$S2" | grep -q 'is capturing' &&
   echo "$S3" | grep -q 'capture of card 0 stopped' && echo "$ST" | grep -q '^capture card 0: on, .*guest.pcap' &&
   R=$(python3 -I tests/pcap_check.py $W/caps/guest.pcap --min-frames 6); then
    echo "PASS: capture start/stop on the control port (sandbox on): $R"
else
    tail -n 20 $LOG3; cat $W/ctlcap-replies.log; echo "${R:-}"
    echo "FAIL: capture start/stop (logs: $LOG3, $W/ctlcap-replies.log)"
    exit 1
fi
