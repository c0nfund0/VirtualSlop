# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare the device-access instruction decoder's answers with objdump's.

usage: mmio_insn_objdump.py DECODES DISASM

DECODES: lines "HEX... = KIND SIZE REG OPSIZE IMM" from
`test_mmio_insn random`, the instructions laid end to end in one file;
DISASM: `objdump -D -b binary -M intel --insn-width=16` of that file.
Every instruction must start where the decoder said the previous one
ended, and objdump's mnemonic, access size, register and immediate must
be the decoder's. Exit 1 at the first difference.
"""
import re
import sys

WIDTH = {}
for w, names in ((8, "rax rcx rdx rbx rsp rbp rsi rdi r8 r9 r10 r11 r12 r13 r14 r15"),
                 (4, "eax ecx edx ebx esp ebp esi edi r8d r9d r10d r11d r12d r13d r14d r15d"),
                 (2, "ax cx dx bx sp bp si di r8w r9w r10w r11w r12w r13w r14w r15w"),
                 (1, "al cl dl bl spl bpl sil dil r8b r9b r10b r11b r12b r13b r14b r15b ah ch dh bh")):
    for n in names.split():
        WIDTH[n] = w
PTR = {"BYTE": 1, "WORD": 2, "DWORD": 4, "QWORD": 8}
PREFIX_WORDS = {"data16", "data32", "addr32", "addr16", "ds", "es", "cs", "ss", "fs", "gs", "notrack"}


def parse_objdump(path):
    out = []
    for line in open(path, encoding="utf-8", errors="replace"):
        m = re.match(r"\s*([0-9a-f]+):\t([0-9a-f ]+)\t(.*)$", line.rstrip("\n"))
        if m:
            out.append((int(m.group(1), 16), m.group(2).split(), m.group(3).strip()))
    return out


def reading(asm):
    """objdump's text -> (kind, size, reg, imm) or None."""
    words = asm.split()
    while words and (words[0] in PREFIX_WORDS or words[0].startswith("rex")):
        words.pop(0)
    if not words:
        return None
    mnem, ops = words[0], " ".join(words[1:])
    ops = re.sub(r"\s+#.*$", "", ops)
    parts = [p.strip() for p in ops.split(",")]
    if len(parts) != 2:
        return None
    a, b = parts

    def mem(p):
        m = re.match(r"(BYTE|WORD|DWORD|QWORD) PTR ", p)
        return PTR[m.group(1)] if m else None
    if mnem == "mov" and mem(a):
        if b in WIDTH:
            return ("store", mem(a), b, 0)
        if re.match(r"(0x[0-9a-f]+|\d+)$", b):
            v = int(b, 0) & ((1 << (8 * mem(a))) - 1)
            return ("storeimm", mem(a), "-", v)
        return None
    if mnem in ("mov", "movzx", "movsx") and mem(b) and a in WIDTH:
        kind = {"mov": "load", "movzx": "loadzx", "movsx": "loadsx"}[mnem]
        return (kind, mem(b), a, 0)
    return None


def main():
    decodes = []
    for line in open(sys.argv[1], encoding="ascii"):
        hexpart, _, d = line.partition("=")
        kind, size, reg, opsize, imm = d.split()
        decodes.append((len(hexpart.split()), kind, int(size), reg, int(opsize), int(imm, 16), hexpart.strip()))
    dis = parse_objdump(sys.argv[2])
    at = 0
    di = 0
    for n, kind, size, reg, opsize, imm, hx in decodes:
        while di < len(dis) and dis[di][0] < at:
            di += 1
        if di >= len(dis) or dis[di][0] != at:
            print(f"FAIL: {hx}: objdump has no instruction at offset {at:#x} (length disagrees)")
            return 1
        off, nbytes, asm = dis[di]
        if len(nbytes) != n:
            print(f"FAIL: {hx}: decoder length {n}, objdump {len(nbytes)} ({asm})")
            return 1
        r = reading(asm)
        want = (kind, size, reg, imm)
        if r != want:
            print(f"FAIL: {hx}: decoder {want}, objdump reads '{asm}' as {r}")
            return 1
        if kind.startswith("load") and WIDTH.get(reg) != opsize:
            print(f"FAIL: {hx}: register {reg} but opsize {opsize}")
            return 1
        at += n
    print(f"{len(decodes)} agree with objdump")
    return 0


if __name__ == "__main__":
    sys.exit(main())
