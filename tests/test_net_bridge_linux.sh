#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_bridge.* src/net/net_rate.* src/net/net_user.* src/host/host_posix.c src/host/sandbox_posix.c src/dev/dev_virtio_net.* src/dev/dev_e1000e.*
# Bridged networking with real Linux guests (-net bridge,ifname=NAME), no
# root: in a user and network namespace of this test's own (unshare -rn)
# a "LAN" - bridge br0 at 192.168.78.1 with busybox udhcpd on it - and two
# TAP devices on it, owned by this user (as docs/BRIDGED_NET.md makes
# them). Two vslops at once, Alpine's kernel and a busybox initramfs each,
# under the sandbox as always:
#  A  -net bridge,ifname=vsbr0 (virtio-net), -uuid U1, rate=2M
#  B  -net bridge,ifname=vsbr1,model=e1000e, -uuid U2
# Each gets its address from the LAN's DHCP server, pings 192.168.78.1
# and the other guest. Pass: two different leases, each for that VM's own
# MAC (52:54:00 + three bytes of its -uuid, the same at every start), every
# ping answered, A's
# `stat` shows the bridged card up with frames both ways.
# Needs /dev/kvm, unprivileged user namespaces with TAP, a static busybox
# (with udhcpd), bsdtar, unsquashfs, python3 and Alpine's ISO
# (build/test-alpine.iso, as tests/test_iso_boot.sh downloads it). Skips
# (exit 0) without them. Not part of `make test` (a guest test, as
# test_net_inet_linux.sh): `make test-changed EXTRA=1` runs it.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: bridged guest test (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' && "$BB" --list | grep -qx udhcpd || { echo "SKIP: bridged guest test (needs a static busybox with udhcpd)"; exit 0; }
command -v bsdtar >/dev/null && command -v unsquashfs >/dev/null || { echo "SKIP: bridged guest test (needs bsdtar and unsquashfs)"; exit 0; }
[ -s "$ISO" ] || { echo "SKIP: bridged guest test (no $ISO; tests/test_iso_boot.sh downloads it)"; exit 0; }
unshare -rn sh -c 'ip tuntap add vsbr0 mode tap user 0' 2>/dev/null || { echo "SKIP: bridged guest test (no TAP device in a user namespace here)"; exit 0; }
make -s build/vslop
W=$PWD/build/netbridge-test
rm -rf $W; mkdir -p $W/iso
bsdtar -xf $ISO -C $W/iso boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/mods $W/iso/boot/modloop-virt >/dev/null
AP=$(find $W/mods -name af_packet.ko | head -1)
python3 tests/make_net_initrd.py $W/initrd-v.gz "$BB" "$AP" $(find $W/mods -name failover.ko | head -1) $(find $W/mods -name net_failover.ko | head -1) $(find $W/mods -name virtio_net.ko | head -1) >/dev/null
python3 tests/make_net_initrd.py $W/initrd-e.gz "$BB" "$AP" $(find $W/mods -name e1000e.ko | head -1) >/dev/null
rm -rf $W/mods $W/iso/boot/modloop-virt
umask 077
printf 'start 192.168.78.50\nend 192.168.78.99\ninterface br0\nmax_leases 50\nlease_file %s/leases\npidfile %s/udhcpd.pid\noption subnet 255.255.255.0\noption router 192.168.78.1\noption dns 192.168.78.1\nstatic_lease 52:54:00:39:f7:69 192.168.78.50\nstatic_lease 52:54:00:4b:7d:fb 192.168.78.51\n' "$W" "$W" >$W/udhcpd.conf
: >$W/leases
. tests/free_port.sh
CPORT=$(free_port)
export VSLOP_TOKEN=bridge-linux-$$
KRN=$W/iso/boot/vmlinuz-virt
FAILON='Kernel panic|end trace'
U1=8d3b52a1-0c4e-4f3a-9b7e-1a2b3c4d5e01
U2=8d3b52a1-0c4e-4f3a-9b7e-1a2b3c4d5e02
# each guest: DHCP, ping the LAN's router, then the other guest. The MACs
# come from the -uuids (stable: the server has a fixed lease for each).
GUEST='true; true; true; netup; ip=$(ifconfig eth0 | sed -n "s/.*inet addr:\\([0-9.]*\\).*/\\1/p"); cat /sys/class/net/eth0/address; ping -c 3 -W 2 192.168.78.1; echo ping-gw-rc=$?; sleep 4; for o in 50 51; do [ "192.168.78.$o" = "$ip" ] || { ping -c 2 -W 2 192.168.78.$o; echo ping-peer-rc=$?; }; done'
cat >$W/run.sh <<EOF
set -e
ip link add br0 type bridge
for t in vsbr0 vsbr1; do ip tuntap add \$t mode tap user 0; ip link set \$t master br0 up; done
ip link set lo up; ip link set br0 up; ip addr add 192.168.78.1/24 dev br0
"$BB" udhcpd -f $W/udhcpd.conf >$W/udhcpd.log 2>&1 &
D=\$!
build/vslop -net bridge,ifname=vsbr0,rate=2M -uuid $U1 -kernel $KRN -initrd $W/initrd-v.gz -m 256 -settle 3000 -failon "$FAILON" -timeout 120 \\
    -control 127.0.0.1:$CPORT,token=\$VSLOP_TOKEN -keys '$GUEST; sleep 2; echo a-done-\$((6*7)); sleep 3; poweroff -f\r' -expect a-done-42 </dev/null >$W/a.log 2>&1 &
