#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# NVMe (-hd-bus nvme, src/dev/dev_nvme.c) with real guests on KVM:
#  1. Alpine's kernel + its nvme and ext4 modules on a raw image, two CPUs:
#     the namespace's size, serial, model, queues (one I/O queue per CPU,
#     MSI-X), discard/write-zeroes limits and write-back cache as Linux
#     sees them; mke2fs, mount, a 16 MB file whose MD5 survives
#     umount/mount, and a raw 8 MB written with fsync at a known
#     offset that the host reads back from the image file; fstrim
#     after deleting the file frees space in the image; a blkdiscard'ed
#     range reads zeros in the guest and in the file.
#  2. The same file system test on a VDI (qemu-img's), checked after
#     vslop -compact.
#  3. Host drive "full" (RLIMIT_FSIZE): the guest's 16 MB write pauses the
#     machine, it resumes by itself once the limit is lifted, no guest I/O
#     error, MD5 equal in the guest and in the file.
#  4. OVMF (NvmExpressDxe) boots from an NVMe disk: a copy of Alpine's ISO
#     as -hda to a login prompt.
#  5. Throughput (reported, not checked): 128 MB written with fsync and
#     read back cold, NVMe against virtio-blk (NVME_BENCH=0: skipped).
#  6. Shadow doorbells: the guest's 4 KB reads, then the control port's
#     `stat`: Doorbell Buffer Config taken, CQ head writes that exited
#     fewer than 1 in 20 completions; with KVM's any-length ioeventfds
#     the SQ tail writes too, the rings coming as doorbell events.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3, prlimit,
# build/test-alpine.iso (tests/test_iso_boot.sh downloads it); part 2
# qemu-img, part 4 /usr/share/ovmf/OVMF.fd. Skips (exit 0) without them.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: NVMe on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: NVMe on KVM (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3 prlimit; do
    command -v $c >/dev/null || { echo "SKIP: NVMe on KVM (needs $c)"; exit 0; }
done
[ -s "$ISO" ] || { echo "SKIP: NVMe on KVM (no $ISO)"; exit 0; }
make -s build/vslop
W=build/nvme-linux
rm -rf $W; mkdir -p $W
trap 'rm -rf $W' EXIT
bsdtar -xf $ISO -C $W boot/vmlinuz-virt boot/modloop-virt
# insmod order: nvme and what it needs, then ext4 and what it needs; VB: virtio_blk (part 5)
MODS="crc64 crc64_rocksoft_generic crc64-rocksoft t10-pi nvme-core nvme crc16 crc32c_generic mbcache jbd2 ext4"
VB="virtio_blk"
KO=""
for m in $MODS $VB; do
    unsquashfs -q -d $W/m$m $W/boot/modloop-virt "modules/*/kernel/*/$m.ko" "modules/*/kernel/*/*/$m.ko" "modules/*/kernel/*/*/*/$m.ko" >/dev/null 2>&1 || true
    f=$(find $W/m$m -name "$m.ko" | head -1)
    [ -n "$f" ] || { echo "FAIL: $m.ko not in the ISO's modules"; exit 1; }
    KO="$KO $f"
done
rm -f $W/boot/modloop-virt
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" $KO >/dev/null
LOAD="for m in $MODS; do insmod /lib/\$m.ko; done; sleep 2"
LOAD_VB="for m in $MODS $VB; do insmod /lib/\$m.ko; done; sleep 2"
KERNEL="-kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz"
alloc() { echo $(( $(stat -c %b "$1") * $(stat -c %B "$1") )); }
md5() { md5sum | cut -d' ' -f1; }
# (each typed line stays under busybox's 1024-character line editor)
boot() {   # boot LOG EXPECT ARGS... (3 tries: nested KVM here crashes module loads now and then)
    log=$1; exp=$2; shift 2
    for try in 1 2 3; do
        if build/vslop -m 256 -smp 2 $KERNEL "$@" -timeout 120 -settle 2500 -failon 'Kernel panic|end trace' \
               -expect "$exp" </dev/null >$log 2>&1; then return 0; fi
        echo "  boot $try failed$(grep -aq 'end trace' $log && echo ' (guest kernel crash)')"
    done
    tail -n 30 $log; return 1
}
FAILS=0
PASSES=""

