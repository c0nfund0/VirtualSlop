#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/ctl/ctl_disk.* src/disk/disk_grow.* src/dev/dev_nvme.* src/dev/dev_virtio_blk.* src/ctl/control.*
# Disks made larger while a real Linux guest uses them (KVM, Alpine's
# kernel, 2 CPUs): the boot disk on NVMe and an extra one on virtio-blk,
# each with a mounted ext4 on which a loop writes, fsyncs and compares files:
#   - `disk grow` four times on each, during that I/O, 64 -> 128 MB: the
#     guest's kernel says "detected capacity change" each time and
#     /sys/block/*/size is the new size, no restart, no rescan
#   - the loop finds no wrong byte and the kernel logs no I/O error; the
#     files are the same after unmounting and mounting again
#   - 4 MB written behind the old end reach the image files on the host
#   - a machine snapshot from before a grow refuses to load after it; one
#     taken after it loads, and the guest runs on
#   - refusals: smaller, an unknown disk
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3 and
# build/test-alpine.iso (tests/test_iso_boot.sh downloads it). Skips
# without. Module loading crashes guests now and then on the nested-KVM
# development machine (docs/QUESTIONS.md 11): each boot is tried 3 times.
# Run once for each image format in DISK_GROW_FMT (raw vdi vhd vhdx, the
# last three dynamic; vhd and vhdx need qemu-img), all four by default.
# DISK_GROW_DIR: where its files go (about 350 MB; build/ by default).
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: disk grow on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: disk grow on KVM (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3; do command -v $c >/dev/null || { echo "SKIP: disk grow on KVM (needs $c)"; exit 0; }; done
[ -s "$ISO" ] || { echo "SKIP: disk grow on KVM (no $ISO)"; exit 0; }
case "${DISK_GROW_FMT=raw vdi vhd vhdx}" in
*" "*) for X in $DISK_GROW_FMT; do DISK_GROW_FMT=$X "$0" || exit 1; done; exit 0 ;;
esac
X=$DISK_GROW_FMT
case $X in vhd|vhdx) command -v qemu-img >/dev/null || { echo "SKIP: disk grow on KVM, $X (needs qemu-img)"; exit 0; } ;; esac
make -s build/vslop
W=${DISK_GROW_DIR:-build}/disk-grow-linux
rm -rf "$W"; mkdir -p "$W/snap"
VM=""
trap 'RC=$?; [ -z "$VM" ] || kill $VM 2>/dev/null || true; [ $RC != 0 ] || rm -rf "$W"' EXIT
bsdtar -xf $ISO -C "$W" boot/vmlinuz-virt boot/modloop-virt
MODS="crc64 crc64_rocksoft_generic crc64-rocksoft t10-pi nvme-core nvme virtio_blk crc16 crc32c_generic mbcache jbd2 ext4"
KO=""
for m in $MODS; do
    unsquashfs -q -d "$W/m$m" "$W/boot/modloop-virt" "modules/*/kernel/*/$m.ko" "modules/*/kernel/*/*/$m.ko" "modules/*/kernel/*/*/*/$m.ko" >/dev/null 2>&1 || true
    f=$(find "$W/m$m" -name "$m.ko" | head -1)
    [ -n "$f" ] || { echo "FAIL: $m.ko not in the ISO's modules"; exit 1; }
    KO="$KO $f"
done
rm -f "$W/boot/modloop-virt"
python3 tests/make_net_initrd.py "$W/initrd.gz" "$BB" $KO >/dev/null

