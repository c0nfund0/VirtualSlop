#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_ahci.* src/dev/dev_ata.* src/dev/dev_fw.* src/dev/dev_fwcfg.*
# AHCI controller (src/dev/dev_ahci.c) through UEFI firmware's own AHCI driver:
# OVMF boots Alpine's ISO from the SATA CD-ROM (port 1) to GRUB, and GRUB
# reads a file from a FAT disk on port 0. No guest modules involved, so it
# is deterministic. Needs /dev/kvm, OVMF, mtools and sfdisk, and the ISO
# that tests/test_iso_boot.sh downloads; skips without them.
set -e
cd "$(dirname "$0")/.."
OVMF=/usr/share/ovmf/OVMF.fd
ISO=${VSLOP_TEST_ISO:-build/test-alpine.iso}
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: AHCI test (no usable /dev/kvm)"; exit 0; }
[ -f "$OVMF" ] && [ -s "$ISO" ] && command -v mformat >/dev/null && command -v sfdisk >/dev/null ||
    { echo "SKIP: AHCI test (needs $OVMF, $ISO, mtools, sfdisk)"; exit 0; }
make -s build/vslop
D=build/test-ahci-disk.img
rm -f "$D"; truncate -s 64M "$D"
printf 'label: dos\nstart=2048, type=c\n' | sfdisk -q "$D"
mformat -i "$D@@1M" -F ::
echo "ahci-$((6*7))-ok" > build/test-ahci-hello.txt
mcopy -i "$D@@1M" build/test-ahci-hello.txt ::HELLO.TXT
LOG=build/test-ahci.log
if build/vslop -m 512 -bios "$OVMF" -ahci -hda "$D" -cdrom "$ISO" -waitfor 'Press enter' \
       -keys 'cls\rcat (hd0,msdos1)/HELLO.TXT\r' -expect 'ahci-42-ok' -timeout 30 -settle 150 \
       </dev/null >"$LOG" 2>&1 && grep -a -q 'Sata(0x1' "$LOG"; then
    rm -f "$D"
    echo "PASS: AHCI: OVMF boots GRUB from the SATA CD, GRUB reads the SATA disk"
else
    tail -c 1500 "$LOG"; echo; echo "FAIL: AHCI test (full log: $LOG)"; exit 1
fi