# ------------------------------------------------- 1 + 2: file system, TRIM
D=/dev/nvme0n1
FSKEYS="$LOAD; Q=/sys/block/nvme0n1/queue; echo size=\$(cat /sys/block/nvme0n1/size) ro=\$(cat /sys/block/nvme0n1/ro) dmax=\$(cat \$Q/discard_max_bytes) wz=\$(cat \$Q/write_zeroes_max_bytes) wc=\$(cat \$Q/write_cache | tr ' ' _) mq=\$(ls /sys/block/nvme0n1/mq | wc -l) serial=\$(cat /sys/class/nvme/nvme0/serial | tr -d ' ') model=\$(cat /sys/class/nvme/nvme0/model | tr ' ' _); \
\
mke2fs -q -E nodiscard $D && mkdir -p /mnt && mount -t ext4 $D /mnt && dd if=/dev/urandom of=/mnt/f bs=1M count=16 2>/dev/null && md5sum /mnt/f && sync && umount /mnt && echo 3 > /proc/sys/vm/drop_caches && mount -t ext4 $D /mnt && md5sum /mnt/f && cp /mnt/f /dev/null && echo fs-ok\r\
rm /mnt/f; sync; fstrim -v /mnt && echo fstrim-ok; umount /mnt; sync; \
dd if=/dev/urandom of=/tmp/r bs=1M count=8 2>/dev/null; md5sum /tmp/r; dd if=/tmp/r of=$D bs=1M seek=200 conv=fsync 2>/dev/null \&\& echo direct-ok\r\
echo ioerr=\$(dmesg | grep -ci 'I/O error\\|blk_update_request\\|critical\\|EXT4-fs error\\|nvme.*timeout\\|nvme.*reset'); dmesg | grep -i nvme | head -5; echo fs-done-\$((6*7)); poweroff -f\r"
fs_check() {   # NAME IMAGE LOG
    n=$1 img=$2 log=$3
    G=$(grep -ao '^[0-9a-f]\{32\}  /mnt/f' $log | cut -d' ' -f1 | sort -u)
    R=$(grep -ao '^[0-9a-f]\{32\}  /tmp/r' $log | cut -d' ' -f1)
    H=""
    [ "$n" = raw ] && H=$(dd if=$img bs=1M skip=200 count=8 2>/dev/null | md5)
    [ "$(echo "$G" | wc -l)" = 1 ] && [ -n "$G" ] && grep -aq 'fs-ok' $log && grep -aq 'fstrim-ok' $log && grep -aq 'direct-ok' $log &&
        { [ "$n" != raw ] || [ "$H" = "$R" ]; } &&
        grep -aq 'ioerr=0' $log && grep -aq 'serial=VSLOP-NV-0001' $log && grep -aq 'model=VirtualSlop_NVMe_Disk' $log &&
        grep -aq 'wc=write_back' $log && grep -aq 'mq=2' $log
}
truncate -s 256M $W/r.raw
if boot $W/fs-raw.log fs-done-42 -hd-bus nvme -hda $W/r.raw -keys "$FSKEYS" && fs_check raw $W/r.raw $W/fs-raw.log; then
    PASSES="$PASSES raw image: fsync'ed raw data equal in the file, ext4 file MD5 across remount, fstrim, no I/O errors ($(grep -ao 'size=[0-9]* ro=[01] dmax=[0-9]* wz=[0-9]* wc=[a-z_]* mq=[0-9]*' $W/fs-raw.log | head -1));"
else
    echo "FAIL: file system on a raw image (log build/nvme-fs-raw.log)"; grep -a 'size=\|fs-ok\|fstrim\|ioerr\|/mnt/f\|/tmp/r\|direct\|nvme' $W/fs-raw.log | head -20
    cp $W/fs-raw.log build/nvme-fs-raw.log 2>/dev/null || true; FAILS=$((FAILS + 1))
