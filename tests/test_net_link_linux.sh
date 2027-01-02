#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/net/net_link.* src/dev/dev_e1000e.* src/dev/dev_virtio_net.* src/ctl/control.*
# The network cable (0.7.0) with a real Linux guest on KVM (Alpine's
# kernel, its e1000e and virtio_net modules): card 0 an e1000e started
# with link=off, card 1 a virtio-net card with its cable in. The guest
# reads each interface's carrier (/sys/class/net/*/carrier: 0 and 1);
# then `nic 0 link on` and `nic 1 link off` on the control port, and the
# guest's carriers swap (the e1000e's from the LSC interrupt and its PHY,
# virtio_net's from the configuration interrupt and the status field).
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3 and
# build/test-alpine.iso (tests/test_iso_boot.sh downloads it); skips
# without. Not part of `make test` (module loading crashes guests now and
# then on the nested-KVM development machine, docs/QUESTIONS.md 11, as
# for tests/test_net.sh): each boot is tried 3 times.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: network cable on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: network cable on KVM (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3; do command -v $c >/dev/null || { echo "SKIP: network cable on KVM (needs $c)"; exit 0; }; done
[ -s "$ISO" ] || { echo "SKIP: network cable on KVM (no $ISO)"; exit 0; }
make -s build/vslop
W=build/netlink-linux
rm -rf $W; mkdir -p $W
trap 'RC=$?; [ $RC != 0 ] || rm -rf $W' EXIT
bsdtar -xf $ISO -C $W boot/vmlinuz-virt boot/modloop-virt
unsquashfs -q -d $W/mods $W/boot/modloop-virt >/dev/null
KO=""
for m in e1000e failover net_failover virtio_net; do KO="$KO $(find $W/mods -name $m.ko | head -1)"; done
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" $KO >/dev/null

. tests/free_port.sh; PORT=$(free_port); TOK=netlink$$
ctl() { python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK "$@" 2>&1 || true; }
log() { tr -d '\r' <$W/run.log; }
until_log() {   # PATTERN SECONDS: 0 = seen
    for i in $(seq 1 $2); do log | grep -aq "$1" && return 0; kill -0 $VM 2>/dev/null || return 1; sleep 1; done
    return 1
}
# the guest: both interfaces up, their carriers by driver; wait for the
# e1000e's to come and virtio_net's to go, then again
ST='for i in /sys/class/net/eth*; do echo $1 $(basename $(readlink $i/device/driver)) carrier=$(cat $i/carrier); done'
CAR='for i in /sys/class/net/eth*; do [ $(basename $(readlink $i/device/driver)) = $1 ] && cat $i/carrier; done'
KEYS="for m in e1000e failover net_failover virtio_net; do insmod /lib/\$m.ko; done; ifconfig eth0 up; ifconfig eth1 up; sleep 3; \
st() { $ST; }; car() { $CAR; }; st nl-a; echo nl-ready-\$((6*7)); \
i=0; while { [ \"\$(car e1000e)\" != 1 ] || [ \"\$(car virtio_net)\" != 0 ]; } && [ \$i -lt 300 ]; do sleep 0.1; i=\$((i+1)); done; \
st nl-b; echo nl-done-\$((6*7)); poweroff -f\r"
ok=0
for try in 1 2 3; do
    build/vslop -m 256 -net user,model=e1000e,link=off -nic user,model=virtio -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz \
        -control 127.0.0.1:$PORT,token=$TOK -timeout 120 -settle 2500 \
        -failon 'Kernel panic|end trace' -expect nl-done-42 -keys "$KEYS" </dev/null >$W/run.log 2>&1 &
    VM=$!
    if ! until_log 'nl-ready-42' 90; then
        kill $VM 2>/dev/null || true; wait $VM 2>/dev/null || true
        echo "  boot $try failed$(log | grep -aq 'end trace' && echo ' (guest kernel crash)')"; continue
    fi
    L0=$(ctl nic)
    A=$(ctl "nic 0 link on"); B=$(ctl "nic 1 link off")
    L1=$(ctl nic)
    if wait $VM; then ok=1; fi
    break
done
FAILS=0
if [ $ok = 1 ]; then
    L=$(log)
    echo "$L" | grep -aq 'nl-a e1000e carrier=0' || { echo "FAIL: the e1000e had a carrier with link=off: $(echo "$L" | grep -a '^nl-a')"; FAILS=$((FAILS + 1)); }
    echo "$L" | grep -aq 'nl-a virtio_net carrier=1' || { echo "FAIL: virtio_net had no carrier: $(echo "$L" | grep -a '^nl-a')"; FAILS=$((FAILS + 1)); }
    echo "$L" | grep -aq 'nl-b e1000e carrier=1' || { echo "FAIL: the e1000e's carrier did not come: $(echo "$L" | grep -a '^nl-b')"; FAILS=$((FAILS + 1)); }
    echo "$L" | grep -aq 'nl-b virtio_net carrier=0' || { echo "FAIL: virtio_net's carrier did not go: $(echo "$L" | grep -a '^nl-b')"; FAILS=$((FAILS + 1)); }
    case "$L0" in "OK nic 0 e1000e, NAT, link down; 1 virtio-net, NAT, link up") ;; *) echo "FAIL: nic before: $L0"; FAILS=$((FAILS + 1));; esac
    case "$L1" in "OK nic 0 e1000e, NAT, link up; 1 virtio-net, NAT, link down") ;; *) echo "FAIL: nic after: $L1"; FAILS=$((FAILS + 1));; esac
    case "$A" in "OK card 0 (e1000e, NAT): cable plugged in") ;; *) echo "FAIL: nic 0 link on: $A"; FAILS=$((FAILS + 1));; esac
    case "$B" in "OK card 1 (virtio-net, NAT): cable pulled out") ;; *) echo "FAIL: nic 1 link off: $B"; FAILS=$((FAILS + 1));; esac
else
    echo "FAIL: guest run"; FAILS=$((FAILS + 1))
fi
if [ $FAILS != 0 ]; then log | tail -n 40; cp $W/run.log build/netlink-linux.log 2>/dev/null || true; exit 1; fi
echo "PASS: network cable on KVM: an e1000e started with link=off has no carrier in Linux, virtio-net has one; nic 0 link on / nic 1 link off swap them (LSC, configuration interrupt)"
