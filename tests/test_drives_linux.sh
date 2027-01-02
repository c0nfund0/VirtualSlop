#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/drives.c src/disk/drives.h
# -drive (src/disk/drives.c): several disks and CDs on every controller,
# with Alpine's kernel on KVM. One boot with
#   -drive a.raw,bus=virtio            -> hd on virtio-blk (00:07.0), vda
#   -drive b.raw,bus=virtio            -> an extra virtio-blk device (00:12.0), vdb
#   -drive c.raw,bus=ahci              -> AHCI port 0, sda
#   -drive d.raw,bus=ide               -> IDE primary slave (hd is not on IDE: master), sdX
#   -drive e.iso,media=cdrom,bus=ahci  -> the CD (cd) on AHCI
# Each disk is a different size and starts with its own marker sector; the
# guest must list each with its size, read its marker, and see distinct
# serials (VSLOP-VD-0001/0002, VSLOP-HD-0004/0005). A write to the extra
# virtio disk reaches its image. A live snapshot of this machine (drives
# and cards in use) is saved and loaded (tests/test_snapshot_linux.sh).
# With NIC=1 (the default) it also checks two network cards: -net user and
# -nic user,model=virtio,... each get a DHCP address from their own NAT.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3 and
# build/test-alpine.iso (tests/test_iso_boot.sh downloads it). Skips without.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: -drive on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: -drive on KVM (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3; do command -v $c >/dev/null || { echo "SKIP: -drive on KVM (needs $c)"; exit 0; }; done
[ -s "$ISO" ] || { echo "SKIP: -drive on KVM (no $ISO)"; exit 0; }
make -s build/vslop
W=build/drives-linux
rm -rf $W; mkdir -p $W
trap 'RC=$?; [ $RC != 0 ] || rm -rf $W' EXIT
bsdtar -xf $ISO -C $W boot/vmlinuz-virt boot/modloop-virt
MODS="virtio_blk crc64 crc64_rocksoft_generic crc64-rocksoft t10-pi sd_mod cdrom sr_mod failover net_failover virtio_net e1000e af_packet"
KO=""
for m in $MODS; do
    unsquashfs -q -d $W/m$m $W/boot/modloop-virt "modules/*/kernel/*/$m.ko" "modules/*/kernel/*/*/$m.ko" "modules/*/kernel/*/*/*/$m.ko" "modules/*/kernel/*/*/*/*/$m.ko" "modules/*/kernel/*/*/*/*/*/$m.ko" >/dev/null 2>&1 || true
    f=$(find $W/m$m -name "$m.ko" | head -1)
    [ -n "$f" ] && KO="$KO $f"
done
rm -f $W/boot/modloop-virt
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" $KO >/dev/null
LOAD="for m in $MODS; do [ -f /lib/\$m.ko ] && insmod /lib/\$m.ko; done; sleep 2"

# the images: sizes 8, 12, 16, 20 MB; sector 0 says which one it is
i=0
for n in a b c d; do
    i=$((i + 1))
    truncate -s $(( (4 + 4 * i) << 20 )) $W/$n.raw
    printf 'vslop-drive-%s-marker' $n | dd of=$W/$n.raw conv=notrunc 2>/dev/null
done
head -c $((4 << 20)) /dev/zero >$W/e.iso
printf 'vslop-drive-e-marker' | dd of=$W/e.iso conv=notrunc 2>/dev/null

NETK=""
if [ "${NIC:-1}" = 1 ]; then   # a web server on the host: card 1 (,host) may reach it, card 0 (nohost) not
    . tests/free_port.sh
    HP=$(free_port)
    mkdir -p $W/www; echo vslop-nic-served >$W/www/m.txt
    python3 -m http.server $HP --bind 127.0.0.1 --directory $W/www >$W/http.log 2>&1 &
    HTTP=$!
    trap 'RC=$?; kill $HTTP 2>/dev/null; [ $RC != 0 ] || rm -rf $W' EXIT
    NETK="for e in eth0 eth1; do ifconfig \$e up; done; sleep 2; for e in eth0 eth1; do udhcpc -i \$e -s /bin/dhcp.script -q -n -t 5 2>&1 | grep -o 'dhcp: .*'; done; \
for e in eth0 eth1; do echo mac-\$e \$(cat /sys/class/net/\$e/address) \$(basename \$(readlink /sys/class/net/\$e/device/driver)); done; \
echo via1=\$(echo GET /m.txt | nc -w 3 10.0.3.2 $HP 2>&1 | grep -o 'vslop-nic-served'); echo via0=\$(echo GET /m.txt | nc -w 3 10.0.2.2 $HP 2>&1 | head -c 40 | tr -c 'a-z0-9-' _);"
fi
KEYS="$LOAD; for b in /sys/block/vd* /sys/block/sd* /sys/block/sr*; do n=\${b##*/}; echo blk \$n \$(cat \$b/size) \$(cat \$b/serial 2>/dev/null || tr -dc 'A-Z0-9-' <\$b/device/vpd_pg80 2>/dev/null) \$(head -c 20 /dev/\$n | tr -c 'a-z0-9-' _); done; \
echo vslop-drive-written | dd of=/dev/vdb seek=1 conv=notrunc,fsync 2>/dev/null; $NETK echo drives-done-\$((6*7)); poweroff -f\r"
NETOPT=""
[ "${NIC:-1}" = 1 ] && NETOPT="-net user,model=e1000e -nic user,model=virtio,host"
ok=0
for try in 1 2 3; do
    if build/vslop -m 256 -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -timeout 120 -settle 2500 \
           -failon 'Kernel panic|end trace' -expect drives-done-42 \
           -drive $W/a.raw,bus=virtio -drive $W/b.raw,bus=virtio -drive $W/c.raw,bus=ahci -drive $W/d.raw,bus=ide \
           -drive $W/e.iso,media=cdrom,bus=ahci $NETOPT -keys "$KEYS" </dev/null >$W/run.log 2>&1; then ok=1; break; fi
    echo "  boot $try failed$(grep -aq 'end trace' $W/run.log && echo ' (guest kernel crash)')"
