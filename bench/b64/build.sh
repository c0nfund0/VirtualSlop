#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# build.sh OBJDIR OUT.iso - build the vslbench64 boot image (make bench64).
#   OBJDIR   where the objects go (one per variant)
#   OUT.iso  the hybrid ISO: BIOS (CD and disk) and, with MinGW-w64, UEFI
# Environment: CC (gcc), MINGW (x86_64-w64-mingw32-gcc; empty or missing:
# BIOS only), B64_EXTRA (more kernel compiler flags, e.g. the test build's
# -DB64_SECONDS=0.15 -DB64_POWEROFF).
set -e
O=$1 OUT=$2
[ -n "$O" ] && [ -n "$OUT" ] || { echo "usage: build.sh OBJDIR OUT.iso" >&2; exit 2; }
S=$(dirname "$0")
CC=${CC:-gcc}
MINGW=${MINGW-x86_64-w64-mingw32-gcc}
mkdir -p "$O"
KCF="-m64 -O2 -std=gnu11 -ffreestanding -fno-pic -fno-pie -mno-red-zone -fno-stack-protector
     -fno-asynchronous-unwind-tables -fcf-protection=none -mcmodel=small
     -fno-tree-loop-distribute-patterns -Wall -Wextra -Werror $B64_EXTRA"
for f in kernel vmtests bench64 nic net gpu blk disk; do $CC $KCF -c "$S/$f.c" -o "$O/$f.o"; done
$CC $KCF -mgeneral-regs-only -c "$S/kisr.c" -o "$O/kisr.o"     # handlers never touch SSE
$CC -m64 -c "$S/kentry.S" -o "$O/kentry.o"
$CC -m64 -c "$S/work.S" -o "$O/work.o"
ld -m elf_x86_64 -nostdlib -static -z max-page-size=4096 -T "$S/kernel.ld" -o "$O/kernel.elf" \
   "$O/kentry.o" "$O/kernel.o" "$O/kisr.o" "$O/vmtests.o" "$O/bench64.o" "$O/nic.o" "$O/net.o" "$O/gpu.o" "$O/blk.o" "$O/disk.o" "$O/work.o"
objcopy -O binary "$O/kernel.elf" "$O/kernel.bin"
$CC -m32 -c "$S/boot16.S" -o "$O/boot16.o"
ld -m elf_i386 -T "$S/boot16.ld" -o "$O/boot16.elf" "$O/boot16.o"
objcopy -O binary "$O/boot16.elf" "$O/boot16.bin"
# the payload stage 1 loads: boot16 padded to one CD sector, then the kernel
cp "$O/boot16.bin" "$O/boot.bin"
truncate -s 2048 "$O/boot.bin"
cat "$O/kernel.bin" >> "$O/boot.bin"
EFI=
if [ -n "$MINGW" ] && command -v "$MINGW" >/dev/null 2>&1; then
    $MINGW -O2 -std=gnu11 -Wall -Wextra -Werror -ffreestanding -fno-stack-protector -fshort-wchar \
        -mno-red-zone -mno-stack-arg-probe -nostdlib -Wl,--subsystem,10 -Wl,-e,efi_main -Wl,--dynamicbase \
        -DKERNEL_BIN="\"$O/kernel.bin\"" -o "$O/BOOTX64.EFI" "$S/efi.c" "$S/efi_blob.S"
    EFI="--efi $O/BOOTX64.EFI"
else
    echo "build.sh: no $MINGW: $OUT boots with a BIOS only (no UEFI)" >&2
fi
python3 "$S/mkiso.py" "$OUT" "$O/boot.bin" $EFI --readme "$S/HOWTO.txt"
