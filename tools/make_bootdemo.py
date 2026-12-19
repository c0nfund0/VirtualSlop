#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Regenerates tests/bootdemo.img: a 1.44 MB floppy image with a 16-bit real-mode
boot sector that prints a message via INT 10h, echoes keystrokes via INT 16h,
and halts on ESC.

Boot sector (loaded by the BIOS at 0000:7C00):
    31 C0            xor ax, ax
    8E D8            mov ds, ax
    BE 29 7C         mov si, 0x7C29      ; -> message, right after this code
  print:
    AC               lodsb
    08 C0            or al, al
    74 09            jz short wait
    B4 0E            mov ah, 0x0E
    BB 07 00         mov bx, 0x0007
    CD 10            int 0x10            ; teletype output
    EB F2            jmp short print
  wait:
    B4 00            mov ah, 0x00
    CD 16            int 0x16            ; blocking key read
    3C 1B            cmp al, 0x1B        ; ESC?
    74 09            jz short halt
    B4 0E            mov ah, 0x0E
    BB 07 00         mov bx, 0x0007
    CD 10            int 0x10            ; echo the key
    EB EF            jmp short wait
  halt:
    F4               hlt
    EB FD            jmp short halt

Run: python3 tools/make_bootdemo.py   (writes tests/bootdemo.img)
"""
import os
CODE = bytes([
    0x31, 0xC0, 0x8E, 0xD8, 0xBE, 0x29, 0x7C,
    0xAC, 0x08, 0xC0, 0x74, 0x09, 0xB4, 0x0E, 0xBB, 0x07, 0x00, 0xCD, 0x10, 0xEB, 0xF2,
    0xB4, 0x00, 0xCD, 0x16, 0x3C, 0x1B, 0x74, 0x09, 0xB4, 0x0E, 0xBB, 0x07, 0x00, 0xCD, 0x10, 0xEB, 0xEF,
    0xF4, 0xEB, 0xFD,
])
MESSAGE = b"vslop test OK. Type keys, ESC halts.\r\n\x00"
IMAGE_SIZE = 1474560  # 1.44 MB floppy (2880 sectors x 512 bytes)
OUT_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tests", "bootdemo.img")

def build_image():
    if len(CODE) + len(MESSAGE) > 510:
        raise ValueError("code + message must fit before the boot signature at offset 510")
    img = bytearray(IMAGE_SIZE)
    img[0:len(CODE)] = CODE
    img[len(CODE):len(CODE) + len(MESSAGE)] = MESSAGE
    img[510] = 0x55
    img[511] = 0xAA
    return bytes(img)

if __name__ == "__main__":
    with open(OUT_PATH, "wb") as f:
        f.write(build_image())
    print(f"wrote {OUT_PATH} ({IMAGE_SIZE} bytes)")
