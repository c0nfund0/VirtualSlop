#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""pe_swaprun.py FILE.exe...  - mark Windows programs "run from swap".

Windows reads a program's code from its .exe file as pages are first
needed, and may drop and read them again later. When the drive holding the
.exe goes away (a USB disk pulled, a network share lost) the next such read
fails and Windows ends the process (0xC0000006, in-page error), however
well the program itself handles the loss. With these two header flags
Windows copies the whole image to the page file when it starts the program
and never reads the file again:

  IMAGE_FILE_REMOVABLE_RUN_FROM_SWAP 0x0400  (the image is on removable media)
  IMAGE_FILE_NET_RUN_FROM_SWAP       0x0800  (... on the network)

MSVC's linker sets them with /SWAPRUN:CD /SWAPRUN:NET (build.bat); GNU ld
has no option for it, so the Makefile runs this after linking. Why: the
owner's vslop and vslop-manager died with the drive they ran from
(2026-12-23); the VM's own disk on that drive is held and retried
(src/disk/disk_guard.h). A PE checksum that is set is recomputed; signing
(which covers the header) comes after this.

  pe_swaprun.py --check FILE...   exit 1 unless every FILE has both flags
"""
import struct
import sys

FLAGS = 0x0400 | 0x0800


def pe_offsets(data, name):
    if len(data) < 0x40 or data[:2] != b"MZ":
        sys.exit("pe_swaprun: %s: not an MZ executable" % name)
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if pe + 24 + 68 > len(data) or data[pe:pe + 4] != b"PE\0\0":
        sys.exit("pe_swaprun: %s: no PE header" % name)
    return pe + 4 + 18, pe + 24 + 64          # Characteristics, CheckSum


def checksum(data, csum_off):
    """The PE image checksum (as imagehlp's CheckSumMappedFile)."""
    s = 0
    n = len(data)
    padded = data + (b"\0" if n % 2 else b"")
    for i in range(0, len(padded), 2):
        if csum_off <= i < csum_off + 4:
            continue
        s += padded[i] | padded[i + 1] << 8
        s = (s & 0xFFFF) + (s >> 16)
    s = (s & 0xFFFF) + (s >> 16)
    return (s + n) & 0xFFFFFFFF


def main(argv):
    check = argv[:1] == ["--check"]
    files = argv[1:] if check else argv
    if not files:
        print(__doc__)
        return 2
    bad = 0
    for name in files:
        with open(name, "rb") as f:
            data = bytearray(f.read())
        ch_off, cs_off = pe_offsets(data, name)
        ch = struct.unpack_from("<H", data, ch_off)[0]
        if check:
            if ch & FLAGS != FLAGS:
                print("pe_swaprun: %s: not marked run-from-swap (characteristics 0x%04x)" % (name, ch))
                bad = 1
            continue
        if ch & FLAGS == FLAGS:
            continue
        struct.pack_into("<H", data, ch_off, ch | FLAGS)
        if struct.unpack_from("<I", data, cs_off)[0]:
            struct.pack_into("<I", data, cs_off, checksum(bytes(data), cs_off))
        with open(name, "wb") as f:
            f.write(data)
    return bad


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