. tests/free_port.sh; PORT=$(free_port); TOK=diskgrow$$
ctl() { python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK "$@" 2>&1 || true; }
log() { tr -d '\r' <"$W/run.log"; }
until_log() {   # PATTERN SECONDS: 0 = seen
    for i in $(seq 1 $2); do log | grep -aq "$1" && return 0; kill -0 $VM 2>/dev/null || return 1; sleep 1; done
    return 1
}
new_image() {   # FILE: 64 MB, empty
    case $X in
    raw) truncate -s 64M "$1" ;;
    vdi) build/vslop -create "$1" 64 >/dev/null ;;
    vhd) qemu-img create -q -f vpc -o subformat=dynamic,force_size=on "$1" 64M ;;
    vhdx) qemu-img create -q -f vhdx -o subformat=dynamic "$1" 64M ;;
    esac
}
as_raw() {   # FILE: its contents as FILE.flat
    case $X in raw) ln -f "$1" "$1.flat" ;; vhd) qemu-img convert -f vpc -O raw "$1" "$1.flat" ;; *) qemu-img convert -f $X -O raw "$1" "$1.flat" ;; esac
}
FAILS=0
bad() { echo "FAIL: $*"; FAILS=$((FAILS + 1)); }
want() {   # REPLY PREFIX WHAT
    case "$1" in "$2"*) ;; *) bad "$3: $1";; esac
}
# (each typed line stays under busybox's 1024-character line editor)
KEYS="for m in $MODS; do insmod /lib/\$m.ko; done; sleep 2; N=nvme0n1; V=vda; S=/sys/block; sz() { cat \$S/\$1/size; }; echo gr-before \$(sz \$N) \$(sz \$V)\r\
mkdir -p /n /v; for d in \$N \$V; do mke2fs -q /dev/\$d; done; mount -t ext4 /dev/\$N /n; mount -t ext4 /dev/\$V /v; dd if=/dev/urandom of=/tmp/src bs=1M count=4 2>/dev/null\r\
io() { n=0; while [ ! -e /tmp/stop ]; do f=\$1/f\$((n%4)); dd if=/tmp/src of=\$f bs=64k conv=fsync 2>/dev/null || echo gr-wrong; echo 5 >/proc/sys/vm/drop_caches; cmp /tmp/src \$f || echo gr-wrong; n=\$((n+1)); done; echo gr-loops \$1 \$n; }\r\
(io /n >/tmp/ln 2>&1 &); (io /v >/tmp/lv 2>&1 &); sleep 2; echo gr-ready-\$((6*7)); i=0; while [ \$(sz \$N) != 262144 -o \$(sz \$V) != 262144 ] && [ \$i -lt 60 ]; do sleep 1; i=\$((i+1)); done; sleep 1; touch /tmp/stop; i=0; while [ \$(cat /tmp/ln /tmp/lv | grep -c gr-loops) != 2 ] && [ \$i -lt 60 ]; do sleep 1; i=\$((i+1)); done; echo; cat /tmp/ln /tmp/lv\r\
echo gr-after \$(sz \$N) \$(sz \$V) changes \$(dmesg | grep -c 'nvme0n1: detected capacity change') \$(dmesg | grep -c 'vda.*capacity change')\r\
sync; for d in /n /v; do umount \$d; done; echo 3 >/proc/sys/vm/drop_caches; mount -t ext4 /dev/\$N /n; mount -t ext4 /dev/\$V /v; md5sum /tmp/src /n/f0 /n/f1 /v/f0 /v/f1 | cut -c1-32 | sort | uniq -c | while read k h; do echo; echo gr-same \$k \$h; done\r\
for d in \$N \$V; do dd if=/tmp/src of=/dev/\$d bs=1M seek=124 conv=fsync 2>/dev/null && echo gr-new-\$d; done; echo gr-ioerr=\$(dmesg | grep -ci 'I/O error\\|blk_update_request\\|critical\\|EXT4-fs error\\|nvme.*timeout\\|nvme.*reset'); echo gr-snap-\$((6*7)); i=0; while [ \$(sz \$N) != 264192 ] && [ \$i -lt 60 ]; do sleep 1; i=\$((i+1)); done; echo gr-last \$(sz \$N); echo gr-done-\$((6*7)); poweroff -f\r"
ok=0
for try in 1 2 3; do
    rm -f "$W"/*.$X "$W"/snap/*; new_image "$W/n.$X"; new_image "$W/v.$X"
    build/vslop -m 192 -smp 2 -kernel "$W/boot/vmlinuz-virt" -initrd "$W/initrd.gz" -hd-bus nvme -hda "$W/n.$X" \
        -drive "$W/v.$X,bus=virtio" -disk-reserve 0 -snapdir "$W/snap" -control 127.0.0.1:$PORT,token=$TOK -timeout 240 -settle 2500 \
        -failon 'Kernel panic|end trace' -expect gr-done-42 -keys "$KEYS" </dev/null >"$W/run.log" 2>&1 &
    VM=$!
    if ! until_log 'gr-ready-42' 120; then
        kill $VM 2>/dev/null || true; wait $VM 2>/dev/null || true; VM=""
        echo "  boot $try failed$(log | grep -aq 'end trace' && echo ' (guest kernel crash)')"; continue
    fi
    want "$(ctl disk grow hd 32)" "ERR disk grow: n.$X is 64 MB" "smaller"
    want "$(ctl disk grow virtio2 80)" "ERR disk grow: no such disk" "an unknown disk"
    LIST=$(ctl disk list)
    for s in 80 96 112 128; do
        want "$(ctl disk grow hd $s)" "OK disk: hd n.$X is $s MB (was $((s - 16)) MB); the guest is told: " "NVMe to $s MB"
        want "$(ctl disk grow virtio1 $s)" "OK disk: virtio1 v.$X is $s MB (was $((s - 16)) MB); the guest is told: " "virtio-blk to $s MB"
        sleep 2
    done
    if until_log 'gr-snap-42' 90; then
        ctl pause >/dev/null
        want "$(ctl snapshot save old.snap)" "OK" "a snapshot after the grows"
        want "$(ctl disk grow hd 129)" "OK disk: hd n.$X is 129 MB (was 128 MB)" "a grow while paused"
        want "$(ctl snapshot load old.snap)" "ERR" "a snapshot from before a grow"
        rm -f "$W/snap/old.snap"
        # the event is in the guest's memory or due (snapshot layout 2): it must come through a save and a load
        want "$(ctl snapshot save new.snap)" "OK" "a snapshot right after a grow"
        want "$(ctl snapshot load new.snap)" "OK" "and loaded"
        ctl resume >/dev/null
    fi
    if wait $VM; then ok=1; fi
    VM=""
    break
done
if [ $ok = 1 ]; then   # no ^ below: a kernel line or a typed one may be cut off right before an answer
    L=$(log)
    has() { echo "$L" | grep -aq "$1" || bad "$2: $(echo "$L" | grep -a "$3" | head -3)"; }
    echo "$LIST" | grep -qx "hd nvme 64 grow n.$X" && echo "$LIST" | grep -qx "virtio1 virtio 64 grow v.$X" || bad "disk list: $LIST"
    has 'gr-before 131072 131072$' "the sizes before" '^gr-before'
    has 'gr-after 262144 262144 changes 4 4$' "the sizes after, four changes each" '^gr-after'
    has 'gr-loops /n [1-9]' "the NVMe loop ran" '^gr-loops'
    has 'gr-loops /v [1-9]' "the virtio loop ran" '^gr-loops'
    echo "$L" | grep -aq '^gr-wrong\|differ' && bad "the loops found wrong data"
    has 'gr-same 5 [0-9a-f]\{32\}$' "the files after a remount" '^gr-same'
    has 'gr-ioerr=0$' "I/O errors in the guest" '^gr-ioerr'
    has 'gr-new-nvme0n1$' "the write behind the old end, NVMe" '^gr-new'
    has 'gr-new-vda$' "the write behind the old end, virtio" '^gr-new'
    has 'gr-last 264192$' "the grow while paused, after the snapshot was loaded" '^gr-last'
    H=$(echo "$L" | sed -n 's/.*gr-same 5 \([0-9a-f]*\).*/\1/p')
    for f in n v; do
        as_raw "$W/$f.$X"
        [ "$(dd if="$W/$f.$X.flat" bs=1M skip=124 count=4 2>/dev/null | md5sum | cut -c1-32)" = "$H" ] || bad "$f.$X on the host has not the guest's data behind the old end"
    done
else
    bad "guest run"
fi
if [ $FAILS != 0 ]; then log | tail -n 60; cp "$W/run.log" build/disk-grow-linux.log 2>/dev/null || true; exit 1; fi
echo "PASS: disk grow on KVM, $X: NVMe and virtio-blk 64 -> 128 MB in four steps under I/O, seen each time without a restart ($(echo "$L" | sed -n 's/^gr-loops //p' | tr '\n' ' ')write+compare loops), files equal after a remount, new space written through, no I/O errors; a snapshot of the old size refused, one right after a grow loaded and the size seen"
