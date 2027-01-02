#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/drives.* src/dev/dev_ahci.* src/ctl/control.* src/core/vslop_config.* src/core/sandbox.*
# Disk hot-plug (0.6) with a real Linux guest on KVM (Alpine's kernel:
# libata and ahci built in, its own sd_mod), started from a VM folder
# (-config vm.cfg, the process sandbox on as always) with one read-only
# AHCI disk (so only disk attach's own sandbox rule lets vslop open the
# VM folder's files):
#   - `disk attach hot.img` on the control port while the guest runs: the
#     guest's ahci driver sees the SATA hot-plug and makes /dev/sdb, of the
#     image's size, reading the marker the host put in sector 0; vm.cfg has
#     gained "disk = hot.img,bus=ahci"
#   - the guest writes a sector (fsync); `disk detach N`: /dev/sdb goes
#     away in the guest, vm.cfg loses the line, and the guest's sector is in
#     hot.img on the host
#   - refusals while running: a path, the boot disk
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3 and
# build/test-alpine.iso (tests/test_iso_boot.sh downloads it). Skips
# without. Module loading crashes guests now and then on the nested-KVM
# development machine (docs/QUESTIONS.md 11): each boot is tried 3 times.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: disk hot-plug on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: disk hot-plug on KVM (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3; do command -v $c >/dev/null || { echo "SKIP: disk hot-plug on KVM (needs $c)"; exit 0; }; done
[ -s "$ISO" ] || { echo "SKIP: disk hot-plug on KVM (no $ISO)"; exit 0; }
make -s build/vslop
W=build/hotplug-linux
rm -rf $W; mkdir -p $W/vm
trap 'RC=$?; [ $RC != 0 ] || rm -rf $W' EXIT
bsdtar -xf $ISO -C $W boot/vmlinuz-virt boot/modloop-virt
MODS="crc64 crc64_rocksoft_generic crc64-rocksoft t10-pi sd_mod"
KO=""
for m in $MODS; do
    unsquashfs -q -d $W/m$m $W/boot/modloop-virt "modules/*/kernel/*/$m.ko" "modules/*/kernel/*/*/$m.ko" >/dev/null 2>&1 || true
    f=$(find $W/m$m -name "$m.ko" | head -1)
    [ -n "$f" ] && KO="$KO $f"
done
rm -f $W/boot/modloop-virt
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" $KO >/dev/null
LOAD="for m in $MODS; do [ -f /lib/\$m.ko ] && insmod /lib/\$m.ko; done; sleep 2"

truncate -s 16M $W/vm/base.raw
truncate -s 24M $W/vm/hot.img
printf 'vslop-hot-marker' | dd of=$W/vm/hot.img conv=notrunc 2>/dev/null
K=$(cd $W && pwd)
printf 'format = 2\nm = 256\nkernel = %s/boot/vmlinuz-virt\ninitrd = %s/initrd.gz\nahci\ndisk = base.raw,bus=ahci,ro\n' "$K" "$K" >$W/vm/vm.cfg
cp $W/vm/vm.cfg $W/cfg.before

