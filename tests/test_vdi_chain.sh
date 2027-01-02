#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# VirtualBox VMs with snapshots (chains of differencing .vdi images,
# src/disk/disk_vdi.c, and .vbox machine files, src/disk/disk_vbox.c): reads through
# 1-4 images and 64, zero and unallocated blocks, copy on write into the
# newest image, parents left byte-identical, older snapshots and images with
# children kept read-only with writes in memory, and damaged or inconsistent
# chains refused. tests/test_vdi_chain.py writes the VMs and checks them
# with a VDI reader of its own.
set -e
cd "$(dirname "$0")/.."
TIDY="build/vdi-chain"; . tests/tidy.sh
B=build/vdi-chain
mkdir -p $B
cc -std=gnu11 -O2 -Wall -Wextra -Isrc -o $B/test_vdi tests/test_vdi.c src/disk/disk_vdi.c src/disk/disk_vbox.c src/disk/disk_snap.c src/core/vslop_config.c src/core/log.c
python3 tests/test_vdi_chain.py $B/test_vdi $B/work >$B/log 2>&1 || { cat $B/log; exit 1; }
N=$(grep -c '^ok' $B/log)
rm -rf $B
echo "PASS: VDI snapshot chains ($N checks)"
