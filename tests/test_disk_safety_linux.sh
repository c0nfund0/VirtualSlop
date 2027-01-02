#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/* src/dev/dev_ahci.* src/dev/dev_ata.*
# Disk safety with a real Linux guest on KVM (Alpine's kernel, its own sd_mod;
# libata, ahci and ata_piix are built in):
#  1. TRIM: the guest's blkdiscard on an AHCI and an IDE disk (raw image
#     full of data): the guest saw discard support, the range reads back as
#     zeros, the data beside it is intact, and the image file takes ~32 MB
#     less on the host drive (punched holes).
#  2. TRIM on a VDI (qemu-img's, 1 MB blocks), then `vslop -compact`: the
#     trimmed blocks are freed, compaction shrinks the file by them, and
#     qemu-img reads the same disk before and after and checks the image.
#  3. Host drive "full": vslop runs under a file-size limit (RLIMIT_FSIZE,
#     writes past 32 MB of the image fail with EFBIG) and the guest writes
#     16 MB at 40 MB. The machine pauses (`stat` on the control port says
#     "disk: PAUSED: host disk full"), stays paused while the limit holds,
#     resumes by itself within seconds once the limit is lifted (prlimit),
#     and the guest's write completes: no I/O error in the guest, the data
#     reads back with the same MD5 in the guest and in the host file.
#  4. Large commands (review D14): with 2 CPUs, the guest's request size
#     raised to the most AHCI takes (32 MB), 48 MB written and read back:
#     commands past 4 MB go to dev_ahci.c's worker thread (VSLOP_DEBUG=ahci
#     says "to the worker"), and the data is the same in guest and file.
# Needs /dev/kvm, a static busybox, bsdtar, unsquashfs, python3, prlimit,
# qemu-img (part 2), and build/test-alpine.iso (tests/test_iso_boot.sh
# downloads it). Skips (exit 0) without them. Module loading crashes guests
# now and then on the nested-KVM development machine (docs/QUESTIONS.md 11),
# so each boot is tried up to 3 times.
set -e
cd "$(dirname "$0")/.."
ISO=build/test-alpine.iso
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: disk safety on KVM (no usable /dev/kvm)"; exit 0; }
BB=$(command -v busybox || true)
[ -n "$BB" ] && file -L "$BB" | grep -q 'statically linked' || { echo "SKIP: disk safety on KVM (needs a static busybox)"; exit 0; }
for c in bsdtar unsquashfs python3 prlimit; do
    command -v $c >/dev/null || { echo "SKIP: disk safety on KVM (needs $c)"; exit 0; }
done
[ -s "$ISO" ] || { echo "SKIP: disk safety on KVM (no $ISO)"; exit 0; }
make -s build/vslop
W=build/dstest
rm -rf $W; mkdir -p $W
trap 'RC=$?; [ $RC != 0 ] || rm -rf $W' EXIT
bsdtar -xf $ISO -C $W boot/vmlinuz-virt boot/modloop-virt
MODS="crc64 crc64_rocksoft_generic crc64-rocksoft t10-pi sd_mod"
KO=""
for m in $MODS; do
    unsquashfs -q -d $W/m$m $W/boot/modloop-virt "modules/*/kernel/*/$m.ko" "modules/*/kernel/*/*/$m.ko" >/dev/null 2>&1 || true
    f=$(find $W/m$m -name "$m.ko" | head -1)
    [ -n "$f" ] || { echo "FAIL: $m.ko not in the ISO's modules"; exit 1; }
    KO="$KO $f"
done
rm -f $W/boot/modloop-virt
python3 tests/make_net_initrd.py $W/initrd.gz "$BB" $KO >/dev/null
LOAD="for m in $(echo $MODS | sed 's/ /.ko /g').ko; do insmod /lib/\$m; done; sleep 2"
KERNEL="-kernel $W/boot/vmlinuz-virt -initrd $W/initrd.gz"
alloc() { echo $(( $(stat -c %b "$1") * $(stat -c %B "$1") )); }
md5() { md5sum | cut -d' ' -f1; }
ZERO32=$(head -c 33554432 /dev/zero | md5)
boot() {   # boot LOG EXPECT ARGS... (3 tries)
    log=$1; exp=$2; shift 2
    for try in 1 2 3; do
        if build/vslop -m 256 $KERNEL "$@" -timeout 90 -settle 2500 -failon 'Kernel panic|end trace' \
               -expect "$exp" </dev/null >$log 2>&1; then return 0; fi
        echo "  boot $try failed$(grep -aq 'end trace' $log && echo ' (guest kernel crash)')"
    done
    tail -n 30 $log; return 1
}
TRIMKEYS="$LOAD; echo dmax=\$(cat /sys/block/sda/queue/discard_max_bytes); blkdiscard -o 8388608 -l 33554432 /dev/sda && echo trim-ok; dd if=/dev/sda bs=1M skip=8 count=32 2>/dev/null | md5sum; dd if=/dev/sda bs=1M skip=48 count=4 2>/dev/null | md5sum; echo trim-done-\$((6*7)); poweroff -f\r"
FAILS=0
PASSES=""

