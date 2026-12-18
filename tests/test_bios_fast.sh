#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Checks the BIOS fast-path code three ways:
#   1. bios_fast.S still assembles to the bytes embedded in vslop_core.h
#   2. those bytes behave correctly on a real-mode CPU (QEMU, software mode)
#   3. including the hand-off to the ordinary trap stub for other functions
# Needs gcc, binutils and qemu-system-x86_64 (or qemu-system-i386).
set -e
cd "$(dirname "$0")/.."
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT

gcc -m16 -c src/bios/bios_fast.S -o "$T/fast.o"
ld -m elf_i386 -Ttext 0xC00 --defsym stub16=0x1B0 --defsym stub1a=0x1D0 \
   --oformat binary -o "$T/bios_fast.bin" "$T/fast.o"
python3 - "$T/bios_fast.bin" <<'PY'
import re, sys
blob = open(sys.argv[1], 'rb').read()
src = open('src/core/machine.c').read()
m = re.search(r'static const uint8_t BIOS_FAST\[\] = \{(.*?)\};', src, re.S)
if not m: sys.exit("BIOS_FAST[] not found in src/core/machine.c")
emb = bytes(int(x, 16) for x in re.findall(r'0x([0-9A-Fa-f]{2})', m.group(1)))
if emb != blob:
    print("src/core/machine.c BIOS_FAST[] is out of date. bios_fast.S assembles to:")
    print(',\n'.join('    ' + ','.join('0x%02X' % b for b in blob[i:i+16]) for i in range(0, len(blob), 16)))
    sys.exit(1)
print("embedded bytes match bios_fast.S (%d bytes)" % len(blob))
PY

QEMU=$(command -v qemu-system-x86_64 || command -v qemu-system-i386 || true)
if [ -z "$QEMU" ]; then echo "no qemu: byte check only"; exit 0; fi
( cd "$T" && gcc -m16 -c "$OLDPWD/tests/bios_fast_test.S" -o t.o &&
  ld -m elf_i386 -Ttext 0x7C00 --oformat binary -o t.img t.o && truncate -s 1474560 t.img )
timeout 30 "$QEMU" -accel tcg -m 16 -drive "file=$T/t.img,format=raw,if=floppy,readonly=on" -boot a \
    -display none -serial "file:$T/out.txt" -no-reboot >/dev/null 2>&1 &
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    sleep 1
    grep -q END "$T/out.txt" 2>/dev/null && break
done
kill $! 2>/dev/null || true
R=$(head -1 "$T/out.txt" 2>/dev/null || true)
echo "checks: $R"
[ "$R" = "PPPPPPPPPPPPPPPP" ] || { echo "FAIL (want 16 P)"; exit 1; }
echo "PASS: BIOS fast path"