. tests/free_port.sh; PORT=$(free_port); TOK=hotplug$$
ctl() { python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK "$@" 2>&1 || true; }
log() { tr -d '\r' <$W/run.log; }
until_log() {   # PATTERN SECONDS: 0 = seen
    for i in $(seq 1 $2); do log | grep -aq "$1" && return 0; kill -0 $VM 2>/dev/null || return 1; sleep 1; done
    return 1
}
# the guest: wait for sdb, show it, write a sector, wait for it to go
KEYS="$LOAD; echo hp-ready-\$((6*7)); i=0; while [ ! -e /sys/block/sdb ] && [ \$i -lt 60 ]; do sleep 1; i=\$((i+1)); done; \
echo hp-seen \$(cat /sys/block/sdb/size) \$(head -c 16 /dev/sdb | tr -c 'a-z0-9-' _); \
echo vslop-hot-written | dd of=/dev/sdb bs=512 seek=1 conv=notrunc,fsync 2>/dev/null && echo hp-written-\$((6*7)); \
i=0; while [ -e /sys/block/sdb ] && [ \$i -lt 60 ]; do sleep 1; i=\$((i+1)); done; \
echo hp-gone=\$([ -e /sys/block/sdb ] && echo no || echo yes) \$(dmesg | grep -c 'hotplug\\|SATA link up'); echo hp-done-\$((6*7)); poweroff -f\r"
FAILS=0
ok=0
for try in 1 2 3; do
    build/vslop -config $W/vm/vm.cfg -control 127.0.0.1:$PORT,token=$TOK -timeout 180 -settle 2500 \
        -failon 'Kernel panic|end trace' -expect hp-done-42 -keys "$KEYS" </dev/null >$W/run.log 2>&1 &
    VM=$!
    if ! until_log 'hp-ready-42' 90; then
        kill $VM 2>/dev/null || true; wait $VM 2>/dev/null || true
        echo "  boot $try failed$(log | grep -aq 'end trace' && echo ' (guest kernel crash)')"; continue
    fi
    sleep 1
    R1=$(ctl "disk attach ../hot.img"); R2=$(ctl "disk detach 0")
    A=$(ctl "disk attach hot.img")
    CFG_ON=$(cat $W/vm/vm.cfg)
    LIST=$(ctl disk)
    until_log 'hp-written-42' 60 || true
    N=$(echo "$A" | sed -n 's/.*on AHCI port \([0-9]\).*/\1/p')
    D=$(ctl "disk detach ${N:-9}")
    if wait $VM; then ok=1; fi
    break
done
if [ $ok = 1 ]; then
    L=$(log)
    case "$R1" in ERR*) ;; *) echo "FAIL: a path was not refused: $R1"; FAILS=$((FAILS + 1));; esac
    case "$R2" in ERR*) ;; *) echo "FAIL: detaching the boot disk was not refused: $R2"; FAILS=$((FAILS + 1));; esac
    case "$A" in "OK disk: hot.img on AHCI port 1 (24 MB); kept in vm.cfg") ;; *) echo "FAIL: attach: $A"; FAILS=$((FAILS + 1));; esac
    case "$D" in "OK disk: hot.img off AHCI port 1; removed from vm.cfg") ;; *) echo "FAIL: detach: $D"; FAILS=$((FAILS + 1));; esac
    echo "$CFG_ON" | grep -qx 'disk = hot.img,bus=ahci' || { echo "FAIL: vm.cfg while attached: $CFG_ON"; FAILS=$((FAILS + 1)); }
    cmp -s $W/vm/vm.cfg $W/cfg.before || { echo "FAIL: vm.cfg after detach:"; cat $W/vm/vm.cfg; FAILS=$((FAILS + 1)); }
    echo "$LIST" | grep -q '1 hot.img' || { echo "FAIL: disk list: $LIST"; FAILS=$((FAILS + 1)); }
    echo "$L" | grep -aq 'hp-seen 49152 vslop-hot-marker' || { echo "FAIL: the guest did not see the disk: $(echo "$L" | grep -a 'hp-seen')"; FAILS=$((FAILS + 1)); }
    echo "$L" | grep -aq 'hp-written-42' || { echo "FAIL: the guest's write"; FAILS=$((FAILS + 1)); }
    echo "$L" | grep -aq 'hp-gone=yes' || { echo "FAIL: /dev/sdb stayed after detach: $(echo "$L" | grep -a 'hp-gone')"; FAILS=$((FAILS + 1)); }
    dd if=$W/vm/hot.img bs=512 skip=1 count=1 2>/dev/null | grep -aq vslop-hot-written ||
        { echo "FAIL: the guest's sector is not in hot.img"; FAILS=$((FAILS + 1)); }
else
    echo "FAIL: guest run"; FAILS=$((FAILS + 1))
fi
if [ $FAILS != 0 ]; then log | tail -n 40; cp $W/run.log build/hotplug-linux.log 2>/dev/null || true; exit 1; fi
echo "PASS: disk hot-plug on KVM: attached while running (the guest's ahci made sdb, 24 MB, the host's marker read), a write from the guest in hot.img after detach, sdb gone; vm.cfg gained and lost the disk line; a path and the boot disk refused"