# ------------------------------------------------- 1. TRIM, raw, AHCI and IDE
for ctl in ahci ide; do
    head -c 67108864 /dev/urandom > $W/t.raw
    REST=$(dd if=$W/t.raw bs=1M skip=48 count=4 2>/dev/null | md5)
    A0=$(alloc $W/t.raw)
    if boot $W/trim-$ctl.log trim-done-42 -$ctl -hda $W/t.raw -keys "$TRIMKEYS" &&
       grep -aq 'trim-ok' $W/trim-$ctl.log && ! grep -aq 'dmax=0' $W/trim-$ctl.log &&
       grep -aq "$ZERO32  -" $W/trim-$ctl.log && grep -aq "$REST  -" $W/trim-$ctl.log; then
        A1=$(alloc $W/t.raw)
        HZ=$(dd if=$W/t.raw bs=1M skip=8 count=32 2>/dev/null | md5)
        HR=$(dd if=$W/t.raw bs=1M skip=48 count=4 2>/dev/null | md5)
        if [ $((A0 - A1)) -ge $((30 << 20)) ] && [ "$HZ" = "$ZERO32" ] && [ "$HR" = "$REST" ]; then
            PASSES="$PASSES TRIM $ctl (file $((A0 >> 20)) -> $((A1 >> 20)) MB on the drive, $(grep -ao 'dmax=[0-9][0-9]*' $W/trim-$ctl.log | tail -n 1));"
        else
            echo "FAIL: TRIM $ctl: on the host drive $A0 -> $A1 bytes, zeros $HZ, rest $HR"; FAILS=$((FAILS + 1))
        fi
    else
        echo "FAIL: TRIM $ctl in the guest (log $W/trim-$ctl.log)"; grep -a 'dmax\|trim\|  -' $W/trim-$ctl.log | tail -5
        cp $W/trim-$ctl.log build/ 2>/dev/null || true; FAILS=$((FAILS + 1))
    fi
    rm -f $W/t.raw
done

# ------------------------------------------------------ 2. TRIM on a VDI, -compact
if command -v qemu-img >/dev/null; then
    head -c 67108864 /dev/urandom > $W/v.raw
    qemu-img convert -f raw -O vdi $W/v.raw $W/v.vdi
    dd if=/dev/zero of=$W/v.raw bs=1M seek=8 count=32 conv=notrunc 2>/dev/null   # what it should read afterwards
    A0=$(alloc $W/v.vdi); S0=$(stat -c %s $W/v.vdi)
    if boot $W/trim-vdi.log trim-done-42 -ahci -hda $W/v.vdi -keys "$TRIMKEYS" && grep -aq 'trim-ok' $W/trim-vdi.log &&
       grep -aq "$ZERO32  -" $W/trim-vdi.log; then
        A1=$(alloc $W/v.vdi)
        qemu-img convert -f vdi -O raw $W/v.vdi $W/back.raw
        CHK=$(qemu-img check -f vdi $W/v.vdi 2>&1 | tr '\n' ' ' | cut -c1-120 || true)
        if ! cmp -s $W/back.raw $W/v.raw; then echo "FAIL: VDI after TRIM: qemu-img reads something else"; FAILS=$((FAILS + 1))
        elif [ $((A0 - A1)) -lt $((30 << 20)) ]; then echo "FAIL: VDI TRIM: on the drive $A0 -> $A1"; FAILS=$((FAILS + 1))
        else
            build/vslop -compact $W/v.vdi > $W/compact.log 2>&1
            S2=$(stat -c %s $W/v.vdi)
            qemu-img convert -f vdi -O raw $W/v.vdi $W/back.raw
            if cmp -s $W/back.raw $W/v.raw && qemu-img check -q -f vdi $W/v.vdi && [ $((S0 - S2)) -ge $((32 << 20)) ]; then
                PASSES="$PASSES TRIM VDI ($((A0 >> 20)) -> $((A1 >> 20)) MB on the drive; -compact: file $((S0 >> 20)) -> $((S2 >> 20)) MB, qemu-img check clean);"
                echo "  (qemu-img check between TRIM and -compact: $CHK)"
            else
                echo "FAIL: -compact of the trimmed VDI"; cat $W/compact.log; FAILS=$((FAILS + 1))
            fi
        fi
    else
        echo "FAIL: TRIM on a VDI (log $W/trim-vdi.log)"; cp $W/trim-vdi.log build/ 2>/dev/null || true; FAILS=$((FAILS + 1))
    fi
    rm -f $W/v.raw $W/v.vdi $W/back.raw
