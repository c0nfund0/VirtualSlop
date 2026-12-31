#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/disk_grow.* src/disk/disk_resize.* src/disk/disk_vhd.* src/disk/disk_vhdx.* src/disk/disk_chain.* src/disk/disk_snap.*
# Disks made larger: a running machine's (src/disk/disk_grow.h, on the image
# it has open) and vslop -resize's, on real files without a hypervisor
# (tests/test_disk_grow.c). For raw, VDI, VHD and VHDX, dynamic (both) and
# fixed (-resize), made by qemu-img and by vslop:
#  1. stopped after every write, change of length and flush, what was not
#     flushed yet there in any combination: the image opens at its old or
#     new size with its data, and -resize finishes; the result passes
#     qemu-img compare, info and (VDI, VHDX) check; a VHDX stopped with the
#     change in its log only is replayed by qemu-img;
#  2. each operation failing (once, or all from there on): nothing lost,
#     the disk in use goes on and grows when asked again;
#  3. the refusals: sizes, the disk's state, fixed-size images live,
#     lists that cannot be read, linked clones, limits (snapshots:
#     tests/test_disk_snap.sh).
# Sparse images of 24 MB of disk in $TMPDIR (tmpfs if set).
set -e
cd "$(dirname "$0")/.."
command -v qemu-img >/dev/null || { echo "SKIP: disk growth: no qemu-img"; exit 0; }
B=build/disk-grow-test
mkdir -p $B
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
. tests/srcs.sh
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-unused-function $SAN -Isrc -Itests -o $B/t tests/test_disk_grow.c \
    $MACHINE_SRCS $CTL_SRCS $HOST_FS_POSIX
export ASAN_OPTIONS=detect_leaks=0
T=$(pwd)/$B/t
W=$(mktemp -d "${TMPDIR:-build}/disk-grow.XXXXXX")
trap 'cd /; rm -rf "${W:?}"' EXIT
W=$(cd "$W" && pwd)
cd "$W"
M=1048576; G=1073741824
stops=0; failures=0
fail() { echo "FAIL: disk growth: $*"; exit 1; }
q() { "$@" >log 2>&1 || { grep -v 'was replayed$' log | tail -n 20; fail "$*"; }; }
n_of() { sed -n "s/.*[ :]\([0-9]*\) $1.*/\1/p" log | tail -n 1; }

# 24 MB, data at its start, in the middle and at its end; and 23 MB: it ends inside a block
head -c 3M /dev/urandom >r
truncate -s 24M s24.raw; truncate -s 23M s23.raw
for s in 24 23; do
    dd if=r of=s$s.raw bs=64k count=20 conv=notrunc status=none
    dd if=r of=s$s.raw bs=1M count=1 seek=9 conv=notrunc status=none
    dd if=r of=s$s.raw bs=64k count=17 seek=$((s * 16 - 17)) skip=20 conv=notrunc status=none
