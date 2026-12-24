#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""mkiso.py - write vslbench64's bootable image: an ISO 9660 CD image that is
also a disk image (a "hybrid": write it to a USB stick, or attach it as a
hard disk).

  mkiso.py OUT.iso BOOT.BIN [--efi BOOTX64.EFI] [--readme FILE]

- BIOS, CD: El Torito no-emulation entry loading BOOT.BIN's first 2048 bytes
  (boot16.S stage 1 reads the rest).
- BIOS, disk: sector 0 is BOOT.BIN's first 512 bytes again (the same stage 1)
  with a partition table.
- UEFI, CD: a second El Torito entry (platform EFh) for EFIBOOT.IMG, a FAT12
  image holding EFI/BOOT/BOOTX64.EFI.
- UEFI, disk: MBR partition 2 (type EFh) is that same FAT image.

Python standard library only; the output is the same for the same inputs.
"""
import argparse
import os
import struct
import sys

SECTOR = 2048
DATE7 = bytes([126, 1, 1, 0, 0, 0, 0])               # 2026-01-01 00:00:00 UTC
DATE17 = b"2026010100000000" + b"\x00"
FAT_DATE = ((2026 - 1980) << 9) | (1 << 5) | 1


def both16(v):
    return struct.pack("<H", v) + struct.pack(">H", v)


def both32(v):
    return struct.pack("<I", v) + struct.pack(">I", v)


def pad(b, n, fill=b" "):
    if len(b) > n:
        raise ValueError("field too long")
    return b + fill * (n - len(b))


# ------------------------------------------------------------ FAT12

def fat12_image(files, total=2880):
    """A 1.44 MB-geometry FAT12 image; files maps 'DIR/DIR/NAME.EXT' to bytes."""
    spc, res, nfat, rootents, spf = 1, 1, 2, 224, 9
    root_secs = rootents * 32 // 512
    data0 = res + nfat * spf + root_secs
    nclusters = total - data0
    img = bytearray(total * 512)
    bs = bytearray(512)
    bs[0:3] = b"\xEB\x3C\x90"
    bs[3:11] = b"VSLBENCH"
    struct.pack_into("<HBHBHHBHHHII", bs, 11, 512, spc, res, nfat, rootents, total, 0xF0, spf, 18, 2, 0, 0)
    struct.pack_into("<BBBI11s8s", bs, 36, 0, 0, 0x29, 0x56534C42, b"EFIBOOT    ", b"FAT12   ")
    bs[510:512] = b"\x55\xAA"
    img[0:512] = bs
    fat = [0] * (nclusters + 2)
    fat[0], fat[1] = 0xFF0, 0xFFF
    nxt = [2]

    def alloc(nbytes):
        n = max(1, (nbytes + 511) // 512)
        first = nxt[0]
        if first + n > nclusters + 2:
            raise ValueError("FAT image too small")
        for i in range(n):
            fat[first + i] = first + i + 1 if i < n - 1 else 0xFFF
        nxt[0] += n
        return first

    def put(cluster, data):
        off = (data0 + cluster - 2) * 512
        img[off:off + len(data)] = data

    def dirent(name, attr, cluster, size):
        if name in (".", ".."):
            n = pad(name.encode(), 11)
        else:
            base, _, ext = name.partition(".")
            n = pad(base.encode(), 8) + pad(ext.encode(), 3)
        return n + struct.pack("<BBBHHHHHHHI", attr, 0, 0, 0, FAT_DATE, FAT_DATE, 0, 0, FAT_DATE, cluster, size)

    # build the tree: dict of dicts, leaves are bytes
    tree = {}
    for path, data in files.items():
        parts = path.upper().split("/")
        d = tree
        for p in parts[:-1]:
            d = d.setdefault(p, {})
        d[parts[-1]] = data

    def write_dir(d, self_cl, parent_cl):
        ents = []
        if self_cl:
            ents.append(dirent(".", 0x10, self_cl, 0))
            ents.append(dirent("..", 0x10, parent_cl, 0))
        for name in sorted(d):
            v = d[name]
            if isinstance(v, dict):
                cl = alloc(512)
                write_dir(v, cl, self_cl)
                ents.append(dirent(name, 0x10, cl, 0))
            else:
                cl = alloc(len(v))
                put(cl, v)
                ents.append(dirent(name, 0x20, cl, len(v)))
        blob = b"".join(ents)
        if self_cl:
            if len(blob) > 512:
                raise ValueError("directory too long")
            put(self_cl, blob)
        else:
            if len(blob) > root_secs * 512:
                raise ValueError("root directory too long")
            off = (res + nfat * spf) * 512
            img[off:off + len(blob)] = blob

    write_dir(tree, 0, 0)
    fb = bytearray(spf * 512)
    for n, v in enumerate(fat):
        o = n * 3 // 2
        if n & 1:
            fb[o] = (fb[o] & 0x0F) | ((v << 4) & 0xF0)
            fb[o + 1] = (v >> 4) & 0xFF
        else:
            fb[o] = v & 0xFF
            fb[o + 1] = (fb[o + 1] & 0xF0) | ((v >> 8) & 0x0F)
    for i in range(nfat):
        off = (res + i * spf) * 512
        img[off:off + len(fb)] = fb
    return bytes(img)


# ------------------------------------------------------------ ISO 9660

def dirrec(name, lba, size, is_dir):
    fi = name
    rec = bytearray(33 + len(fi) + (1 if len(fi) % 2 == 0 else 0))
    rec[0] = len(rec)
    rec[2:10] = both32(lba)
    rec[10:18] = both32(size)
    rec[18:25] = DATE7
    rec[25] = 2 if is_dir else 0
    rec[28:32] = both16(1)
    rec[32] = len(fi)
    rec[33:33 + len(fi)] = fi
    return bytes(rec)


def build(out, boot, efi, readme):
    if len(boot) < 2048 or boot[510:512] != b"\x55\xAA":
        sys.exit("mkiso.py: BOOT.BIN does not start with boot16.S's stage 1")
    files = [("BOOT.BIN", boot)]
    if efi is not None:
        files.append(("EFIBOOT.IMG", fat12_image({"EFI/BOOT/BOOTX64.EFI": efi})))
    if readme is not None:
        files.append(("README.TXT", readme))
    files.sort()
    # layout: 0-15 system area, 16 PVD, 17 boot record, 18 terminator,
    # 19 boot catalog, 20 L path table, 21 M path table, 22 root, then files
    lba = 23
    placed = []
    for name, data in files:
        placed.append((name, lba, data))
        lba += (len(data) + SECTOR - 1) // SECTOR
    total = lba
    where = {n: (l, d) for n, l, d in placed}
    boot_lba = where["BOOT.BIN"][0]
    nboot = (len(boot) + SECTOR - 1) // SECTOR
    if nboot * SECTOR > 0x97000:
        sys.exit("mkiso.py: BOOT.BIN too large for the 8000h-9F000h load area")
    boot = bytearray(boot)
    struct.pack_into("<IH", boot, 0x1B0, boot_lba, nboot)

    iso = bytearray(total * SECTOR)

    def put(l, data):
        iso[l * SECTOR:l * SECTOR + len(data)] = data

    # root directory
    root = bytearray(SECTOR)
    recs = [dirrec(b"\x00", 22, SECTOR, True), dirrec(b"\x01", 22, SECTOR, True)]
    for name, l, data in placed:
        recs.append(dirrec((name + ";1").encode(), l, len(data), False))
    blob = b"".join(recs)
    if len(blob) > SECTOR:
        sys.exit("mkiso.py: root directory too long")
    root[:len(blob)] = blob
    put(22, root)
    # path tables
    put(20, struct.pack("<BBIH", 1, 0, 22, 1) + b"\x00\x00")
    put(21, struct.pack(">BBIH", 1, 0, 22, 1) + b"\x00\x00")
    # PVD
    pvd = bytearray(SECTOR)
    pvd[0] = 1
    pvd[1:6] = b"CD001"
    pvd[6] = 1
    pvd[8:40] = pad(b"", 32)
    pvd[40:72] = pad(b"VSLBENCH64", 32)
    pvd[80:88] = both32(total)
    pvd[120:124] = both16(1)
    pvd[124:128] = both16(1)
    pvd[128:132] = both16(SECTOR)
    pvd[132:140] = both32(10)
    struct.pack_into("<I", pvd, 140, 20)
    struct.pack_into(">I", pvd, 148, 21)
    pvd[156:190] = dirrec(b"\x00", 22, SECTOR, True)
    for o, n in ((190, 128), (318, 128), (446, 128), (574, 128), (702, 37), (739, 37), (776, 37)):
        pvd[o:o + n] = pad(b"", n)
    pvd[574:574 + 10] = b"VSLBENCH64"
    pvd[813:830] = DATE17
    pvd[830:847] = DATE17
    pvd[847:864] = b"0" * 16 + b"\x00"
    pvd[864:881] = b"0" * 16 + b"\x00"
    pvd[881] = 1
    put(16, pvd)
    # El Torito boot record
    br = bytearray(SECTOR)
    br[0] = 0
    br[1:6] = b"CD001"
    br[6] = 1
    br[7:7 + 23] = b"EL TORITO SPECIFICATION"
    struct.pack_into("<I", br, 71, 19)
    put(17, br)
    term = bytearray(SECTOR)
    term[0] = 255
    term[1:6] = b"CD001"
    term[6] = 1
    put(18, term)
    # boot catalog
    cat = bytearray(SECTOR)
    val = bytearray(32)
    val[0] = 1
    val[1] = 0
    val[4:4 + 10] = b"VSLBENCH64"
    val[30], val[31] = 0x55, 0xAA
    s = sum(struct.unpack("<16H", bytes(val))) & 0xFFFF
    struct.pack_into("<H", val, 28, (0x10000 - s) & 0xFFFF)
    cat[0:32] = val
    struct.pack_into("<BBHBBHI", cat, 32, 0x88, 0, 0, 0, 0, 4, boot_lba)
    if efi is not None:
        elba, edata = where["EFIBOOT.IMG"]
        struct.pack_into("<BBH", cat, 64, 0x91, 0xEF, 1)
        nsec = len(edata) // 512
        struct.pack_into("<BBHBBHI", cat, 96, 0x88, 0, 0, 0, 0, nsec if nsec <= 0xFFFF else 0, elba)
    put(19, cat)
    for name, l, data in placed:
        put(l, boot if name == "BOOT.BIN" else data)
    # the MBR: stage 1 again, with a partition table
    mbr = bytearray(boot[:512])
    mbr[0x1BE:0x1FE] = bytes(64)

    def part(i, active, ptype, start, count):
        o = 0x1BE + 16 * i
        mbr[o] = 0x80 if active else 0
        mbr[o + 1:o + 4] = b"\xFE\xFF\xFF"
        mbr[o + 4] = ptype
        mbr[o + 5:o + 8] = b"\xFE\xFF\xFF"
        struct.pack_into("<II", mbr, o + 8, start, count)

    part(0, True, 0x00, 0, total * 4)
    if efi is not None:
        elba, edata = where["EFIBOOT.IMG"]
        part(1, False, 0xEF, elba * 4, len(edata) // 512)
    iso[0:512] = mbr
    tmp = out + ".part"
    with open(os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644), "wb") as f:
        f.write(iso)
    os.replace(tmp, out)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("out")
    ap.add_argument("boot")
    ap.add_argument("--efi")
    ap.add_argument("--readme")
    a = ap.parse_args()
    rd = lambda p: open(p, "rb").read() if p else None
    build(a.out, rd(a.boot), rd(a.efi), rd(a.readme))


if __name__ == "__main__":
    main()
