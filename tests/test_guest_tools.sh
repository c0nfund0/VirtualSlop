#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/dev/dev_ahci.* src/dev/dev_ata.* tools/guest-tools/*
# -guest-tools: the guest tools disc as a second, read-only CD drive beside
# -cdrom. OVMF's shell must list it on AHCI port 2 (with -cdrom on port 1)
# and as the IDE secondary slave; without FILE, vslop looks for
# vslop-tools.iso in its own folder; a missing disc is a clear error.
# The disc's contents (tools/make_guest_tools.py) are not needed: a tiny
# ISO stands in. Needs /dev/kvm, OVMF and genisoimage or xorriso.
set -e
cd "$(dirname "$0")/.."
TIDY="build/test-guest-tools"; . tests/tidy.sh
OVMF=/usr/share/ovmf/OVMF.fd
[ -r /dev/kvm ] && [ -w /dev/kvm ] || { echo "SKIP: guest tools disc test (no usable /dev/kvm)"; exit 0; }
[ -f "$OVMF" ] || { echo "SKIP: guest tools disc test (no $OVMF)"; exit 0; }
if command -v xorriso >/dev/null; then MKISO="xorriso -as mkisofs"
elif command -v genisoimage >/dev/null; then MKISO=genisoimage
else echo "SKIP: guest tools disc test (no xorriso or genisoimage)"; exit 0; fi
make -s build/vslop
W=build/test-guest-tools
rm -rf "$W"; mkdir -p "$W/d" "$W/bin"
echo tools > "$W/d/README.TXT"
$MKISO -quiet -J -joliet-long -r -V VSLOP_TOOLS -o "$W/tools.iso" "$W/d"
cp "$W/tools.iso" "$W/main.iso"
fail() { tail -c 1500 "$2"; echo; echo "FAIL: guest tools disc: $1 (log: $2)"; exit 1; }

# AHCI: -cdrom on port 1, the tools disc on port 2, distinct serial numbers
L=$W/ahci.log
build/vslop -m 256 -bios "$OVMF" -ahci -cdrom "$W/main.iso" -guest-tools "$W/tools.iso" -timeout 40 -settle 500 \
    -waitfor 'Shell>' -keys 'map\r' -expect 'Sata(0x2,0xFFFF,0x0)' </dev/null >"$L" 2>&1 || fail "not on AHCI port 2" "$L"
grep -a -q 'Sata(0x1' "$L" || fail "-cdrom no longer on AHCI port 1" "$L"
grep -a -q 'VSLOP-CD-0002' "$L" || fail "no second serial number" "$L"

# IDE: secondary channel, slave
L=$W/ide.log
build/vslop -m 256 -bios "$OVMF" -ide -guest-tools "$W/tools.iso" -timeout 40 -settle 500 \
    -waitfor 'Shell>' -keys 'map\r' -expect 'Ata(Secondary,Slave' </dev/null >"$L" 2>&1 || fail "not the IDE secondary slave" "$L"

# no FILE: vslop-tools.iso next to the program; missing -> a clear error
cp build/vslop "$W/bin/vslop"
L=$W/default.log
if "$W/bin/vslop" -m 64 -guest-tools -fda tests/bootdemo.img -timeout 5 </dev/null >"$L" 2>&1; then
    fail "started without a disc" "$L"
fi
grep -a -q "$W/bin/vslop-tools.iso" "$L" || fail "default path is not next to the program" "$L"
cp "$W/tools.iso" "$W/bin/vslop-tools.iso"
"$W/bin/vslop" -m 64 -guest-tools -fda tests/bootdemo.img -keys 'hi\e' -expect 'vslop test OK' -timeout 20 \
    </dev/null >"$L" 2>&1 || fail "the default disc next to the program was not used" "$L"
rm -f "$W/bin/vslop"
echo "PASS: guest tools disc: AHCI port 2 beside -cdrom, IDE secondary slave, default next to vslop"