A=\$!
build/vslop -net bridge,ifname=vsbr1,model=e1000e -uuid $U2 -kernel $KRN -initrd $W/initrd-e.gz -m 256 -settle 3000 -failon "$FAILON" -timeout 120 \\
    -keys '$GUEST; echo b-done-\$((6*7)); poweroff -f\r' -expect b-done-42 </dev/null >$W/b.log 2>&1 &
B=\$!
i=0
while [ \$i -lt 900 ] && ! grep -aq 'a-done-42' $W/a.log && kill -0 \$A 2>/dev/null; do sleep 0.1; i=\$((i+1)); done
python3 tools/vslop_ctl.py 127.0.0.1:$CPORT env stat >$W/stat.log 2>&1 || true
ra=0; rb=0
wait \$A || ra=\$?
wait \$B || rb=\$?
kill \$D 2>/dev/null || true
echo "vslops: A \$ra B \$rb"
[ \$ra = 0 ] && [ \$rb = 0 ]
EOF
ok=0
for try in 1 2 3; do
    if unshare -rn sh $W/run.sh >$W/run.log 2>&1; then ok=1; break; fi
    echo "bridged guest test: try $try failed ($(tail -n 1 $W/run.log))"
done
if [ $ok != 1 ]; then
    for g in a b; do echo "--- $g"; tail -n 25 $W/$g.log; done
    cat $W/run.log $W/udhcpd.log
    echo "FAIL: bridged guests did not finish (logs: $W/a.log b.log)"
    exit 1
fi
fail=0
LA=$(tr -d '\r' <$W/a.log | sed -n 's/^dhcp: eth0 \(192\.168\.78\.[0-9]*\) router 192.168.78.1.*/\1/p' | tail -n 1)
LB=$(tr -d '\r' <$W/b.log | sed -n 's/^dhcp: eth0 \(192\.168\.78\.[0-9]*\) router 192.168.78.1.*/\1/p' | tail -n 1)
MA=$(tr -d '\r' <$W/a.log | grep -a '^52:54:00:[0-9a-f:]*$' | tail -n 1)
MB=$(tr -d '\r' <$W/b.log | grep -a '^52:54:00:[0-9a-f:]*$' | tail -n 1)
if [ "$LA" = 192.168.78.50 ] && [ "$LB" = 192.168.78.51 ] && [ "$MA" = 52:54:00:39:f7:69 ] && [ "$MB" = 52:54:00:4b:7d:fb ]; then
    echo "PASS: two bridged guests got the LAN's DHCP leases: A $LA ($MA, virtio-net), B $LB ($MB, e1000e)"
else
    echo "FAIL: DHCP over the bridge: A '$LA' '$MA', B '$LB' '$MB'"; fail=1
fi
for g in a b; do
    if grep -aq 'ping-gw-rc=0' $W/$g.log && grep -aq 'ping-peer-rc=0' $W/$g.log; then
        echo "PASS: guest $(echo $g | tr ab AB) pinged the LAN's router and the other guest"
    else
        tail -n 20 $W/$g.log; echo "FAIL: guest $g's pings"; fail=1
    fi
done
if grep -q '^bridge card 0: vsbr0, up; in [1-9][0-9]* frames .* out [1-9][0-9]* frames' $W/stat.log && grep -q '^rate card 0: in 2M' $W/stat.log; then
    echo "PASS: stat: $(grep '^bridge card 0' $W/stat.log | cut -c1-100)..."
else
    cat $W/stat.log; echo "FAIL: stat's bridge and rate lines"; fail=1
fi
[ $fail = 0 ] || exit 1
