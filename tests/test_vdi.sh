#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# VirtualBox .vdi disks (src/disk/disk_vdi.c), checked against qemu-img's own
# implementation of the format: reading a VDI that qemu-img wrote, writing
# into one and having qemu-img read it back, and a VDI as a boot floppy.
set -e
cd "$(dirname "$0")/.."
TIDY="build/vdi-test"; . tests/tidy.sh
command -v qemu-img >/dev/null || { echo "SKIP: VDI test (needs qemu-img)"; exit 0; }
B=build/vdi-test
mkdir -p $B
cc -std=gnu11 -O2 -Wall -Wextra -Isrc -o $B/test_vdi tests/test_vdi.c src/disk/disk_vdi.c src/disk/disk_vbox.c src/disk/disk_snap.c src/core/vslop_config.c src/core/log.c

# 40 MB of data with holes: random 1 MB pieces, zeros elsewhere
python3 - "$B/data.raw" <<'EOF'
import os, random, sys
random.seed(7)
with open(sys.argv[1], "wb") as f:
    f.truncate(40 << 20)
    for i in range(12):
        f.seek(random.randrange(0, 39) << 20 | random.randrange(0, 2048) * 512)
        f.write(os.urandom(1 << 20))
EOF
qemu-img convert -f raw -O vdi $B/data.raw $B/data.vdi
$B/test_vdi read $B/data.vdi $B/data.raw

# writes: into a qemu-img VDI with data, and into an empty one
for start in data empty; do
    if [ $start = empty ]; then
        qemu-img create -q -f vdi $B/w.vdi 40M; truncate -s 0 $B/model.raw; truncate -s 40M $B/model.raw
    else
        cp $B/data.vdi $B/w.vdi; cp $B/data.raw $B/model.raw
    fi
    $B/test_vdi write $B/w.vdi $B/model.raw
    qemu-img check -q -f vdi $B/w.vdi
    qemu-img convert -f vdi -O raw $B/w.vdi $B/back.raw
    cmp $B/back.raw $B/model.raw
done

# AUD-25: the header changed between the checks and the reopen for writing,
# in a field the old comparison did not look at (data offset, block size's
# extra data): refused
for poke in 0x158 0x17C; do
    qemu-img create -q -f vdi $B/p.vdi 40M
    if VDI_TEST_REOPEN_POKE=$poke $B/test_vdi open $B/p.vdi >$B/poke.log 2>&1 || ! grep -q 'changed while vslop was opening it' $B/poke.log; then
        cat $B/poke.log; echo "FAIL: header field $poke changed before the reopen was not noticed"; exit 1
    fi
done

# the boot test floppy as a VDI
if [ -e /dev/kvm ] && [ -x build/vslop ]; then
    qemu-img convert -f raw -O vdi tests/bootdemo.img $B/bootdemo.vdi
    build/vslop -fda $B/bootdemo.vdi -keys 'hi\e' -expect 'vslop test OK' -timeout 20 >$B/boot.log 2>&1 ||
        { cat $B/boot.log; echo "FAIL: booting a VDI floppy"; exit 1; }
    B2=" and boots"
fi
rm -rf $B
echo "PASS: VDI images: reads match qemu-img, writes read back by qemu-img${B2:-}"
