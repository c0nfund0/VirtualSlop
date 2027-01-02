#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/disk_vhd.* src/disk/vhd_write.* src/bios/bios_disk.c
# VHD images on the native engine (src/disk/disk_vhd.c), no hypervisor
# (tests/test_vhd.c, with ASan and UBSan):
#  1. malformed headers refused with their reason, 20000 randomly damaged
#     images never crash, a new block's writes in the crash-safe order;
#  2. against qemu-img (skipped without it): fixed and dynamic VHDs that
#     qemu-img wrote read as the raw image; random writes into them, and
#     into an empty one, read back by qemu-img as the model; a VHD that
#     vhd_write_dynamic() (-engine hcs's conversion) wrote reads and takes
#     writes the same way; qemu-img's VHDX refused by the VHD reader;
#  3. crash safety: the file stops taking writes at each step of the first
#     block allocations (a new block's write torn); the image opened again
#     must check, every sector old or new, and qemu-img must read it;
#  4. build/vslop (when built) refuses a damaged VHD at start (a VHDX it runs: test_vhdx.sh).
# Test images are small and sparse; they go to $TMPDIR (tmpfs if set).
set -e
cd "$(dirname "$0")/.."
B=build/vhd-test
# one fixed folder in build/ (a killed test's is used again), its full path: the trap runs from any folder
W=$(pwd)/build/vhd-work; [ -z "$TMPDIR" ] || W=$(cd "$TMPDIR" && pwd)/vhd-test.$$
rm -rf $B "$W"; mkdir -p $B "$W"
trap 'RC=$?; [ $RC != 0 ] || rm -rf "$W"' EXIT
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN -Isrc -Itests -o $B/test_vhd tests/test_vhd.c src/disk/disk_vhd.c src/disk/vhd_write.c
# a new module: no warnings under -Wconversion -Wshadow either (docs/CODING.md 6)
cc -std=gnu11 -O2 -Wall -Wextra -Wconversion -Wshadow -Werror -Isrc -c src/disk/disk_vhd.c -o $B/v.o
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
T="$RUN $B/test_vhd"
export ASAN_OPTIONS=detect_leaks=1

$T hostile >$W/hostile.log 2>&1 || { cat $W/hostile.log; echo "FAIL: VHD hostile headers"; exit 1; }
MSG="malformed headers refused, $(grep -o '[0-9]* of 20000' $W/hostile.log) damaged images opened without harm, a new block's writes in order"

if ! command -v qemu-img >/dev/null; then echo "PASS: VHD: $MSG (no qemu-img: the rest skipped)"; exit 0; fi

# 24 MB + 3 sectors of data with holes: the guest must see exactly that size
python3 - "$W/data.raw" <<'EOF'
import os, random, sys
random.seed(11)
with open(sys.argv[1], "wb") as f:
    f.truncate((24 << 20) + 1536)
    for i in range(8):
        f.seek(random.randrange(0, 23) << 20 | random.randrange(0, 2048) * 512)
        f.write(os.urandom(1 << 20))
    f.seek((24 << 20) + 1024); f.write(b"last sector".ljust(512, b"."))
EOF
for sub in fixed dynamic; do
    qemu-img convert -q -f raw -O vpc -o subformat=$sub,force_size=on $W/data.raw $W/q-$sub.vhd
done
$T make $W/data.raw $W/ours.vhd
qemu-img compare -q -f raw -F vpc $W/data.raw $W/ours.vhd || { echo "FAIL: vhd_write_dynamic's VHD differs under qemu-img"; exit 1; }
for v in q-fixed q-dynamic ours; do
    $T read $W/$v.vhd $W/data.raw || { echo "FAIL: reading $v.vhd"; exit 1; }
    cp $W/data.raw $W/model.raw
    $T write $W/$v.vhd $W/model.raw 300 7 || { echo "FAIL: writing $v.vhd"; exit 1; }
    qemu-img compare -q -f vpc -F raw $W/$v.vhd $W/model.raw || { echo "FAIL: qemu-img reads $v.vhd otherwise after the writes"; exit 1; }
done
qemu-img create -q -f vpc -o subformat=dynamic,force_size=on $W/empty.vhd 24M
truncate -s 24M $W/zero.raw
$T write $W/empty.vhd $W/zero.raw 300 3 || { echo "FAIL: writing an empty VHD"; exit 1; }
qemu-img compare -q -f vpc -F raw $W/empty.vhd $W/zero.raw || { echo "FAIL: qemu-img reads the written empty VHD otherwise"; exit 1; }
MSG="$MSG; qemu-img's fixed and dynamic VHDs and vhd_write_dynamic()'s read as the raw image and take 300 random writes each, which qemu-img reads back"

# crash at each step of the first allocations: 3 writes per new block
qemu-img create -q -f vpc -o subformat=dynamic,force_size=on $W/c0.vhd 16M
n=0
for k in 1 2 3 4 5 6 7 8 9 10 11 12 15 30; do
    cp $W/c0.vhd $W/c.vhd; rm -f $W/m.raw; truncate -s 16M $W/m.raw
    $T crash $W/c.vhd $W/m.raw $k $k >$W/crash.log 2>&1 || { cat $W/crash.log; echo "FAIL: crash at file write $k"; exit 1; }
    qemu-img convert -q -f vpc -O raw $W/c.vhd $W/back.raw || { echo "FAIL: qemu-img cannot read the VHD after a crash at write $k"; exit 1; }
    n=$((n + 1))
done
MSG="$MSG; stopped at $n points of block allocation (torn block writes), each image opens, every sector old or new"

qemu-img create -q -f vhdx $W/x.vhdx 16M
$T refuse $W/x.vhdx VHDX >/dev/null || { echo "FAIL: VHDX not refused"; exit 1; }
if [ -x build/vslop ]; then
    # (vslop itself runs a VHDX through disk_vhdx_host.c: tests/test_vhdx.sh)
    cp $W/ours.vhd $W/bad.vhd
    printf 'X' | dd of=$W/bad.vhd bs=1 seek=$(( $(stat -c %s $W/bad.vhd) - 512 + 50 )) conv=notrunc 2>/dev/null
    build/vslop -hda $W/bad.vhd -timeout 5 >$W/v.log 2>&1 </dev/null && { echo "FAIL: vslop started on a damaged VHD"; exit 1; }
    grep -q 'checksum' $W/v.log || { cat $W/v.log; echo "FAIL: vslop's damaged-VHD refusal"; exit 1; }
    MSG="$MSG; vslop refuses a damaged VHD at start"
fi
echo "PASS: VHD: $MSG"