fi
# TRIM through blkdiscard: a range of a disk full of data reads zeros and leaves the image file
head -c 67108864 /dev/urandom > $W/t.raw
REST=$(dd if=$W/t.raw bs=1M skip=48 count=4 2>/dev/null | md5)
ZERO32=$(head -c 33554432 /dev/zero | md5)
A0=$(alloc $W/t.raw)
TRIMKEYS="$LOAD; blkdiscard -o 8388608 -l 33554432 $D && echo trim-ok; dd if=$D bs=1M skip=8 count=32 2>/dev/null | md5sum; dd if=$D bs=1M skip=48 count=4 2>/dev/null | md5sum; echo trim-done-\$((6*7)); poweroff -f\r"
if boot $W/trim.log trim-done-42 -hd-bus nvme -hda $W/t.raw -keys "$TRIMKEYS" && grep -aq trim-ok $W/trim.log &&
   grep -aq "$ZERO32  -" $W/trim.log && grep -aq "$REST  -" $W/trim.log; then
    A1=$(alloc $W/t.raw)
    HZ=$(dd if=$W/t.raw bs=1M skip=8 count=32 2>/dev/null | md5)
    if [ $((A0 - A1)) -ge $((30 << 20)) ] && [ "$HZ" = "$ZERO32" ]; then
        PASSES="$PASSES blkdiscard: zeros, file $((A0 >> 20)) -> $((A1 >> 20)) MB on the drive;"
    else echo "FAIL: blkdiscard on the host: $A0 -> $A1, zeros $HZ"; FAILS=$((FAILS + 1)); fi
else
    echo "FAIL: blkdiscard in the guest (log $W/trim.log)"; grep -a 'trim\|  -' $W/trim.log | tail -5; FAILS=$((FAILS + 1))
fi
rm -f $W/t.raw
if command -v qemu-img >/dev/null; then
    qemu-img create -q -f vdi $W/v.vdi 256M
    if boot $W/fs-vdi.log fs-done-42 -hd-bus nvme -hda $W/v.vdi -keys "$FSKEYS" && fs_check vdi $W/v.vdi $W/fs-vdi.log &&
       build/vslop -compact $W/v.vdi >$W/compact.log 2>&1 && qemu-img check -q -f vdi $W/v.vdi; then
        # (qemu-img check before -compact counts the slots TRIM freed as a mismatch: as in test_disk_safety_linux.sh)
        PASSES="$PASSES VDI: the same, -compact, qemu-img check clean;"
    else
        echo "FAIL: file system on a VDI (log $W/fs-vdi.log)"; grep -a 'fs-ok\|fstrim\|ioerr\|/mnt/f' $W/fs-vdi.log | head
        FAILS=$((FAILS + 1))
    fi
    rm -f $W/v.vdi
else
    echo "  (no qemu-img: VDI part skipped)"
fi

# --------------------------------------------------------- 3. host drive full
. tests/free_port.sh; PORT=$(free_port); TOK=nvmefull$$
FULLKEYS="$LOAD; dd if=/dev/urandom of=/tmp/r bs=1M count=16 2>/dev/null; md5sum /tmp/r; dd if=/tmp/r of=$D bs=1M seek=40 conv=fsync && echo dd-ok; echo 3 > /proc/sys/vm/drop_caches; dd if=$D bs=1M skip=40 count=16 2>/dev/null | md5sum; echo ioerr=\$(dmesg | grep -ci 'I/O error\\|blk_update_request\\|critical'); echo full-done-\$((6*7)); poweroff -f\r"
ok=0; still=0
for try in 1 2 3; do
    rm -f $W/f.raw; truncate -s 64M $W/f.raw
    prlimit --fsize=33554432:unlimited build/vslop -m 256 $KERNEL -hd-bus nvme -hda $W/f.raw -disk-reserve 0 \
        -control 127.0.0.1:$PORT,token=$TOK -timeout 150 -settle 2500 -failon 'Kernel panic|end trace' \
        -keys "$FULLKEYS" -expect full-done-42 </dev/null >$W/full.log 2>&1 &
    VM=$!
    paused=""
    for i in $(seq 1 120); do
        sleep 1
        kill -0 $VM 2>/dev/null || break
        S=$(python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK stat 2>/dev/null || true)
        if echo "$S" | grep -q 'disk: PAUSED: host disk full'; then paused=$S; break; fi
    done
    if [ -z "$paused" ]; then
        kill $VM 2>/dev/null || true; wait $VM 2>/dev/null || true
        echo "  try $try: the machine did not pause$(grep -aq 'end trace' $W/full.log && echo ' (guest kernel crash)')"; continue
    fi
    sleep 7   # one retry (every 5 s) fails while the limit holds
    S=$(python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK stat 2>/dev/null || true)
    echo "$S" | grep -q 'disk: PAUSED' && echo "$S" | grep -q '^paused 1' && still=1
    prlimit --pid $VM --fsize=unlimited:unlimited
    T0=$(date +%s)
    if wait $VM; then ok=1; fi
    T1=$(date +%s)
    break
