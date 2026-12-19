#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
vslop_emu - pure-software fallback for testing bootdemo.img when neither
Hyper-V (vslop.c) nor KVM (vslop_kvm.c) hardware virtualization is available,
e.g. this sandbox, which has no /dev/kvm and no VT-x/AMD-V exposed to it.

This is NOT a general x86 emulator. It decodes exactly the handful of 8086
opcodes bootdemo.img's boot sector uses (register-direct operands only -
see OPCODES below) and raises clearly on anything else, rather than silently
misinterpreting an instruction it wasn't built for. INT 10h/16h handling
mirrors vslop_kvm.c: AH=0x0E teletype output onto an 80x25 text buffer, and
INT 16h always returns the next scripted key immediately (never blocks).

Usage:
    python3 tools/vslop_emu.py tests/bootdemo.img [--keys "ABC\\x1b"] [--expect STRING]
                                       [--png out.png]
"""
import argparse
import struct
import sys

REG16 = ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"]
REG8_LO = {"ax": "al", "cx": "cl", "dx": "dl", "bx": "bl"}
REG8_HI = {"ax": "ah", "cx": "ch", "dx": "dh", "bx": "bh"}
SREG = ["es", "cs", "ss", "ds"]


class Cpu:
    def __init__(self, code, origin=0x7C00):
        self.mem = bytearray(1 << 20)
        self.mem[origin:origin + len(code)] = code
        self.reg = {r: 0 for r in REG16}
        self.sreg = {s: 0 for s in SREG}
        self.sreg["cs"] = 0
        self.ip = origin
        self.zf = False
        self.halted = False
        self.screen = [[" "] * 80 for _ in range(25)]
        self.cur_row = self.cur_col = 0
        self.key_fn = None

    # ---- 16/8-bit register access (mod==3, register-direct, only form used) --
    def get16(self, idx):
        return self.reg[REG16[idx]]

    def set16(self, idx, v):
        self.reg[REG16[idx]] = v & 0xFFFF

    def get8(self, idx):
        name = REG16[idx & 3]
        return (self.reg[name] >> 8 if idx >= 4 else self.reg[name]) & 0xFF

    def set8(self, idx, v):
        name = REG16[idx & 3]
        if idx >= 4:
            self.reg[name] = (self.reg[name] & 0x00FF) | ((v & 0xFF) << 8)
        else:
            self.reg[name] = (self.reg[name] & 0xFF00) | (v & 0xFF)

    def fetch8(self):
        b = self.mem[self.ip]
        self.ip += 1
        return b

    def fetch16(self):
        v = struct.unpack_from("<H", self.mem, self.ip)[0]
        self.ip += 2
        return v

    # ---- screen (80x25 text, same conventions as vslop.c/vslop_kvm.c) ----
    def putc(self, ch):
        if ch == 13:
            self.cur_col = 0
            return
        if ch == 10:
            self.cur_row += 1
        elif ch == 8:
            self.cur_col = max(0, self.cur_col - 1)
        else:
            self.screen[self.cur_row][self.cur_col] = chr(ch) if 0x20 <= ch < 0x7F else " "
            self.cur_col += 1
            if self.cur_col >= 80:
                self.cur_col = 0
                self.cur_row += 1
        if self.cur_row >= 25:
            self.screen.pop(0)
            self.screen.append([" "] * 80)
            self.cur_row = 24

    def bios_int(self, vec):
        if vec == 0x10 and self.get8(4) == 0x0E:   # AH=0x0E teletype
            self.putc(self.get8(0))                 # AL
        elif vec == 0x16 and self.get8(4) in (0x00, 0x10):
            self.set16(0, self.key_fn())             # AX = next scripted key

    def step(self):
        op = self.fetch8()
        if op == 0x31:  # XOR r/m16, r16 (mod==3 only)
            modrm = self.fetch8()
            assert modrm >> 6 == 3, "XOR: only register-direct supported"
            reg, rm = (modrm >> 3) & 7, modrm & 7
            self.set16(rm, self.get16(rm) ^ self.get16(reg))
        elif op == 0x8E:  # MOV Sreg, r/m16
            modrm = self.fetch8()
            assert modrm >> 6 == 3, "MOV Sreg: only register-direct supported"
            sreg, rm = (modrm >> 3) & 7, modrm & 7
            self.sreg[SREG[sreg]] = self.get16(rm)
        elif 0xB8 <= op <= 0xBF:  # MOV r16, imm16
            self.set16(op - 0xB8, self.fetch16())
        elif 0xB0 <= op <= 0xB7:  # MOV r8, imm8
            self.set8(op - 0xB0, self.fetch8())
        elif op == 0xAC:  # LODSB  (DS:SI -> AL; DS is tracked but RAM is flat here)
            self.set8(0, self.mem[self.reg["si"]])
            self.reg["si"] = (self.reg["si"] + 1) & 0xFFFF
        elif op == 0x08:  # OR r/m8, r8 (mod==3 only)
            modrm = self.fetch8()
            assert modrm >> 6 == 3, "OR: only register-direct supported"
            reg, rm = (modrm >> 3) & 7, modrm & 7
            v = self.get8(rm) | self.get8(reg)
            self.set8(rm, v)
            self.zf = v == 0
        elif op == 0x3C:  # CMP AL, imm8
            v = self.fetch8()
            self.zf = self.get8(0) == v
        elif op == 0x74:  # JZ rel8
            d = self.fetch8()
            if self.zf:
                self.ip += d - 256 if d >= 128 else d
        elif op == 0xEB:  # JMP rel8
            d = self.fetch8()
            self.ip += d - 256 if d >= 128 else d
        elif op == 0xCD:  # INT imm8
            self.bios_int(self.fetch8())
        elif op == 0xF4:  # HLT
            self.halted = True
        else:
            raise NotImplementedError(
                f"opcode 0x{op:02X} at IP=0x{self.ip - 1:04X} is not in this "
                "emulator's intentionally small supported set")

    def run(self, key_fn, max_steps=100000):
        self.key_fn = key_fn
        steps = 0
        while not self.halted and steps < max_steps:
            self.step()
            steps += 1
        if steps >= max_steps:
            raise RuntimeError("did not halt within max_steps (infinite loop?)")


def make_key_fn(keys):
    state = {"i": 0}

    def next_key():
        if state["i"] < len(keys):
            c = keys[state["i"]]
            state["i"] += 1
            return ord(c)
        return 0x1B  # script exhausted: feed ESC so the guest can halt

    return next_key


def unescape(s):
    return (s.encode().decode("unicode_escape"))


def render_png(screen, path):
    from PIL import Image, ImageDraw, ImageFont
    cell_w, cell_h = 9, 16
    img = Image.new("RGB", (80 * cell_w, 25 * cell_h), (0, 0, 0))
    draw = ImageDraw.Draw(img)
    try:
        font = ImageFont.truetype(
            "/home/coder/.local/lib/python3.10/site-packages/matplotlib/mpl-data/fonts/ttf/DejaVuSansMono.ttf",
            14)
    except OSError:
        font = ImageFont.load_default()
    for row in range(25):
        line = "".join(screen[row])
        if line.strip():
            draw.text((0, row * cell_h), line, font=font, fill=(192, 192, 192))
    img.save(path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("image")
    ap.add_argument("--keys", default="ABC\\x1b")
    ap.add_argument("--expect", default="vslop test OK")
    ap.add_argument("--png", default=None)
    args = ap.parse_args()

    with open(args.image, "rb") as f:
        boot = f.read(512)
    if len(boot) != 512:
        sys.exit(f"{args.image} is shorter than one sector")
    if boot[510:512] != b"\x55\xAA":
        sys.exit(f"{args.image}: missing 0x55AA boot signature at offset 510")

    cpu = Cpu(boot)
    cpu.run(make_key_fn(unescape(args.keys)))

    lines = ["".join(row).rstrip() for row in cpu.screen]
    print("---- final screen ----")
    for line in lines:
        if line:
            print(line)
    print("-----------------------")

    found = any(args.expect in line for line in lines)
    print(f"{'PASS' if found else 'FAIL'}: {args.expect}")

    if args.png:
        render_png(cpu.screen, args.png)
        print(f"wrote {args.png}")

    sys.exit(0 if found else 1)


if __name__ == "__main__":
    main()
