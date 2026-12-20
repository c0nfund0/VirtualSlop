#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_inet.* src/net/net_inet_proto.* src/net/net_seal.* src/net/net_user.* src/net/net_pcap.* src/host/host_posix.c src/dev/dev_virtio_net.* src/dev/dev_e1000e.*
# Internal networks with real Linux guests (src/net/net_inet.c): three
# vslops at once, Alpine's kernel and a busybox initramfs each.
#  A  -net internal=lab-PID (virtio-net), 192.168.200.1: waits for a file
#     with nc, prints its md5sum; `stat` on its control port.
#  B  -net internal=lab-PID,model=e1000e,mac=...,capture=FILE, 192.168.200.2
#     (the guest's driver must report that MAC address): pings
#     A, sends A 2 MB with nc (TCP segmentation in both cards), and its md5sum.
#  C  -net internal=other-PID, 192.168.200.3 (the same addresses, another
#     network): its pings to A get no answer.
# Pass: B's pings answered, A got the file whole (the same md5sum), C
# reached nothing, A's stat shows the network and a live peer, B's capture
# is a pcap file pcap_check.py reads, the member files are gone at the end.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3 and
# Alpine's ISO (build/test-alpine.iso, as tests/test_iso_boot.sh downloads
# it). Skips (exit 0) without them. Not part of `make test` (module
# loading, docs/QUESTIONS.md 11): the three boots are tried up to 3 times.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: internal network guest test (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: internal network guest test (needs a static busybox)"; exit 0; }
command -v bsdtar >/dev/null && command -v unsquashfs >/dev/null || { echo "SKIP: internal network guest test (needs bsdtar and unsquashfs)"; exit 0; }
[ -s "$ISO" ] || { echo "SKIP: internal network guest test (no $ISO; tests/test_iso_boot.sh downloads it)"; exit 0; }
make -s build/vslop
W=build/netinet-test
rm -rf $W; mkdir -p $W/iso $W/run
chmod 700 $W/run
bsdtar -xf $ISO -C $W/iso boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/mods $W/iso/boot/modloop-virt >/dev/null
AP=$(find $W/mods -name af_packet.ko | head -1)
KO="$(find $W/mods -name failover.ko | head -1) $(find $W/mods -name net_failover.ko | head -1) $(find $W/mods -name virtio_net.ko | head -1) $(find $W/mods -name e1000e.ko | head -1)"
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" "$AP" $KO >/dev/null
rm -rf $W/mods $W/iso/boot/modloop-virt
export XDG_RUNTIME_DIR=$PWD/$W/run   # the networks' folders: this test's own
. tests/free_port.sh
VIRTIO="insmod /lib/failover.ko; insmod /lib/net_failover.ko; insmod /lib/virtio_net.ko"
E1K="insmod /lib/e1000e.ko"
UP="for t in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do grep -q 1 /sys/class/net/eth0/carrier && break; sleep 0.1; done"
KRN="$W/iso/boot/vmlinuz-virt"
FAILON='Kernel panic|end trace'
export VSLOP_TOKEN=inet-linux-$$
ok=0
for try in 1 2 3; do
    rm -f $W/b.pcap $W/*.log
    CPORT=$(free_port)
    build/vslop -net internal=lab-$$ -kernel $KRN -initrd $W/initrd.gz -m 256 -settle 3000 -failon "$FAILON" -timeout 120 -control 127.0.0.1:$CPORT,token=$VSLOP_TOKEN \
        -keys "$VIRTIO; ifconfig eth0 192.168.200.1 netmask 255.255.255.0 up; $UP; echo a-ready-\$((6*7)); nc -l -p 5000 > /tmp/got; md5sum /tmp/got; echo a-done-\$((6*7)); sleep 1; poweroff -f\r" \
        -expect a-done-42 </dev/null >$W/a.log 2>&1 &
    A=$!
    build/vslop -net internal=other-$$ -kernel $KRN -initrd $W/initrd.gz -m 256 -settle 3000 -failon "$FAILON" -timeout 90 \
        -keys "$VIRTIO; ifconfig eth0 192.168.200.3 netmask 255.255.255.0 up; $UP; sleep 3; ping -c 3 -W 1 192.168.200.1; echo c-ping-rc=\$?; echo c-done-\$((6*7)); poweroff -f\r" \
        -expect c-done-42 </dev/null >$W/c.log 2>&1 &
    C=$!
    i=0
    while [ $i -lt 600 ] && ! grep -aq '^a-ready-42' $W/a.log && kill -0 $A 2>/dev/null; do sleep 0.1; i=$((i+1)); done
    build/vslop -net internal=lab-$$,model=e1000e,mac=52:54:00:00:be:ef,capture=$W/b.pcap -kernel $KRN -initrd $W/initrd.gz -m 256 -settle 3000 -failon "$FAILON" -timeout 90 \
        -keys "$E1K; ifconfig eth0 192.168.200.2 netmask 255.255.255.0 up; $UP; ping -c 3 -W 2 192.168.200.1; echo b-ping-rc=\$?; dd if=/dev/urandom of=/tmp/f bs=1k count=2048 2>/dev/null; md5sum /tmp/f; nc 192.168.200.1 5000 < /tmp/f; echo b-done-\$((6*7)); poweroff -f\r" \
        -expect b-done-42 </dev/null >$W/b.log 2>&1 &
    B=$!
    i=0
    while [ $i -lt 600 ] && ! grep -aq 'b-ping-rc=' $W/b.log && kill -0 $B 2>/dev/null; do sleep 0.1; i=$((i+1)); done
    ST=$(python3 tools/vslop_ctl.py 127.0.0.1:$CPORT env stat 2>&1 || true)
    ra=0; rb=0; rc=0
    wait $B || rb=$?
    wait $A || ra=$?
    wait $C || rc=$?
    [ $ra = 0 ] && [ $rb = 0 ] && [ $rc = 0 ] && { ok=1; break; }
    echo "internal network test: try $try failed (A $ra, B $rb, C $rc)$(grep -aq 'end trace' $W/*.log && echo ' (guest kernel crash)')"
done
printf '%s\n' "$ST" >$W/stat.log
if [ $ok != 1 ]; then
    for g in a b c; do echo "--- $g"; tail -n 25 $W/$g.log; done
    echo "FAIL: internal network guests did not finish (logs: $W/a.log b.log c.log)"
    exit 1
fi
SA=$(tr -d '\r' <$W/a.log | grep -a '^[0-9a-f]\{32\}  /tmp/got$' | tail -n 1 | cut -d' ' -f1)
SB=$(tr -d '\r' <$W/b.log | grep -a '^[0-9a-f]\{32\}  /tmp/f$' | tail -n 1 | cut -d' ' -f1)
if grep -aq 'b-ping-rc=0' $W/b.log && grep -aq '3 packets transmitted, 3 packets received' $W/b.log && [ -n "$SA" ] && [ "$SA" = "$SB" ]; then
    echo "PASS: two guests on internal network lab-$$ (virtio-net and e1000e): pings answered, 2 MB over TCP arrived whole (md5 $SA)"
else
    for g in a b; do echo "--- $g"; tail -n 25 $W/$g.log; done
    echo "FAIL: ping or file transfer between the two guests (md5 A '$SA', B '$SB')"
    exit 1
fi
if grep -aq 'eth0: (PCI Express.*52:54:00:00:be:ef' $W/b.log; then
    echo "PASS: mac= on an internal card: the guest's e1000e has 52:54:00:00:be:ef"
else
    grep -a 'e1000e.*eth0' $W/b.log | head -3
    echo "FAIL: B's MAC address is not the mac= given"
    exit 1
fi
if grep -aq 'c-ping-rc=1' $W/c.log && grep -aq '3 packets transmitted, 0 packets received' $W/c.log; then
    echo "PASS: a guest on another internal network reaches nothing"
else
    tail -n 25 $W/c.log
    echo "FAIL: the guest on internal network other-$$ was answered"
    exit 1
fi
if echo "$ST" | grep -q "^internal card 0: network lab-$$, 127.0.0.1:[0-9]*; peers 1 live of 1 known; frames to peers [1-9]"; then
    echo "PASS: stat: $(echo "$ST" | grep '^internal card 0' | cut -c1-120)..."
else
    cat $W/stat.log
    echo "FAIL: stat's internal network line"
    exit 1
fi
R=$(python3 -I tests/pcap_check.py $W/b.pcap --min-frames 100 --peers) || { echo "$R"; echo "FAIL: B's capture"; exit 1; }
echo "PASS: capture= on an internal card: $R"
left=$(find $W/run -name '*.member' | wc -l)
[ "$left" = 0 ] || { find $W/run -name '*.member'; echo "FAIL: $left member file(s) left after the three vslops ended"; exit 1; }
echo "PASS: every member file removed at exit"