done
if [ $ok = 1 ]; then
    GM=$(grep -ao '^[0-9a-f]\{32\}  /tmp/r' $W/full.log | cut -d' ' -f1)
    HM=$(dd if=$W/f.raw bs=1M skip=40 count=16 2>/dev/null | md5)
    if [ $still = 1 ] && [ -n "$GM" ] && grep -aq "$GM  -" $W/full.log && [ "$HM" = "$GM" ] && grep -aq 'dd-ok' $W/full.log &&
       grep -aq 'ioerr=0' $W/full.log && grep -aq 'PAUSED: host disk full writing' $W/full.log && grep -aq 'resumed:' $W/full.log; then
        PASSES="$PASSES full drive: paused, held while full, resumed by itself $((T1 - T0)) s after the limit went, no guest I/O error, MD5 equal;"
    else
        echo "FAIL: full drive: still-paused $still, guest md5 $GM, host $HM"; grep -a 'PAUSED\|resumed\|dd-ok\|ioerr\|  -\|/tmp/r' $W/full.log | head
        cp $W/full.log build/ 2>/dev/null || true; FAILS=$((FAILS + 1))
    fi
else
    echo "FAIL: full drive (log build/nvme-full.log)"; tail -n 20 $W/full.log; cp $W/full.log build/nvme-full.log 2>/dev/null || true; FAILS=$((FAILS + 1))
fi
rm -f $W/f.raw

# ------------------------------------------------- 4. OVMF boots from NVMe
O1=/usr/share/ovmf/OVMF.fd
if [ -f $O1 ]; then
    cp $ISO $W/a.img
    if build/vslop -bios $O1 -m 512 -hd-bus nvme -hda $W/a.img -timeout 120 -settle 3000 -expect 'login:' \
           </dev/null >$W/ovmf.log 2>&1 && grep -aq 'Welcome to Alpine' $W/ovmf.log; then
        PASSES="$PASSES OVMF: Alpine from an NVMe disk to its login;"
    else
        echo "FAIL: OVMF boot from an NVMe disk (log build/nvme-ovmf.log)"; tail -c 800 $W/ovmf.log
        cp $W/ovmf.log build/nvme-ovmf.log 2>/dev/null || true; FAILS=$((FAILS + 1))
    fi
    rm -f $W/a.img
else
    echo "  (no $O1: OVMF part skipped)"
fi

# ------------------------------------- 6. shadow doorbells (control `stat`)
# Linux takes the Doorbell Buffer Config: with MSI-X its CQ head doorbell
# writes stop exiting (dev_nvme.h "Shadow doorbells"). The guest reads the
# disk in 4 KB pieces with the cache dropped; `stat` is asked while it waits.
. tests/free_port.sh
PORT=$(free_port); TOK=nv-$$-token
truncate -s 64M $W/s.raw
SKEYS="$LOAD; echo 3 > /proc/sys/vm/drop_caches; dd if=/dev/nvme0n1 of=/dev/null bs=4k count=8192 iflag=direct 2>/dev/null || dd if=/dev/nvme0n1 of=/dev/null bs=4k count=8192 2>/dev/null; echo SH-\$((6*7)); sleep 10; echo END-\$((1+1)); poweroff -f\r"
timeout 200 build/vslop -m 256 -smp 2 $KERNEL -hd-bus nvme -hda $W/s.raw -timeout 180 -settle 2500 \
    -control 127.0.0.1:$PORT,token=$TOK -failon 'Kernel panic|end trace' -keys "$SKEYS" -expect 'END-2' </dev/null >$W/shadow.log 2>&1 &
