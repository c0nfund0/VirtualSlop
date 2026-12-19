#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SMBIOS tables (src/dev/dev_smbios.c): tests/test_smbios.c builds them for
# several machines and walks them back (ASan/UBSan when available; the new
# module also with -Wconversion -Wshadow). Then, if dmidecode is installed,
# its own parser decodes the dump files too - an independent reader.
# Then, with /dev/kvm and the kernel tests/test_linux_boot.sh uses, Linux
# reads them in a guest: direct boot (the F-segment entry points) and, if
# OVMF is installed, through UEFI (fw_cfg; OVMF adds its own type 0).
set -e
cd "$(dirname "$0")/.."
B=build/smbios-test
mkdir -p $B
rm -f $B/*.bin
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc -std=gnu11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -Wno-unused-function $SAN \
   -DSMBIOS_STANDALONE -Isrc -o $B/test_smbios tests/test_smbios.c src/dev/dev_smbios.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
ASAN_OPTIONS=detect_leaks=0 $RUN $B/test_smbios $B >$B/log 2>&1 || { cat $B/log; echo "FAIL: SMBIOS unit test"; exit 1; }
RES="$(tail -n 1 $B/log)"
DMI=$(command -v dmidecode || ls /usr/sbin/dmidecode 2>/dev/null || true)
if [ -n "$DMI" ]; then
    for f in $B/*.bin; do
        $DMI --from-dump "$f" >"$f.txt" 2>&1 || { cat "$f.txt"; echo "FAIL: dmidecode cannot read $f"; exit 1; }
        if grep -q -i 'invalid\|wrong\|truncated\|<OUT OF SPEC>\|unknown type' "$f.txt"; then
            cat "$f.txt"; echo "FAIL: dmidecode complains about $f"; exit 1; fi
    done
    T=$B/uefi-8g-ep3.bin.txt
    grep -q 'UUID: 0123abcd-4567-89ab-cdef-0011223344ff' $T || { cat $T; echo "FAIL: dmidecode reads another UUID"; exit 1; }
    grep -q 'Manufacturer: VirtualSlop' $T && grep -q 'Product Name: vslop PC' $T || { cat $T; echo "FAIL: system information"; exit 1; }
    grep -q 'Core Count: 4' $T || { cat $T; echo "FAIL: core count"; exit 1; }
    [ "$(grep -c 'Size: 8 GB' $T)" = 1 ] || { cat $T; echo "FAIL: memory device size"; exit 1; }
    grep -q 'Range Size: 5 GB' $T && grep -q 'Range Size: 3 GB' $T || { cat $T; echo "FAIL: memory ranges"; exit 1; }
    [ "$(grep -c 'Size: 16 GB' $B/uefi-23g-ep3.bin.txt)" = 1 ] && grep -q 'Size: 7 GB' $B/uefi-23g-ep3.bin.txt \
        || { cat $B/uefi-23g-ep3.bin.txt; echo "FAIL: 23 GB as 16 + 7"; exit 1; }
    grep -q 'Vendor: VirtualSlop' $B/bios-512m-ep21.bin.txt || { cat $B/bios-512m-ep21.bin.txt; echo "FAIL: BIOS information"; exit 1; }
    RES="$RES; dmidecode $($DMI --version) decodes all $(ls $B/*.bin | wc -l) dumps"
else
    RES="$RES (no dmidecode: independent decode skipped)"
fi
K=build/test-vmlinuz
OVMF=/usr/share/ovmf/OVMF.fd
if [ -r /dev/kvm ] && [ -w /dev/kvm ] && [ -s "$K" ] && [ -s build/test-initrd.gz ]; then
    make -s build/vslop 2>/dev/null
    U=0123abcd-4567-89ab-cdef-0011223344ff
    for mode in direct uefi; do
        X=""; WANT="bios_vendor=VirtualSlop"
        if [ $mode = uefi ]; then
            [ -f "$OVMF" ] || continue
            X="-bios $OVMF"; WANT="bios_vendor=(EFI Development Kit II / OVMF|Ubuntu distribution of EDK II)"  # upstream / Ubuntu 24.04 builds
        fi
        L=$B/linux-$mode.log
        build/vslop $X -smp 2 -m 1024 -uuid $U -kernel "$K" -initrd build/test-initrd.gz -timeout 90 -settle 2500 \
            -failon 'Oops|Kernel panic|general protection fault' \
            -keys 'for f in sys_vendor product_name product_uuid bios_vendor; do echo "$f=$(cat /sys/class/dmi/id/$f)"; done; echo dmi-$((6*7)); poweroff -f\r' \
            -expect 'dmi-42' </dev/null >$L 2>&1 &&
        grep -a -q 'SMBIOS 3.0.0 present' $L && grep -a -q "product_uuid=$U" $L &&
        grep -a -q 'sys_vendor=VirtualSlop' $L && grep -a -q 'product_name=vslop PC' $L && grep -a -E -q "$WANT" $L ||
            { tail -n 30 $L; echo "FAIL: Linux does not read the SMBIOS tables ($mode boot; log $L)"; exit 1; }
        RES="$RES; Linux reads them ($mode boot)"
    done
else
    RES="$RES (no /dev/kvm or no test kernel: guest check skipped)"
fi
echo "PASS: SMBIOS tables: $RES"
