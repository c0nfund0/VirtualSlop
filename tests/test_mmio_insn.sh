#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# covers: src/core/mmio_insn.c src/core/mmio_insn.h tests/mmio_insn_cases.txt tests/mmio_insn_objdump.py
# The decoder behind the WHP fast path for device memory accesses
# (src/core/mmio_insn.c), with ASan and UBSan:
#  1. known answers: tests/mmio_insn_cases.txt, assembled by the GNU
#     assembler (the bytes are its, the expectations hand-written), every
#     shorter prefix of each refused;
#  2. a second decoder's answer: random instructions of the decoded forms
#     (prefixes, REX, ModRM/SIB/displacements, immediates) that the decoder
#     accepts, compared with objdump's disassembly - lengths, mnemonic,
#     access size, register and immediate - in 32- and 64-bit mode;
#  3. the load/store value helpers, and 2 million random byte strings.
set -e
cd "$(dirname "$0")/.."
B=build/mmio-insn-test
rm -rf $B; mkdir -p $B
CF="-std=gnu11 -O1 -g -Wall -Wextra -Werror -Wconversion -Wshadow -Isrc"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined"
if ! echo 'int main(void){return 0;}' | cc $SAN -x c -o $B/probe - 2>/dev/null; then SAN=""; fi
cc $CF $SAN -o $B/t tests/test_mmio_insn.c src/core/mmio_insn.c
RUN=""; [ -n "$SAN" ] && setarch -R true 2>/dev/null && RUN="setarch -R"
export ASAN_OPTIONS=detect_leaks=0

for tool in as objcopy objdump python3; do
    command -v $tool >/dev/null 2>&1 || { echo "SKIP: no $tool (binutils, python3) for the known answers"; exit 0; }
done

# 1. the cases file -> "MODE HEX = EXPECT"
: >$B/cases
n=0
while IFS= read -r line; do
    case "$line" in ''|'#'*) continue ;; esac
    mode=$(echo "$line" | cut -d'|' -f1 | tr -d ' ')
    insn=$(echo "$line" | cut -d'|' -f2 | sed 's/^ *//; s/ *$//')
    expect=$(echo "$line" | cut -d'|' -f3 | sed 's/^ *//; s/ *$//')
    case "$insn" in
    .hex*) hex=${insn#.hex } ;;
    *)
        n=$((n + 1))
        printf '%s\n' "$insn" >$B/a.s
        as --"$mode" -o $B/a.o $B/a.s 2>$B/as.err || { cat $B/as.err; echo "FAIL: as cannot assemble: $insn"; exit 1; }
        objcopy -O binary -j .text $B/a.o $B/a.bin
        hex=$(od -An -v -tx1 $B/a.bin | tr -s ' \n' ' ' | sed 's/^ //; s/ $//') ;;
    esac
    printf '%s %s = %s\n' "$mode" "$hex" "$expect" >>$B/cases
done <tests/mmio_insn_cases.txt
$RUN $B/t check <$B/cases >$B/check.log 2>&1 || { cat $B/check.log; echo "FAIL: known answers"; exit 1; }
msg="$(tail -n 1 $B/check.log) ($n assembled)"

# 2. objdump's reading of random accepted instructions
for mode in 32 64; do
    $RUN $B/t random $mode 4000 $mode >$B/rand$mode.txt 2>$B/rand$mode.err || { cat $B/rand$mode.err; echo "FAIL: random $mode"; exit 1; }
    cut -d= -f1 $B/rand$mode.txt | tr -d ' \n' >$B/rand$mode.hex
    python3 -I -c 'import sys; open(sys.argv[2], "wb").write(bytes.fromhex(open(sys.argv[1]).read()))' \
        $B/rand$mode.hex $B/rand$mode.bin
    arch=i386; [ $mode = 64 ] && arch=i386:x86-64
    objdump -D -b binary -m $arch -M intel --insn-width=16 $B/rand$mode.bin >$B/rand$mode.dis
    python3 -I tests/mmio_insn_objdump.py $B/rand$mode.txt $B/rand$mode.dis >$B/cmp$mode.log ||
        { cat $B/cmp$mode.log; echo "FAIL: decoder and objdump disagree ($mode-bit; $B/rand$mode.txt)"; exit 1; }
    msg="$msg; $mode-bit: $(cat $B/cmp$mode.log)"
done

# 3. value helpers and noise
$RUN $B/t semantics >$B/sem.log 2>&1 || { cat $B/sem.log; echo "FAIL: semantics"; exit 1; }
echo "PASS: $msg; $(tail -n 1 $B/sem.log)"
