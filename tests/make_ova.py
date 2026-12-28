#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""make_ova.py - test appliances for `vslop import` (src/disk/ova.c), made
without VirtualBox or VMware: an OVF descriptor in VirtualBox's or VMware's
style, its disks as streamOptimized VMDK (compressed grains with markers,
the footer at the end, as both write them; per VMware's "Virtual Disk
Format 5.0"), monolithicSparse VMDK, VHD (fixed or dynamic), VDI or raw, an
optional manifest (SHA-1 / SHA-256 / SHA-512), packed as a ustar .ova with
the descriptor first - or written as an .ovf with its files beside it.

  make_ova.py OUT.ova --disk RAW [--disk RAW2] [options]
  make_ova.py OUT.ovf --disk RAW ...          (files beside OUT.ovf)

Hostile variants for the unit tests: --evil traversal|abs|symlink|hardlink|
dup|baddigest|nomfentry|href-dotdot|href-url|doctype|bomb|gt-outside|
bad-grain-lba. Standard library only (docs/CODING.md 8).
"""
import argparse
import hashlib
import io
import os
import struct
import sys
import tarfile
import zlib

SECTOR = 512
GRAIN = 128          # sectors: 64 KB
GTES = 512


# ---------------------------------------------------------------- VMDK
def vmdk_header(capacity_sectors, flags, gd_offset, overhead, desc_off, desc_sectors, rgd=0, compress=1):
    h = struct.pack("<4sIIQQQQIQQQB4sH", b"KDMV", 3, flags, capacity_sectors, GRAIN, desc_off, desc_sectors,
                    GTES, rgd, gd_offset, overhead, 0, b"\n \r\n", compress)
    return h + b"\0" * (SECTOR - len(h))


def vmdk_descriptor(capacity_sectors, create_type, extent_line):
    d = ("# Disk DescriptorFile\nversion=1\nCID=12345678\nparentCID=ffffffff\n"
         'createType="%s"\n\n# Extent description\n%s\n\n# The Disk Data Base\n#DDB\n\n'
         'ddb.virtualHWVersion = "4"\nddb.adapterType = "ide"\n'
         'ddb.geometry.cylinders = "%d"\nddb.geometry.heads = "16"\nddb.geometry.sectors = "63"\n'
         % (create_type, extent_line, max(1, capacity_sectors // (16 * 63)))).encode()
    return d


def pad(b, n=SECTOR):
    return b + b"\0" * (-len(b) % n)


def marker(val, typ):
    return struct.pack("<QII", val, 0, typ) + b"\0" * (SECTOR - 16)


def vmdk_stream(raw, evil=None, vcap=0):
    """streamOptimized: header, descriptor, grains, GTs, GD, footer, EOS.
    vcap: the disk's capacity in bytes when larger than raw (the rest a
    hole: no grain tables for it)"""
    data_sectors = (len(raw) + SECTOR - 1) // SECTOR
    cap = max(data_sectors, (vcap + SECTOR - 1) // SECTOR)
    raw = raw + b"\0" * (data_sectors * SECTOR - len(raw))
    gd_entries = (cap + GRAIN * GTES - 1) // (GRAIN * GTES)
    desc = pad(vmdk_descriptor(cap, "streamOptimized", 'RW %d SPARSE "disk.vmdk"' % cap))
    overhead = 1 + len(desc) // SECTOR
    overhead = (overhead + GRAIN - 1) // GRAIN * GRAIN
    out = bytearray(vmdk_header(cap, 0x30001, 0xFFFFFFFFFFFFFFFF, overhead, 1, len(desc) // SECTOR))
    out += desc
    out += b"\0" * (overhead * SECTOR - len(out))
    gts = {}
    for g in range((data_sectors + GRAIN - 1) // GRAIN):
        chunk = raw[g * GRAIN * SECTOR:(g + 1) * GRAIN * SECTOR]
        if not any(chunk):
            continue
        if len(chunk) < GRAIN * SECTOR:
            chunk = chunk + b"\0" * (GRAIN * SECTOR - len(chunk))
        if evil == "bomb":
            chunk = chunk + b"\0" * (GRAIN * SECTOR * 64)   # far more than a grain
        z = zlib.compress(chunk, 6)
        lba = g * GRAIN + (GRAIN if evil == "bad-grain-lba" else 0)
        gts.setdefault(g // GTES, [0] * GTES)[g % GTES] = len(out) // SECTOR
        out += pad(struct.pack("<QI", lba, len(z)) + z)
    gd = []
    for t in range(gd_entries):
        if not any(gts.get(t, ())):
            gd.append(0)
            continue
        out += marker(GTES * 4 // SECTOR, 1)
        gd.append(len(out) // SECTOR)
        tbl = gts[t]
        if evil == "gt-outside":
            tbl = [x + (1 << 30) if x else 0 for x in tbl]
        out += pad(struct.pack("<%dI" % GTES, *tbl))
    out += marker((gd_entries * 4 + SECTOR - 1) // SECTOR, 2)
    gd_off = len(out) // SECTOR
    out += pad(struct.pack("<%dI" % gd_entries, *gd))
    out += marker(1, 3)
    out += vmdk_header(cap, 0x30001, gd_off, overhead, 1, len(desc) // SECTOR)
    out += b"\0" * SECTOR   # end-of-stream marker
    return bytes(out)


def vmdk_sparse(raw):
    """monolithicSparse: uncompressed grains, GD and GT after the header"""
    cap = (len(raw) + SECTOR - 1) // SECTOR
    raw = raw + b"\0" * (cap * SECTOR - len(raw))
    gd_entries = (cap + GRAIN * GTES - 1) // (GRAIN * GTES)
    desc = pad(vmdk_descriptor(cap, "monolithicSparse", 'RW %d SPARSE "disk.vmdk"' % cap))
    gd_sectors = (gd_entries * 4 + SECTOR - 1) // SECTOR
    gd_off = 1 + len(desc) // SECTOR
    gt_off = gd_off + gd_sectors
    gt_sectors = gd_entries * GTES * 4 // SECTOR
    overhead = (gt_off + gt_sectors + GRAIN - 1) // GRAIN * GRAIN
    gts = [0] * (gd_entries * GTES)
    data = bytearray()
    nxt = overhead
    for g in range((cap + GRAIN - 1) // GRAIN):
        chunk = raw[g * GRAIN * SECTOR:(g + 1) * GRAIN * SECTOR]
        if not any(chunk):
            continue
        gts[g] = nxt
        data += chunk + b"\0" * (GRAIN * SECTOR - len(chunk))
        nxt += GRAIN
    out = bytearray(vmdk_header(cap, 0x3, gd_off, overhead, 1, len(desc) // SECTOR, compress=0))
    out += desc
    out += pad(struct.pack("<%dI" % gd_entries, *[gt_off + i * GTES * 4 // SECTOR for i in range(gd_entries)]))
    out += struct.pack("<%dI" % len(gts), *gts)
    out += b"\0" * (overhead * SECTOR - len(out))
    out += data
    return bytes(out)


# ---------------------------------------------------------------- VHD, VDI
def vhd_footer(size, typ, data_off):
    f = bytearray(struct.pack(">8sIIQI4sI4sQQIII16sB", b"conectix", 2, 0x10000, data_off, 0, b"win ", 0x10000, b"Wi2k",
                              size, size, (1024 << 16) | (16 << 8) | 63, typ, 0, b"\x11" * 16, 0))
    f += b"\0" * (512 - len(f))
    s = (~sum(f)) & 0xFFFFFFFF
    f[64:68] = struct.pack(">I", s)
    return bytes(f)


def vhd_fixed(raw):
    raw = pad(raw)
    return raw + vhd_footer(len(raw), 2, 0xFFFFFFFFFFFFFFFF)


def vhd_dynamic(raw):
    raw = pad(raw)
    bs = 2 << 20
    nb = (len(raw) + bs - 1) // bs
    foot = vhd_footer(len(raw), 3, 512)
    bat_off = 512 + 1024
    bat_bytes = pad(b"\0" * (nb * 4))
    dyn = bytearray(struct.pack(">8sQQIII", b"cxsparse", 0xFFFFFFFFFFFFFFFF, bat_off, 0x10000, nb, bs))
    dyn += b"\0" * (1024 - len(dyn))
    s = (~sum(dyn)) & 0xFFFFFFFF
    dyn[36:40] = struct.pack(">I", s)
    bat = [0xFFFFFFFF] * nb
    blocks = bytearray()
    nxt = (bat_off + len(bat_bytes)) // SECTOR
    for b in range(nb):
        chunk = raw[b * bs:(b + 1) * bs]
        if not any(chunk):
            continue
        bat[b] = nxt
        blocks += b"\xff" * 512 + chunk + b"\0" * (bs - len(chunk))
        nxt += 1 + bs // SECTOR
    return foot + bytes(dyn) + pad(struct.pack(">%dI" % nb, *bat)) + bytes(blocks) + foot


def vdi_image(raw):
    raw = pad(raw)       # VirtualBox's sizes are whole sectors
    bs = 1 << 20
    size = len(raw)
    nb = (size + bs - 1) // bs
    off_map = 0x200
    off_data = (off_map + nb * 4 + bs - 1) // bs * bs
    hdr = bytearray(off_map)
    hdr[0:40] = b"<<< Oracle VM VirtualBox Disk Image >>>\n"
    struct.pack_into("<IIIII", hdr, 0x40, 0xBEDA107F, 0x00010001, 0x190, 1, 0)
    struct.pack_into("<II", hdr, 0x154, off_map, off_data)
    struct.pack_into("<IIII", hdr, 0x15C, 0, 0, 0, 512)
    struct.pack_into("<QIIII", hdr, 0x170, size, bs, 0, nb, 0)
    blocks = bytearray()
    m = []
    n = 0
    for b in range(nb):
        chunk = raw[b * bs:(b + 1) * bs]
        if not any(chunk):
            m.append(0xFFFFFFFF)
            continue
        m.append(n)
        n += 1
        blocks += chunk + b"\0" * (bs - len(chunk))
    struct.pack_into("<I", hdr, 0x184, n)
    mp = struct.pack("<%dI" % nb, *m)
    return bytes(hdr) + mp + b"\0" * (off_data - off_map - len(mp)) + bytes(blocks)


FORMATS = {
    "stream": ("vmdk", "http://www.vmware.com/interfaces/specifications/vmdk.html#streamOptimized"),
    "sparse": ("vmdk", "http://www.vmware.com/interfaces/specifications/vmdk.html#sparse"),
    "vhd": ("vhd", "http://technet.microsoft.com/en-us/virtualserver/bb676673.aspx"),
    "vhd-dyn": ("vhd", "http://technet.microsoft.com/en-us/virtualserver/bb676673.aspx"),
    "vdi": ("vdi", "http://www.virtualbox.org/manual/ch05.html#vdidetails"),
    "raw": ("img", "http://www.gnome.org/~markmc/qcow-image-format.html#raw"),
}


def disk_bytes(raw, fmt, evil=None, vcap=0):
    if fmt == "stream":
        return vmdk_stream(raw, evil, vcap)
    if fmt == "sparse":
        return vmdk_sparse(raw)
    if fmt == "vhd":
        return vhd_fixed(raw)
    if fmt == "vhd-dyn":
        return vhd_dynamic(raw)
    if fmt == "vdi":
        return vdi_image(raw)
    return raw


# ---------------------------------------------------------------- OVF
def ovf_text(a, files, disks):
    vbox = a.style == "vbox"
    x = ['<?xml version="1.0"?>']
    if a.evil == "doctype":
        x.append('<!DOCTYPE Envelope [<!ENTITY xxe SYSTEM "file:///etc/passwd">]>')
    x.append('<Envelope ovf:version="1.0" xml:lang="en-US" xmlns="http://schemas.dmtf.org/ovf/envelope/1" '
             'xmlns:ovf="http://schemas.dmtf.org/ovf/envelope/1" '
             'xmlns:rasd="http://schemas.dmtf.org/wbem/wscim/1/cim-schema/2/CIM_ResourceAllocationSettingData" '
             'xmlns:vssd="http://schemas.dmtf.org/wbem/wscim/1/cim-schema/2/CIM_VirtualSystemSettingData" '
             'xmlns:xsi="http://www.w3.org/2001/XMLSchema-instance" xmlns:vbox="http://www.virtualbox.org/ovf/machine" '
             'xmlns:vmw="http://www.vmware.com/schema/ovf">')
    x.append("  <References>")
    for fid, href, size, extra in files:
        x.append('    <File ovf:id="%s" ovf:href="%s" ovf:size="%d"%s/>' % (fid, href, size, extra))
    x.append("  </References>")
    x.append("  <DiskSection>\n    <Info>List of the virtual disks used in the package</Info>")
    for did, fid, cap, fmt in disks:
        cap_attr = 'ovf:capacity="%d"' % cap if vbox else 'ovf:capacity="%d" ovf:capacityAllocationUnits="byte * 2^20"' % ((cap + (1 << 20) - 1) >> 20)
        x.append('    <Disk %s ovf:diskId="%s" ovf:fileRef="%s" ovf:format="%s"/>' % (cap_attr, did, fid, FORMATS[fmt][1]))
    x.append("  </DiskSection>")
    x.append('  <NetworkSection>\n    <Info>Logical networks used in the package</Info>\n    <Network ovf:name="NAT">\n'
             '      <Description>Logical network used by this appliance.</Description>\n    </Network>\n  </NetworkSection>')
    x.append('  <VirtualSystem ovf:id="%s">\n    <Info>A virtual machine</Info>' % a.name)
    osattr = ' vmw:osType="%s"' % a.os if not vbox else ""
    x.append('    <OperatingSystemSection ovf:id="%d"%s>\n      <Info>The kind of installed guest operating system</Info>\n'
             '      <Description>%s</Description>%s\n    </OperatingSystemSection>'
             % (a.cim, osattr, a.os, "\n      <vbox:OSType ovf:required=\"false\">%s</vbox:OSType>" % a.os if vbox else ""))
    x.append('    <VirtualHardwareSection>\n      <Info>Virtual hardware requirements for a virtual machine</Info>\n'
             '      <System>\n        <vssd:ElementName>Virtual Hardware Family</vssd:ElementName>\n'
             '        <vssd:InstanceID>0</vssd:InstanceID>\n        <vssd:VirtualSystemIdentifier>%s</vssd:VirtualSystemIdentifier>\n'
             '        <vssd:VirtualSystemType>%s</vssd:VirtualSystemType>\n      </System>'
             % (a.name, "virtualbox-2.2" if vbox else "vmx-19"))
    inst = [1]

    def item(fields):
        x.append("      <Item>")
        for k, v in fields:
            x.append("        <rasd:%s>%s</rasd:%s>" % (k, v, k))
        x.append("      </Item>")
        inst[0] += 1
        return inst[0] - 1

    item([("Caption", "%d virtual CPU" % a.cpus), ("Description", "Number of virtual CPUs"), ("ElementName", "%d virtual CPU" % a.cpus),
          ("InstanceID", inst[0]), ("ResourceType", 3), ("VirtualQuantity", a.cpus)])
    if vbox:
        item([("AllocationUnits", "MegaBytes"), ("Caption", "%d MB of memory" % a.mem), ("ElementName", "%d MB of memory" % a.mem),
              ("InstanceID", inst[0]), ("ResourceType", 4), ("VirtualQuantity", a.mem)])
    else:
        item([("AllocationUnits", "byte * 2^20"), ("ElementName", "%dMB of memory" % a.mem),
              ("InstanceID", inst[0]), ("ResourceType", 4), ("VirtualQuantity", a.mem)])
    if a.controller == "sata":
        ctl = item([("Address", 0), ("Caption", "sataController0"), ("ElementName", "sataController0"), ("InstanceID", inst[0]),
                    ("ResourceSubType", "AHCI" if vbox else "vmware.sata.ahci"), ("ResourceType", 20)])
    elif a.controller == "scsi":
        ctl = item([("Address", 0), ("ElementName", "SCSI Controller 0"), ("InstanceID", inst[0]),
                    ("ResourceSubType", "lsilogic"), ("ResourceType", 6)])
    elif a.controller == "nvme":
        ctl = item([("Address", 0), ("ElementName", "NVME Controller 0"), ("InstanceID", inst[0]),
                    ("ResourceSubType", "vmware.nvme.controller"), ("ResourceType", 20)])
    else:
        ctl = item([("Address", 0), ("Caption", "ideController0"), ("ElementName", "ideController0"), ("InstanceID", inst[0]),
                    ("ResourceSubType", "PIIX4"), ("ResourceType", 5)])
    ide = item([("Address", 1), ("ElementName", "ideController1"), ("InstanceID", inst[0]), ("ResourceSubType", "PIIX4"), ("ResourceType", 5)])
    for i, (did, _, _, _) in enumerate(disks):
        item([("AddressOnParent", i), ("ElementName", "disk%d" % (i + 1)), ("HostResource", "/disk/%s" % did if vbox else "ovf:/disk/%s" % did),
              ("InstanceID", inst[0]), ("Parent", ctl), ("ResourceType", 17)])
    if a.iso:
        item([("AddressOnParent", 0), ("AutomaticAllocation", "true"), ("ElementName", "cdrom1"), ("HostResource", "ovf:/file/fileiso"),
              ("InstanceID", inst[0]), ("Parent", ide), ("ResourceType", 15)])
    elif a.cdrom:
        item([("AddressOnParent", 0), ("AutomaticAllocation", "false"), ("ElementName", "cdrom1"), ("InstanceID", inst[0]),
              ("Parent", ide), ("ResourceType", 15)])
    for n in range(a.nics):
        item([("AutomaticAllocation", "true"), ("Caption", "Ethernet adapter on 'NAT'"), ("Connection", "NAT" if n == 0 else "bridged"),
              ("ElementName", "Ethernet adapter on 'NAT'"), ("InstanceID", inst[0]),
              ("ResourceSubType", a.nic_model), ("ResourceType", 10)])
    if a.usb:
        item([("Address", 0), ("ElementName", "usb"), ("InstanceID", inst[0]), ("ResourceType", 23)])
    if a.sound:
        item([("AddressOnParent", 3), ("AutomaticAllocation", "false"), ("ElementName", "sound"), ("InstanceID", inst[0]),
              ("ResourceSubType", "ensoniq1371"), ("ResourceType", 35)])
    if a.floppy:
        item([("ElementName", "floppy0"), ("InstanceID", inst[0]), ("ResourceType", 14)])
    if not vbox:
        if a.efi:
            x.append('      <vmw:Config ovf:required="false" vmw:key="firmware" vmw:value="efi"/>')
        if a.secure_boot:
            x.append('      <vmw:Config ovf:required="false" vmw:key="uefi.secureBoot.enabled" vmw:value="true"/>')
    x.append("    </VirtualHardwareSection>")
    if vbox:
        x.append('    <vbox:Machine ovf:required="false" version="1.19-linux" uuid="{11111111-2222-3333-4444-555555555555}" name="%s" OSType="%s">'
                 % (a.name, a.os))
        x.append('      <ovf:Info>Complete VirtualBox machine configuration in VirtualBox format</ovf:Info>')
        x.append('      <Hardware>\n        <CPU count="%d"/>\n        <Memory RAMSize="%d"/>' % (a.cpus, a.mem))
        if a.efi:
            x.append('        <Firmware type="EFI"/>')
        if a.tpm:
            x.append('        <TrustedPlatformModule type="v2_0"/>')
        x.append('      </Hardware>\n      <Snapshot uuid="{x}" name="s1"><Hardware><Firmware type="BIOS"/></Hardware></Snapshot>\n'
                 '    </vbox:Machine>')
    x.append("  </VirtualSystem>\n</Envelope>\n")
    return "\n".join(x).encode()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("out")
    ap.add_argument("--disk", action="append", default=[], help="a raw image")
    ap.add_argument("--format", default="stream", choices=sorted(FORMATS))
    ap.add_argument("--style", default="vbox", choices=["vbox", "vmware"])
    ap.add_argument("--name", default="Test Appliance")
    ap.add_argument("--os", default="")
    ap.add_argument("--cim", type=int, default=0)
    ap.add_argument("--cpus", type=int, default=2)
    ap.add_argument("--mem", type=int, default=256)
    ap.add_argument("--efi", action="store_true")
    ap.add_argument("--secure-boot", action="store_true")
    ap.add_argument("--tpm", action="store_true")
    ap.add_argument("--controller", default="sata", choices=["sata", "ide", "scsi", "nvme"])
    ap.add_argument("--nics", type=int, default=1)
    ap.add_argument("--nic-model", default="E1000")
    ap.add_argument("--usb", action="store_true")
    ap.add_argument("--sound", action="store_true")
    ap.add_argument("--floppy", action="store_true")
    ap.add_argument("--cdrom", action="store_true", help="an empty CD drive")
    ap.add_argument("--iso", help="an ISO in the package, in the CD drive")
    ap.add_argument("--mf", default="sha256", choices=["sha1", "sha256", "sha512", "none"])
    ap.add_argument("--gzip", action="store_true", help="the disks gzip-compressed (ovf:compression)")
    ap.add_argument("--chunk", type=int, default=0, help="the disks in pieces of this many bytes (ovf:chunkSize)")
    ap.add_argument("--capacity", type=int, default=0, help="the capacity the descriptor declares (bytes; default the image's)")
    ap.add_argument("--vcap", type=int, default=0, help="--format stream: the VMDK's capacity (bytes), the part past the data a hole; "
                    "the descriptor declares it too")
    ap.add_argument("--tar-format", default="ustar", choices=["ustar", "gnu", "pax"])
    ap.add_argument("--evil", default=None)
    ap.add_argument("--image", action="store_true", help="write only the first disk's image (--format) to OUT")
    a = ap.parse_args()
    if a.image:
        data = disk_bytes(open(a.disk[0], "rb").read(), a.format, a.evil)
        fd = os.open(a.out, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        return 0
    if not a.os:
        a.os = "Ubuntu_64" if a.style == "vbox" else "ubuntu64Guest"
    if not a.cim:
        a.cim = 94 if "buntu" in a.os else 1
    base = os.path.splitext(os.path.basename(a.out))[0]
    ext, _ = FORMATS[a.format]
    members = []          # (name, bytes) in order after the descriptor
    files = []            # References
    disks = []            # DiskSection
    for i, path in enumerate(a.disk):
        raw = open(path, "rb").read()
        data = disk_bytes(raw, a.format, a.evil, a.vcap)
        name = "%s-disk%d.%s" % (base, i + 1, ext)
        if a.evil == "href-dotdot" and i == 0:
            name = "../" + name
        if a.evil == "href-url" and i == 0:
            name = "http://example.invalid/" + name
        extra = ""
        if a.gzip:
            import gzip as gz
            data = gz.compress(data)
            extra += ' ovf:compression="gzip"'
        cap = a.capacity or max(a.vcap, len(raw))
        if a.chunk:
            extra += ' ovf:chunkSize="%d"' % a.chunk
            for k in range(0, len(data), a.chunk):
                members.append(("%s.%09d" % (name, k // a.chunk), data[k:k + a.chunk]))
        else:
            members.append((name, data))
        files.append(("file%d" % (i + 1), name, len(data), extra))
        disks.append(("vmdisk%d" % (i + 1), "file%d" % (i + 1), cap, a.format))
    if a.iso:
        iso = open(a.iso, "rb").read()
        members.append((os.path.basename(a.iso), iso))
        files.append(("fileiso", os.path.basename(a.iso), len(iso), ""))
    ovf = ovf_text(a, files, disks)
    ovf_name = base + ".ovf"
    all_files = [(ovf_name, ovf)] + members
    if a.mf != "none":
        alg = {"sha1": "SHA1", "sha256": "SHA256", "sha512": "SHA512"}[a.mf]
        lines = []
        for n, d in all_files:
            if a.evil == "nomfentry" and n != ovf_name:
                continue
            h = hashlib.new(a.mf, d).hexdigest()
            if a.evil == "baddigest" and n != ovf_name:
                h = ("0" if h[0] != "0" else "1") + h[1:]
            lines.append("%s(%s)= %s\n" % (alg, n, h))
        all_files.append((base + ".mf", "".join(lines).encode()))
    if a.out.endswith(".ovf"):
        d = os.path.dirname(os.path.abspath(a.out))
        for n, data in all_files:
            if "/" in n:
                continue
            fd = os.open(os.path.join(d, n), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            with os.fdopen(fd, "wb") as f:
                f.write(data)
        return 0
    fd = os.open(a.out, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "wb") as f, tarfile.open(fileobj=f, mode="w", format={"ustar": tarfile.USTAR_FORMAT, "gnu": tarfile.GNU_FORMAT,
                                                                       "pax": tarfile.PAX_FORMAT}[a.tar_format]) as t:
        def add(n, data, typ=tarfile.REGTYPE, link=""):
            ti = tarfile.TarInfo(n)
            ti.size = len(data) if typ == tarfile.REGTYPE else 0
            ti.type = typ
            ti.linkname = link
            ti.mode = 0o644
            ti.uid = ti.gid = 64
            ti.uname = ti.gname = "someone"
            t.addfile(ti, io.BytesIO(data) if typ == tarfile.REGTYPE else None)
        for k, (n, data) in enumerate(all_files):
            if a.evil == "traversal" and k == 1:
                n = "../" + n
            if a.evil == "abs" and k == 1:
                n = "/tmp/" + n
            add(n, data)
            if a.evil == "dup" and k == 1:
                add(n, data[::-1])
        if a.evil == "symlink":
            add("link.vmdk", b"", tarfile.SYMTYPE, "/etc/passwd")
        if a.evil == "hardlink":
            add("hard.vmdk", b"", tarfile.LNKTYPE, all_files[1][0])
    if a.tar_format == "gnu":
        gnu_times(a.out)
    return 0


def gnu_times(path):
    """GNU tar's old header keeps atime and ctime where POSIX ustar has its
    name prefix (offset 345): fill them, as GNU tar --incremental does, so a
    reader that takes them for a prefix finds a folder in every name"""
    with open(path, "r+b") as f:
        off = 0
        while True:
            f.seek(off)
            h = bytearray(f.read(512))
            if len(h) < 512 or not any(h):
                break
            size = int(h[124:136].rstrip(b"\0 ") or b"0", 8)
            if h[257:265] == b"ustar  \0":
                h[345:357] = b"%011o\0" % 0o14000000000
                h[357:369] = b"%011o\0" % 0o14000000001
                h[148:156] = b"        "
                h[148:156] = b"%06o\0 " % sum(h)
                f.seek(off)
                f.write(h)
            off += 512 + (size + 511) // 512 * 512


if __name__ == "__main__":
    sys.exit(main())
