#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Write the seed corpus of the vmgs fuzz target (tests/fuzz/corpus/vmgs):
a small version 1 and version 3 guest state (16 KB of data; fuzz_vmgs.c
pads with zeros and appends the VHD footer), with and without a pending
MokManager request. Layouts: src/disk/vmgs.h. None is a known crash.

  python3 -I tests/fuzz/make_vmgs_seeds.py
"""
import os
import struct
import uuid
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
GLOBAL = "8be4df61-93ca-11d2-aa0d-00e098032b8c"
SHIM = "605dab50-e046-4300-abb6-3dd810dd8b23"


def g(s):
    return uuid.UUID(s).bytes_le


def crc_at(b, at):
    b = bytearray(b)
    b[at:at + 4] = b"\0\0\0\0"
    struct.pack_into("<I", b, at, zlib.crc32(bytes(b)) & 0xffffffff)
    return bytes(b)


def v3(req):
    out = bytearray(16384)
    blob = b""
    for vend, name, attr, data in [(GLOBAL, "BootOrder", 7, b"\1\0")] + \
            ([(SHIM, "MokNew", 3, b"\1\2"), (SHIM, "MokAuth", 3, b"\3")] if req else []):
        nm = (name + "\0").encode("utf-16-le")
        blob += struct.pack("<III16s16sHH", 0, 48 + len(nm) + len(data), attr, b"\0" * 16, g(vend), len(nm), len(data)) + nm + data
    out[3 * 4096:3 * 4096 + len(blob)] = blob
    t = 2 * 4096
    out[t:t + 64] = struct.pack("<IIQ", 2, 1, 4096).ljust(64, b"\0")
    out[t + 64:t + 128] = struct.pack("<IIQ", 3, 1, len(blob)).ljust(64, b"\0")
    h = bytearray(168)
    struct.pack_into("<8sIIIIIIHH", h, 0, b"GUESTRTS", 0x30000, 0, 1, 168, 2, 1, 0, 0)
    out[0:168] = crc_at(h, 12)
    return bytes(out).rstrip(b"\0")


def v1(req):
    out = bytearray(16384)
    ent = bytearray(512)
    ent[0:16] = g("700f0c12-1515-4e4d-8d32-53f685bf44af")
    struct.pack_into("<QQ", ent, 32, 4, 31)
    gh = bytearray(92)
    struct.pack_into("<8sII", gh, 0, b"EFI PART", 0x10000, 92)
    struct.pack_into("<QII I", gh, 72, 2, 4, 128, zlib.crc32(bytes(ent)) & 0xffffffff)
    out[512:604] = crc_at(gh, 16)
    out[1024:1536] = ent
    shim = ',"%s":{"Variables":{"MokNew":{"Attributes":3,"Data":[1,2]},"MokAuth":{"Attributes":3,"Data":[3]}}}' % SHIM if req else ""
    js = ('{"Version":1,"Devices":{"ac6b8dc1-3257-4a70-b1b2-a9c9215659ad":{"States":{"Nvram":{"Vendors":{'
          '"%s":{"Variables":{"BootOrder":{"Attributes":7,"Data":[1,0]}}}%s}}}}}}' % (GLOBAL, shim))
    u = (js + "\0").encode("utf-16-le")
    part = 4 * 512
    out[part + 2 * 512:part + 2 * 512 + len(u)] = u
    h = bytearray(0x60)
    struct.pack_into("<8sIIIIII", h, 0, b"GUESTRTS", 0x10000, 0, 1, 0x60, 0x20, 0)
    struct.pack_into("<QQQQQQQQ", h, 32, 2, 12, len(u), 0, 14, 12, 0, 0)
    out[part:part + 0x60] = crc_at(h, 12)
    return bytes(out).rstrip(b"\0")


def main():
    d = os.path.join(HERE, "corpus", "vmgs")
    os.makedirs(d, exist_ok=True)
    for name, data in [("v3", v3(0)), ("v3-request", v3(1)), ("v1", v1(0)), ("v1-request", v1(1))]:
        with open(os.path.join(d, name), "wb") as f:
            f.write(data)


if __name__ == "__main__":
    main()