VM=$!
i=0
until grep -aq 'SH-42' $W/shadow.log || [ $i -ge 170 ] || ! kill -0 $VM 2>/dev/null; do sleep 1; i=$((i + 1)); done
python3 tools/vslop_ctl.py 127.0.0.1:$PORT $TOK stat >$W/shadow.stat 2>&1 || true
wait $VM || true
L=$(grep -a '^nvme:' $W/shadow.stat || true)
CQE=$(echo "$L" | sed -n 's/.* \([0-9]*\) completions.*/\1/p')
EXCQ=$(echo "$L" | sed -n 's/.*I\/O CQ head \([0-9]*\),.*/\1/p')
EXSQ=$(echo "$L" | sed -n 's/.*I\/O SQ tail \([0-9]*\),.*/\1/p')
EV=$(echo "$L" | sed -n 's/.*as doorbell events \([0-9]*\);.*/\1/p')
# with ioeventfds of any length the SQ tail rings come as events too
SQOK=1
if grep -aq '^doorbells: KVM ioeventfd (any write size)' $W/shadow.stat; then
    [ -n "$EXSQ" ] && [ -n "$EV" ] && [ "$EXSQ" -lt $((CQE / 20)) ] && [ "$EV" -ge $((CQE / 2)) ] || SQOK=0
fi
if echo "$L" | grep -q 'shadow doorbells on' && [ -n "$CQE" ] && [ -n "$EXCQ" ] && [ "$CQE" -ge 200 ] && [ "$EXCQ" -lt $((CQE / 20)) ] && [ $SQOK = 1 ]; then
    PASSES="$PASSES shadow doorbells: on, for $CQE completions $EXCQ CQ head and $EXSQ SQ tail exits, $EV doorbell events;"
else
    echo "FAIL: shadow doorbells: stat '$L' (log build/nvme-shadow.log)"; tail -n 15 $W/shadow.log
    cp $W/shadow.log build/nvme-shadow.log 2>/dev/null || true; FAILS=$((FAILS + 1))
fi
echo "  $L"
rm -f $W/s.raw

# --------------------------------------------- 5. throughput (not checked)
if [ "${NVME_BENCH:-1}" = 1 ]; then
    BKEYS="LOAD_PLACEHOLDER; T0=\$(cut -d' ' -f1 /proc/uptime); dd if=/dev/zero of=/dev/DEV bs=1M count=128 conv=fsync 2>/dev/null; T1=\$(cut -d' ' -f1 /proc/uptime); echo 3 > /proc/sys/vm/drop_caches; dd if=/dev/DEV of=/dev/null bs=1M count=128 2>/dev/null; T2=\$(cut -d' ' -f1 /proc/uptime); echo times \$T0 \$T1 \$T2; echo bench-done-\$((6*7)); poweroff -f\r"
    for bus in nvme virtio; do
        truncate -s 192M $W/b.raw
        if [ $bus = nvme ]; then k=$(echo "$BKEYS" | sed "s|LOAD_PLACEHOLDER|$LOAD|; s|DEV|nvme0n1|g")
        else k=$(echo "$BKEYS" | sed "s|LOAD_PLACEHOLDER|$LOAD_VB|; s|DEV|vda|g"); fi
        if boot $W/bench-$bus.log bench-done-42 -hd-bus $bus -hda $W/b.raw -keys "$k"; then
            set -- $(grep -ao 'times [0-9. ]*' $W/bench-$bus.log | tail -1)
            PASSES="$PASSES $bus 128 MB: write+fsync $(echo "$3 $2" | awk '{printf "%.2f", $1-$2}') s, cold read $(echo "$4 $3" | awk '{printf "%.2f", $1-$2}') s;"
        fi
        rm -f $W/b.raw
    done
fi

[ $FAILS = 0 ] || { echo "FAIL: NVMe on KVM ($FAILS)"; exit 1; }
echo "PASS: NVMe on KVM:$PASSES"
