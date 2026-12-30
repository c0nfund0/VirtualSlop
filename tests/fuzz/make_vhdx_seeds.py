#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Write the seed corpus of the vhdx fuzz target (tests/fuzz/corpus/vhdx):
patch lists for fuzz_vhdx.c's fresh 16 MB VHDX (its comment has the
format): opened as it is, read-only and for writing; a log entry to replay
(the log GUID set in both headers, one entry at the log's start that puts
block 0 at 5 MB and grows the file to 6 MB); one header damaged; a
differencing VHDX, read and written, its locator's key count and a key's
length damaged. None is a known crash.

  python3 -I tests/fuzz/make_vhdx_seeds.py
"""
import os
import struct

HERE = os.path.dirname(os.path.abspath(__file__))
MB = 1 << 20


def rec(off, data):
    out = b""
    while data:
        out += struct.pack("<IB", off, len(data[:255])) + data[:255]
        off += len(data[:255])
        data = data[255:]
    return out


def log_seed():
    guid = bytes(range(1, 17))
    seq = 7
    out = bytes([1 | 4 | 8])
    out += rec((64 << 10) + 48, guid) + rec((128 << 10) + 48, guid)
    head = bytearray(64 + 32)
    struct.pack_into("<4sIIIQII16sQQ", head, 0, b"loge", 0, 8192, 0, seq, 1, 0, guid, 6 * MB, 6 * MB)
    struct.pack_into("<4sIQQQ", head, 64, b"desc", 0, (5 * MB) | 6, 3 * MB, seq)
    out += rec(MB, bytes(head))
    out += rec(MB + 4096, b"data" + struct.pack("<I", seq >> 32))
    out += rec(MB + 8192 - 4, struct.pack("<I", seq & 0xffffffff))
    return out


def main():
    d = os.path.join(HERE, "corpus", "vhdx")
    os.makedirs(d, exist_ok=True)
    seeds = [
        ("plain", bytes([0])),
        ("write", bytes([8])),
        ("log", log_seed()),
        ("header1-damaged", bytes([8]) + rec((64 << 10) + 300, b"\x55")),
        # a plain VHDX that says it has a parent: refused without VHDX_ALLOW_PARENT
        ("parent-flag", bytes([2]) + rec(2 * MB + (64 << 10) + 4, b"\x02")),
        # differencing (flag 16: metadata at 3 MB, the locator 128 KB past it)
        ("diff", bytes([16])),
        ("diff-write", bytes([16 | 8])),
        ("diff-keycount", bytes([16]) + rec(3 * MB + (128 << 10) + 18, b"\xff\x00")),
        ("diff-keylen", bytes([16 | 8]) + rec(3 * MB + (128 << 10) + 20 + 8, b"\x01\x7f")),
    ]
    for name, data in seeds:
        with open(os.path.join(d, name), "wb") as f:
            f.write(data)


if __name__ == "__main__":
    main()