done
fmt() { case $1 in *.raw) echo raw;; *.vdi) echo vdi;; *.vhd) echo vpc;; *) echo vhdx;; esac; }
grown() {   # grown FILE SRC BYTES: what qemu-img says of the result
    q qemu-img compare -f $(fmt $1) -F raw $1 $2
    case $1 in *.vdi|*.vhdx) q qemu-img check -f $(fmt $1) $1;; esac
    qemu-img info -f $(fmt $1) $1 | grep -q "virtual size:.*($3 bytes)" || { qemu-img info -f $(fmt $1) $1; fail "$1: not $3 bytes"; }
}
run() {   # run IMAGE SRC BYTES [live|off]: 1 and 2 above
    for m in ${4:-live off}; do
        w=work.$1; cp --sparse=always $1 $w
        q env DG_LOG=logged.vhdx $T crash $m $w $2 $3
        stops=$((stops + $(n_of stops)))
        grown $w $2 $3
        rm -f $w
        q $T fail $m $1 $2 $3
        failures=$((failures + $(n_of failures)))
    done
}
cp --sparse=always s24.raw a.raw
qemu-img convert -f raw -O vdi s24.raw a.vdi
qemu-img convert -f raw -O vpc -o force_size=on s24.raw a.vhd
qemu-img convert -f raw -O vhdx s24.raw a.vhdx
run a.raw s24.raw $((100 * M))
for x in vdi vhd vhdx; do run a.$x s24.raw $((100 * M)); done   # room in the block table
run a.vdi s24.raw $((2 * G)); run a.vhd s24.raw $((2 * G))      # blocks in the way move
q $T new b.vhdx $((24 * M)) $M; q $T fill b.vhdx s24.raw       # 1 MB blocks: a new, bigger table
run b.vhdx s24.raw $((200 * G))
q qemu-img check -r all -f vhdx logged.vhdx                     # its log replayed by qemu
grown logged.vhdx s24.raw $((200 * G))
q $T new b.vhd $((24 * M)) 0; q $T fill b.vhd s24.raw
run b.vhd s24.raw $((2040 * G))                                 # the format's limit
for m in live off; do q $T refuse $m b.vhd $((2041 * G)) "2040 GB"; done
# a disk ending inside a block, other bytes behind its end there; a VHDX whose file ends there too
q $T new c.vhd $((23 * M)) 0; q $T fill c.vhd s23.raw
printf junkjunk | dd of=c.vhd bs=1 seek=$(($(stat -c %s c.vhd) - 512 - M + 4096)) conv=notrunc status=none
q $T new c.vhdx $((23 * M)) $((8 * M)); q $T fill c.vhdx s23.raw
printf junkjunk | dd of=c.vhdx bs=1 seek=$(($(stat -c %s c.vhdx) - M + 4096)) conv=notrunc status=none
for x in vhd vhdx; do run c.$x s23.raw $((24 * M)); run c.$x s23.raw $((100 * M)); done
truncate -s -1M c.vhdx; run c.vhdx s23.raw $((100 * M))
# fixed-size images: with the VM off
qemu-img convert -f raw -O vpc -o subformat=fixed,force_size=on s24.raw fixed.vhd
qemu-img convert -f raw -O vhdx -o subformat=fixed s24.raw fixed.vhdx
qemu-img convert -f raw -O vdi -o static=on s24.raw fixed.vdi
for x in vhd vhdx; do run fixed.$x s24.raw $((100 * M)) off; done
for x in vdi vhd vhdx; do q $T refuse live fixed.$x $((100 * M)) "fixed-size"; done
q $T refuse off fixed.vdi $((100 * M)) "fixed-size"

# 3: the disk's state; a VHD whose header is where its table would grow
for x in raw vdi vhd vhdx; do q $T states a.$x; done
q $T new h.vhd $((24 * M)) 0; q $T hdrlast h.vhd
for m in live off; do q $T refuse $m h.vhd $((2 * G)) "no room to grow"; done
# lists next to the image that say, or may say, something needs it as it is
mkdir vm clone
: >clone/vm.cfg
for x in raw vdi vhd vhdx; do
    cp --sparse=always a.$x vm/disk.$x
    for m in live off; do
        printf 'nonsense\n' >vm/snapshots.cfg
        q $T refuse $m vm/disk.$x $((100 * M)) "snapshots.cfg near it cannot be read"
        rm vm/snapshots.cfg
        printf 'nonsense\n' >vm/linked-clones.cfg
        q $T refuse $m vm/disk.$x $((100 * M)) "linked-clones.cfg next to it cannot be read"
        printf 'format = 1\nclone = 1,clone\n' >vm/linked-clones.cfg
        q $T refuse $m vm/disk.$x $((100 * M)) "a linked clone"
        rm vm/linked-clones.cfg
    done
    rm vm/disk.$x
done
echo "PASS: disk growth: raw, VDI, VHD, VHDX live and with the VM off (fixed VHD and VHDX: off): $stops stops and $failures failed operations, every image whole; qemu-img agrees; refusals"
