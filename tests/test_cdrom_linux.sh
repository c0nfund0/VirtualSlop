#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_ata.* src/dev/dev_ahci.* src/bios/bios_disk.* src/ctl/control.c src/disk/drives.*
# The control port's `cdrom insert|eject` (0.5) seen by a real Linux guest
# (Alpine's kernel, sr_mod) on KVM, on IDE and on AHCI: the guest reads
# disc A's first bytes from /dev/sr0; `cdrom insert` (a bare .iso name in
# -snapdir on IDE, the bundled vslop-tools.iso beside vslop on AHCI) puts
# disc B in and the guest's next read gives B's bytes (the unit attention
# made it drop its cache); after `cdrom eject` reading fails (no medium).
# Without -cdrom (0.7) the empty drive -cd-drive adds is there and takes
# a disc while the guest runs.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3 and
# build/test-alpine.iso (tests/test_iso_boot.sh downloads it). Skips without.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: cdrom insert/eject on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: cdrom insert/eject on KVM (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3; do command -v $c >/dev/null || { echo "SKIP: cdrom insert/eject on KVM (needs $c)"; exit 0; }; done
[ -s "$ISO" ] || { echo "SKIP: cdrom insert/eject on KVM (no $ISO)"; exit 0; }
make -s build/vslop
W=build/cdrom-linux
rm -rf $W; mkdir -p $W/bin
VS=
trap 'RC=$?; [ -n "$VS" ] && kill $VS 2>/dev/null; [ $RC != 0 ] || rm -rf $W' EXIT
bsdtar -xf $ISO -C $W boot/vmlinuz-virt boot/modloop-virt
MODS="cdrom sr_mod"
KO=""
for m in $MODS; do
    unsquashfs -q -d $W/m$m $W/boot/modloop-virt "modules/*/kernel/*/$m.ko" "modules/*/kernel/*/*/$m.ko" "modules/*/kernel/*/*/*/$m.ko" "modules/*/kernel/*/*/*/*/$m.ko" >/dev/null 2>&1 || true
    f=$(find $W/m$m -name "$m.ko" | head -1)
    [ -n "$f" ] && KO="$KO $f"
done
rm -f $W/boot/modloop-virt
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" $KO >/dev/null
for n in A B; do
    head -c $((2 << 20)) /dev/zero >$W/$n.iso
    printf 'vslop-cd%s-ok' $n | dd of=$W/$n.iso conv=notrunc 2>/dev/null
done
cp build/vslop $W/bin/vslop
cp $W/B.iso $W/bin/vslop-tools.iso
CTL="python3 tools/vslop_ctl.py"
# the guest: disc A, then wait (60 s) for B, then for no disc
KEYS="for m in $MODS; do insmod /lib/\$m.ko; done; sleep 2; echo cd-first-\$(head -c 12 /dev/sr0); \
i=0; while [ \$i -lt 60 ]; do m=\$(head -c 12 /dev/sr0 2>/dev/null); [ \"\$m\" = vslop-cdB-ok ] && break; sleep 1; i=\$((i+1)); done; echo cd-then-\$m; \
i=0; while [ \$i -lt 60 ]; do head -c 12 /dev/sr0 >/dev/null 2>&1 || break; sleep 1; i=\$((i+1)); done; echo cd-gone-\$i; echo cd-done-\$((6*7)); poweroff -f\r"
waitfor() {   # pattern log seconds
    t=0
    while [ $t -lt $3 ]; do
        tr -d '\r' <"$2" | grep -aq "$1" && return 0
        kill -0 $VS 2>/dev/null || return 1
        sleep 1; t=$((t + 1))
    done
    return 1
}
fail() { tail -n 30 "$2"; echo "FAIL: cdrom insert/eject on KVM: $1"; exit 1; }
for bus in ide ahci; do
    L=$W/$bus.log
    P=cdt$$$bus
    if [ $bus = ide ]; then WHAT=B.iso; else WHAT=tools; fi
    $W/bin/vslop -m 256 -$bus -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -timeout 150 -settle 2500 \
        -failon 'Kernel panic|end trace' -expect cd-done-42 -cdrom $W/A.iso -snapdir $W -control pipe:$P \
        -keys "$KEYS" </dev/null >$L 2>&1 &
    VS=$!
    waitfor 'cd-first-vslop-cdA-ok' $L 90 || fail "$bus: the guest did not read disc A" $L
    $CTL pipe:$P none cdrom | grep -q '^OK cdrom A.iso' || fail "$bus: cdrom does not show A.iso" $L
    $CTL pipe:$P none cdrom insert $WHAT >$W/r 2>&1 || { cat $W/r; fail "$bus: cdrom insert $WHAT" $L; }
    waitfor 'cd-then-vslop-cdB-ok' $L 70 || fail "$bus: the guest did not see disc B" $L
    $CTL pipe:$P none cdrom eject >$W/r 2>&1 || { cat $W/r; fail "$bus: cdrom eject" $L; }
    wait $VS || fail "$bus: the guest run" $L
    VS=
    tr -d '\r' <$L | grep -aq 'cd-gone-[0-9]' || fail "$bus: reading did not fail after eject" $L
    tr -d '\r' <$L | grep -aq 'cd-gone-60' && fail "$bus: the empty drive still read" $L
done
# no -cdrom (0.7): the empty drive -cd-drive adds, on AHCI's highest free port; a disc put in later is read
AKEYS="for m in $MODS; do insmod /lib/\$m.ko; done; sleep 2; echo cd-empty-\$(head -c 12 /dev/sr0 >/dev/null 2>&1 && echo read || echo none); \
i=0; while [ \$i -lt 60 ]; do m=\$(head -c 12 /dev/sr0 2>/dev/null); [ \"\$m\" = vslop-cdA-ok ] && break; sleep 1; i=\$((i+1)); done; echo cd-later-\$m; \
echo cd-done-\$((6*7)); poweroff -f\r"
L=$W/auto.log
P=cdt$$auto
$W/bin/vslop -m 256 -ahci -kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz -timeout 150 -settle 2500 \
    -failon 'Kernel panic|end trace' -expect cd-done-42 -snapdir $W -control pipe:$P \
    -keys "$AKEYS" </dev/null >$L 2>&1 &
VS=$!
waitfor 'cd-empty-none' $L 90 || fail "no -cdrom: the guest found no empty drive, or read a disc" $L
$CTL pipe:$P none cdrom | grep -q '^OK cdrom empty' || fail "no -cdrom: cdrom does not say empty" $L
$CTL pipe:$P none disk | grep -q '5 (empty) (CD)' || fail "no -cdrom: the drive is not on AHCI port 5" $L
$CTL pipe:$P none cdrom insert A.iso >$W/r 2>&1 || { cat $W/r; fail "no -cdrom: cdrom insert A.iso" $L; }
waitfor 'cd-later-vslop-cdA-ok' $L 70 || fail "no -cdrom: the guest did not read the disc put in" $L
wait $VS || fail "no -cdrom: the guest run" $L
VS=
echo "PASS: cdrom insert/eject on KVM: IDE (a .iso by name) and AHCI (the bundled tools disc): a Linux guest reads the new disc, then none; without -cdrom an empty drive (AHCI port 5) takes a disc later"