else
    echo "  (no qemu-img: VDI part skipped)"
fi

# --------------------------------------------------------- 3. host drive full
. tests/free_port.sh; PORT=$(free_port); TOK=disksafety$$
FULLKEYS="$LOAD; dd if=/dev/urandom of=/tmp/r bs=1M count=16 2>/dev/null; md5sum /tmp/r; dd if=/tmp/r of=/dev/sda bs=1M seek=40 conv=fsync && echo dd-ok; echo 3 > /proc/sys/vm/drop_caches; dd if=/dev/sda bs=1M skip=40 count=16 2>/dev/null | md5sum; echo ioerr=\$(dmesg | grep -ci 'I/O error\\|blk_update_request\\|critical'); echo full-done-\$((6*7)); poweroff -f\r"
ok=0
for try in 1 2 3; do
    rm -f $W/f.raw; truncate -s 64M $W/f.raw
    prlimit --fsize=33554432:unlimited build/vslop -m 256 $KERNEL -ahci -hda $W/f.raw -disk-reserve 0 \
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
    still=0; echo "$S" | grep -q 'disk: PAUSED' && echo "$S" | grep -q '^paused 1' && still=1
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
        PASSES="$PASSES full drive: paused (stat said so), held while full, resumed by itself $((T1 - T0)) s after the limit went, no guest I/O error, MD5 matches in guest and file;"
    else
        echo "FAIL: full drive: still-paused $still, guest md5 $GM, host $HM"; grep -a 'PAUSED\|resumed\|dd-ok\|ioerr\|  -\|/tmp/r' $W/full.log | head
        cp $W/full.log build/ 2>/dev/null || true; FAILS=$((FAILS + 1))
    fi
else
    echo "FAIL: full drive (log build/full.log)"; tail -n 20 $W/full.log; cp $W/full.log build/ 2>/dev/null || true; FAILS=$((FAILS + 1))
fi

# --------------------------------------------- 4. large commands: AHCI's worker
BIGKEYS="$LOAD; q=/sys/block/sda/queue; cat \$q/max_hw_sectors_kb > \$q/max_sectors_kb; echo 32768 > \$q/read_ahead_kb; echo msk=\$(cat \$q/max_sectors_kb); dd if=/dev/urandom of=/tmp/r bs=1M count=48 2>/dev/null; md5sum /tmp/r; dd if=/tmp/r of=/dev/sda bs=16M seek=1 conv=fsync 2>/dev/null && echo dd-ok; echo 3 > /proc/sys/vm/drop_caches; dd if=/dev/sda bs=16M skip=1 count=3 2>/dev/null | md5sum; echo ioerr=\$(dmesg | grep -ci 'I/O error\\|blk_update_request\\|critical'); echo big-done-\$((6*7)); poweroff -f\r"
rm -f $W/b.raw; truncate -s 96M $W/b.raw
if VSLOP_DEBUG=ahci boot $W/big.log big-done-42 -smp 2 -ahci -hda $W/b.raw -disk-reserve 0 -keys "$BIGKEYS"; then
    GM=$(grep -ao '^[0-9a-f]\{32\}  /tmp/r' $W/big.log | cut -d' ' -f1)
    HM=$(dd if=$W/b.raw bs=16M skip=1 count=3 2>/dev/null | md5)
    NW=$(grep -ac 'to the worker' $W/big.log || true)
    MB=$(grep -ao -- '-> [0-9]* bytes' $W/big.log | awk '{print $2}' | sort -n | tail -1)
    if [ -n "$GM" ] && grep -aq "$GM  -" $W/big.log && [ "$HM" = "$GM" ] && grep -aq 'dd-ok' $W/big.log && grep -aq 'ioerr=0' $W/big.log &&
       [ "${NW:-0}" -gt 0 ]; then
        PASSES="$PASSES large commands: $(grep -ao 'msk=[0-9]*' $W/big.log | tail -n 1) KB, $NW handed to the worker (largest $((${MB:-0} >> 20)) MB), 48 MB MD5 matches in guest and file;"
    else
        echo "FAIL: large commands: guest md5 $GM, host $HM, to the worker $NW"; grep -a 'msk\|dd-ok\|ioerr\|  -\|/tmp/r' $W/big.log | head
        cp $W/big.log build/ 2>/dev/null || true; FAILS=$((FAILS + 1))
    fi
else
    echo "FAIL: large commands (log build/big.log)"; cp $W/big.log build/ 2>/dev/null || true; FAILS=$((FAILS + 1))
fi
rm -f $W/b.raw

[ $FAILS = 0 ] || { echo "FAIL: disk safety on KVM ($FAILS)"; exit 1; }
echo "PASS: disk safety on KVM:$PASSES"
