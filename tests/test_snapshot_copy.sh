#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/disk/disk_snap.* src/disk/disk_snap_ops.c src/disk/disk_vdi.c
# A copied VM must work independently of the original and its file times.
set -eu
cd "$(dirname "$0")/.."
mkdir -p build
B=$(mktemp -d "$PWD/build/snapshot-copy.XXXXXX")
trap 'rm -rf "$B"' EXIT
T=$B/t
cc -std=gnu11 -O1 -Wall -Wextra -Werror -Isrc -Itests -o "$T" tests/test_disk_snap.c \
    src/disk/disk_vdi.c src/disk/disk_vbox.c src/disk/disk_snap.c src/disk/disk_snap_ops.c src/disk/vdi_diff.c src/disk/disk_resize.c src/disk/disk_vhd.c \
    src/disk/vhd_write.c src/disk/disk_vhdx.c src/disk/disk_chain.c \
    src/core/vslop_config.c src/core/log.c src/core/term_filter.c
cd "$B"
mkdir original
printf 'format = 2\ndisk = disk.img,bus=ahci\n' >original/vm.cfg
truncate -s 8M original/disk.img
cp original/disk.img base
"$T" snap original take first
cp base current
"$T" write original current 57
cp -a original copied
mv original unavailable
"$T" read copied current
# Opening the chain must fail before a model comparison, even if a child
# masks the changed sector. Exercise the beginning, middle and end.
for offset in 0 4194304 8388607; do
    cp -a copied changed
    chmod u+w changed/disk.img
    printf X | dd of=changed/disk.img bs=1 seek="$offset" conv=notrunc status=none
    touch -d 2001-01-01 changed/disk.img
    chmod a-w changed/disk.img
    top=$("$T" current changed)
    if "$T" open "$top" >log 2>&1; then
        echo "FAIL: accepted modified raw base at offset $offset"
        exit 1
    fi
    grep -q "contents differ from the recorded hash" log || { cat log; exit 1; }
    rm -rf changed
done
echo "PASS: changed raw bases refused"
touch -d 2001-01-01 copied/disk.img
"$T" read copied current
"$T" snap copied restore first
"$T" read copied base
echo "PASS: copied raw snapshot chain after timestamp change and restore"