done
[ $ok = 1 ] || { tail -n 40 $W/run.log; cp $W/run.log build/drives-linux.log; echo "FAIL: -drive guest run"; exit 1; }
tr -d '\r' <$W/run.log | grep -a '^blk ' | sort -u >$W/blk
FAILS=0
chk() {   # marker size(sectors) serial-pattern
    if grep -q "^blk [a-z]* $2 $3 vslop-drive-$1-marker" $W/blk; then :; else
        echo "FAIL: drive $1 ($2 sectors, serial $3) not seen"; FAILS=$((FAILS + 1)); fi
}
chk a 16384 VSLOP-VD-0001
chk b 24576 VSLOP-VD-0002
chk c 32768 'VSLOP-HD-000[0-9]'
chk d 40960 'VSLOP-HD-000[0-9]'
grep -q "^blk sr[0-9] .*vslop-drive-e-marker" $W/blk || { echo "FAIL: the AHCI CD not seen"; FAILS=$((FAILS + 1)); }
dd if=$W/b.raw bs=512 skip=1 count=1 2>/dev/null | grep -q vslop-drive-written || { echo "FAIL: the write to vdb did not reach b.raw"; FAILS=$((FAILS + 1)); }
S1=$(grep '^blk sd' $W/blk | awk '{print $4}' | sort -u | wc -l)
[ "$S1" = 2 ] || { echo "FAIL: the two SATA/IDE disks do not have distinct serials"; FAILS=$((FAILS + 1)); }
MSG="$(wc -l <$W/blk) block devices: 2 virtio-blk, AHCI and IDE disks, AHCI CD, each its size, marker and serial; a write to the extra disk reached its image"
if [ "${NIC:-1}" = 1 ]; then
    tr -d '\r' <$W/run.log | grep -a 'dhcp: eth' | sort -u >$W/dhcp
    if grep -q 'dhcp: eth[01] 10.0.2.15 router 10.0.2.2' $W/dhcp && grep -q 'dhcp: eth[01] 10.0.3.15 router 10.0.3.2' $W/dhcp; then
        MSG="$MSG; two NICs: 10.0.2.15 and 10.0.3.15 by DHCP from their own NATs"
        L=$(tr -d '\r' <$W/run.log)
        if echo "$L" | grep -q 'via1=vslop-nic-served' && ! echo "$L" | grep -q 'via0=vslop-nic-served' &&
           echo "$L" | grep -q 'mac-eth. 52:54:00:12:34:56 e1000e' && echo "$L" | grep -q 'mac-eth. 52:54:00:12:34:57 virtio_net'; then
            MSG="$MSG (e1000e 52:54:00:12:34:56 + virtio-net ..:57); the host's web server through card 1 (,host), not card 0 (nohost)"
        else
            echo "$L" | grep -a 'via\|mac-'; echo "FAIL: two NICs: traffic or models"; FAILS=$((FAILS + 1))
        fi
    else
        echo "FAIL: two NICs: $(cat $W/dhcp)"; FAILS=$((FAILS + 1))
    fi
fi
if [ $FAILS != 0 ]; then cat $W/blk; cp $W/run.log build/drives-linux.log; exit 1; fi

# a live snapshot of such a machine (0.3): every drive and both cards in
# use by the guest's drivers when it is saved; after two loads the extra
# virtio-blk disk, the AHCI disk and card 1's NAT still work
SNAP_MSG="snapshot not run (NIC=0)"
if [ "${NIC:-1}" = 1 ]; then
    UP="for e in eth0 eth1; do ifconfig \$e up; done; sleep 2; for e in eth0 eth1; do udhcpc -i \$e -s /bin/dhcp.script -q -n -t 5 >/dev/null 2>&1; done; head -c 20 /dev/vdb >/dev/null"
    # the AHCI disk (c) and the IDE disk (d) are both sd*, named in the
    # order their drivers happen to probe: read both, look for c's marker
    AFTER="for n in vdb sda sdb; do echo got-\$(head -c 20 /dev/\$n | tr -c 'a-z0-9-' _); done; echo got-\$(echo GET /m.txt | nc -w 3 10.0.3.2 $HP 2>&1 | grep -o 'vslop-nic-served')"
    if SNAP_INITRD=$W/initrd.gz VSLOP_TEST_KERNEL=$W/boot/vmlinuz-virt \
       SNAP_OPTS="-smp 2 -drive $W/a.raw,bus=virtio -drive $W/b.raw,bus=virtio -drive $W/c.raw,bus=ahci -drive $W/d.raw,bus=ide -drive $W/e.iso,media=cdrom,bus=ahci $NETOPT" \
       SNAP_PREP="$LOAD; $UP" SNAP_AFTER="$AFTER" \
       SNAP_AFTER_RX='got-vslop-drive-b-marker.*got-vslop-drive-c-marker.*got-vslop-nic-served' \
       sh tests/test_snapshot_linux.sh >$W/snap.out 2>&1 && grep -q '^PASS' $W/snap.out; then
        SNAP_MSG="a live snapshot with them all running saved and loaded twice; the extra virtio-blk and AHCI disks and card 1 work after it"
    else
        cat $W/snap.out; echo "FAIL: live snapshot of a machine with extra drives and cards"; exit 1
    fi
fi
echo "PASS: -drive on KVM: $MSG; $SNAP_MSG"
