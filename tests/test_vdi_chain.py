#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""VirtualBox VMs with snapshots: chains of differencing VDI images.

Writes VM folders laid out the way VirtualBox makes them (MyVM/MyVM.vdi,
MyVM/Snapshots/{uuid}.vdi, MyVM/MyVM.vbox with its media registry and
snapshot tree), byte-exact VDI 1.1 headers (offsets in src/disk/disk_vdi.c), and
reads them back with a reader of its own (the reference model). Then drives
vslop's disk code through build/vdi-chain/test_vdi (tests/test_vdi.c):

  python3 tests/test_vdi_chain.py TEST_VDI_BINARY WORKDIR

Run by tests/test_vdi_chain.sh, which builds the binary.
"""
import hashlib
import os
import random
import shutil
import struct
import subprocess
import sys
import uuid as uuidlib

FREE, ZERO = 0xFFFFFFFF, 0xFFFFFFFE
MB = 1 << 20
BIN, WORK = sys.argv[1], sys.argv[2]
rng = random.Random(1234)
failures = []


def new_uuid():
    return uuidlib.UUID(int=rng.getrandbits(128), version=4)


# --------------------------------------------------------------- the writer
class Img:
    """One VDI image: type 1 dynamic, 2 fixed, 4 differencing."""

    def __init__(self, typ, size, bsize, parent=None):
        self.typ, self.size, self.bsize, self.parent = typ, size, bsize, parent
        self.uuid, self.modify = new_uuid(), new_uuid()
        self.link = parent.uuid if parent else None
        self.pmodify = parent.modify if parent else None
        self.nblocks = (size + bsize - 1) // bsize
        self.blocks = {}        # block -> bytes, or ZERO
        self.path = None

    def fill(self, frac_data, frac_zero):
        for b in range(self.nblocks):
            r = rng.random()
            if r < frac_data:
                self.blocks[b] = rng.randbytes(self.bsize)
            elif r < frac_data + frac_zero:
                self.blocks[b] = ZERO
        return self

    def bytes(self, hdr_size=0x190):
        mp, data = [FREE] * self.nblocks, []
        if self.typ == 2:
            for b in range(self.nblocks):
                v = self.blocks.get(b, ZERO)
                data.append(bytes(self.bsize) if v == ZERO else v)
                mp[b] = b
        else:
            order = list(self.blocks)
            rng.shuffle(order)      # data blocks in any order, as after random writes
            for b in order:
                if self.blocks[b] == ZERO:
                    mp[b] = ZERO
                else:
                    mp[b] = len(data)
                    data.append(self.blocks[b])
        off_map = 0x200
        align = MB if self.bsize >= MB else 512
        off_data = (off_map + 4 * self.nblocks + align - 1) // align * align
        h = bytearray(off_data)
        h[0:64] = b"<<< Oracle VM VirtualBox Disk Image >>>\n".ljust(64, b"\0")
        struct.pack_into("<IIII", h, 0x40, 0xBEDA107F, 0x00010001, hdr_size, self.typ)
        struct.pack_into("<II", h, 0x154, off_map, off_data)
        struct.pack_into("<IIII", h, 0x15C, 0, 0, 0, 512)          # legacy geometry
        struct.pack_into("<QIIII", h, 0x170, self.size, self.bsize, 0, self.nblocks, len(data))
        h[0x188:0x198] = self.uuid.bytes_le
        h[0x198:0x1A8] = self.modify.bytes_le
        if self.link:
            h[0x1A8:0x1B8] = self.link.bytes_le
            h[0x1B8:0x1C8] = self.pmodify.bytes_le
        struct.pack_into("<%dI" % self.nblocks, h, off_map, *mp)
        return bytes(h) + b"".join(data)

    def write(self, path, **kw):
        self.path = path
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(self.bytes(**kw))
        return self

    def expected(self):
        """The disk as this image and its parents show it, from the in-memory blocks."""
        chain = []
        x = self
        while x:
            chain.append(x)
            x = x.parent
        out = bytearray(self.size)
        for s in range(0, self.size, 512):
            for x in chain:
                b = s // x.bsize
                if b >= x.nblocks:
                    break
                v = x.blocks.get(b)
                if v is None and x.typ != 2:
                    continue
                if v is not None and v != ZERO:
                    o = s - b * x.bsize
                    out[s:s + 512] = v[o:o + 512]
                break
        return bytes(out)


# --------------------------------------------------------------- the reader
def read_vdi(path):
    with open(path, "rb") as f:
        d = f.read()
    sig, ver, hsz, typ = struct.unpack_from("<IIII", d, 0x40)
    assert sig == 0xBEDA107F and ver >> 16 == 1, path
    off_map, off_data = struct.unpack_from("<II", d, 0x154)
    size, bsize, extra, nblocks, nalloc = struct.unpack_from("<QIIII", d, 0x170)
    mp = list(struct.unpack_from("<%dI" % nblocks, d, off_map))
    used = [e for e in mp if e < ZERO]
    assert len(used) == len(set(used)), path + ": a data block used twice"
    assert all(e < nalloc for e in used), path + ": map entry past the allocated blocks"
    assert len(used) == nalloc, path + ": allocated count %d, map uses %d" % (nalloc, len(used))
    assert len(d) >= off_data + nalloc * (bsize + extra), path + ": data area past the end"
    return dict(path=path, d=d, typ=typ, size=size, bsize=bsize, extra=extra, nblocks=nblocks, map=mp,
                off_data=off_data, uuid=d[0x188:0x198], modify=d[0x198:0x1A8], link=d[0x1A8:0x1B8], pmod=d[0x1B8:0x1C8])


def read_chain(paths):
    """paths: top first. Checks the links, returns the disk's bytes."""
    imgs = [read_vdi(p) for p in paths]
    for c, p in zip(imgs, imgs[1:]):
        assert c["typ"] == 4 and c["link"] == p["uuid"] and c["pmod"] == p["modify"], c["path"]
    out = bytearray(imgs[0]["size"])
    for s in range(0, len(out), 512):
        for x in imgs:
            b = s // x["bsize"]
            if b >= x["nblocks"]:
                break
            e = x["map"][b]
            if e == FREE and x["typ"] == 4:
                continue
            if e < ZERO:
                at = x["off_data"] + e * (x["bsize"] + x["extra"]) + x["extra"] + s - b * x["bsize"]
                out[s:s + 512] = x["d"][at:at + 512]
            break
    return bytes(out)


# --------------------------------------------------------------- .vbox files
def vbox_xml(name, disks, snaps, current, extra_disk_attr=""):
    """disks: Img list (base first, each child nests in its parent);
    snaps: [(name, Img attached)] oldest first, each nested in the previous;
    current: the Img the VM runs on."""
    folder = os.path.dirname(disks[0].path)

    def loc(img):
        return os.path.relpath(img.path, folder)

    def hd(i):
        if i >= len(disks):
            return ""
        d = disks[i]
        kids = [j for j in range(len(disks)) if disks[j].parent is d]
        inner = "".join(hd(j) for j in kids)
        attrs = 'uuid="{%s}" location="%s" format="VDI"%s' % (d.uuid, loc(d), extra_disk_attr if i == 0 else "")
        return "<HardDisk %s>%s</HardDisk>" % (attrs, inner) if inner else "<HardDisk %s/>" % attrs

    def storage(img):
        return ('<StorageControllers><StorageController name="SATA" type="AHCI" PortCount="2">'
                '<AttachedDevice passthrough="false" type="DVD" port="1" device="0"/>'
                '<AttachedDevice type="HardDisk" hotpluggable="false" port="0" device="0">'
                '<Image uuid="{%s}"/></AttachedDevice></StorageController></StorageControllers>' % img.uuid)

    def snap(i):
        if i >= len(snaps):
            return ""
        n, img = snaps[i]
        inner = snap(i + 1)
        return ('<Snapshot uuid="{%s}" name="%s" timeStamp="2026-12-17T10:00:00Z">'
                '<Description>a &lt;test&gt; snapshot</Description><Hardware><CPU count="2"/></Hardware>%s%s</Snapshot>'
                % (snap_uuid[n], n.replace("&", "&amp;").replace('"', "&quot;"), storage(img),
                   "<Snapshots>%s</Snapshots>" % inner if inner else ""))

    roots = [i for i in range(len(disks)) if disks[i].parent is None]
    cur = ' currentSnapshot="{%s}"' % snap_uuid[snaps[-1][0]] if snaps else ""
    return ('<?xml version="1.0"?>\n<!-- written by test_vdi_chain.py -->\n'
            '<VirtualBox xmlns="http://www.virtualbox.org/" version="1.19-linux">\n'
            '  <Machine uuid="{%s}" name="%s" OSType="Ubuntu_64" snapshotFolder="Snapshots"%s>\n'
            '    <MediaRegistry><HardDisks>%s</HardDisks><DVDImages/></MediaRegistry>\n'
            '    <ExtraData><ExtraDataItem name="GUI/LastWindowPosition" value="1,2,3,4"/></ExtraData>\n'
            '    %s\n    <Hardware><CPU count="2"/><Memory RAMSize="2048"/></Hardware>\n    %s\n'
            '  </Machine>\n</VirtualBox>\n'
            % (new_uuid(), name, cur, "".join(hd(i) for i in roots), snap(0), storage(current)))


snap_uuid = {}


def make_vm(root, levels, base_typ=1, bsizes=None, size=16 * MB, name="MyVM"):
    """A VM with levels-1 snapshots. Returns (images base first, vbox path)."""
    if os.path.exists(root):
        shutil.rmtree(root)
    bsizes = bsizes or [MB] * levels
    vm = os.path.join(root, name)
    base = Img(base_typ, size, bsizes[0]).fill(0.5, 0.15 if base_typ == 1 else 0)
    base.write(os.path.join(vm, name + ".vdi"))
    imgs = [base]
    for k in range(1, levels):
        d = Img(4, size, bsizes[k], imgs[-1]).fill(0.3, 0.15)
        d.write(os.path.join(vm, "Snapshots", "{%s}.vdi" % d.uuid))
        imgs.append(d)
    snaps = [("Snapshot %d" % (k + 1), imgs[k]) for k in range(levels - 1)]
    for n, _ in snaps:
        snap_uuid.setdefault(n, new_uuid())
    vbox = os.path.join(vm, name + ".vbox")
    with open(vbox, "w") as f:
        f.write(vbox_xml(name, imgs, snaps, imgs[-1]))
    return imgs, vbox


# --------------------------------------------------------------- helpers
def run(*args, ok=True, expect=None):
    p = subprocess.run([BIN] + [str(a) for a in args], capture_output=True, text=True)
    out = p.stdout + p.stderr
    good = (p.returncode == 0) == ok and (expect is None or expect in out)
    return good, out


def check(what, good, out=""):
    print(("ok    " if good else "FAIL  ") + what)
    if not good:
        failures.append(what)
        print("      " + out.strip().replace("\n", "\n      "))


def sha(paths):
    r = {}
    for p in paths:
        with open(p, "rb") as f:
            r[p] = hashlib.sha256(f.read()).hexdigest()
    return r


def raw(path, data):
    with open(path, "wb") as f:
        f.write(data)
    return path


def readf(path):
    with open(path, "rb") as f:
        return f.read()


# --------------------------------------------------------------- the tests
def chain_tests(tag, levels, base_typ=1, bsizes=None):
    root = os.path.join(WORK, tag)
    imgs, vbox = make_vm(root, levels, base_typ, bsizes)
    top = imgs[-1]
    paths = [x.path for x in imgs]
    exp = top.expected()
    check("%s: reference reader agrees with the generator" % tag, read_chain(paths[::-1]) == exp)
    r = raw(os.path.join(root, "expected.raw"), exp)
    check("%s: read through the newest image" % tag, *run("read", top.path, r))
    check("%s: read through the .vbox (current state)" % tag, *run("read", vbox, r))
    for k in range(levels - 1):
        e = raw(os.path.join(root, "snap.raw"), imgs[k].expected())
        check("%s: read snapshot %d through the .vbox" % (tag, k + 1), *run("-s", "Snapshot %d" % (k + 1), "read", vbox, e))
    before = sha(paths + [vbox])
    if levels > 1:
        m = raw(os.path.join(root, "model.raw"), imgs[0].expected())
        g, out = run("-s", "Snapshot 1", "-n", 80, "write", vbox, m, expect="writes in memory")
        check("%s: older snapshot: writes kept in memory, read back" % tag, g, out)
        check("%s: older snapshot: no file changed" % tag, sha(paths + [vbox]) == before)
        m = raw(os.path.join(root, "model.raw"), imgs[0].expected())
        g, out = run("-n", 80, "write", imgs[0].path, m, expect="writes in memory")
        check("%s: plain -hda of the base with snapshots on top: memory overlay" % tag, g, out)
        check("%s: ... and no file changed" % tag, sha(paths + [vbox]) == before)
        os.rename(vbox, vbox + ".away")
        m = raw(os.path.join(root, "model.raw"), imgs[0].expected())
        g, out = run("-n", 20, "write", imgs[0].path, m, expect="writes in memory")
        check("%s: same without a .vbox (child found by scanning)" % tag, g, out)
        check("%s: ... and no file changed" % tag, sha(paths) == {p: before[p] for p in paths})
        check("%s: read through the newest image without a .vbox" % tag, *run("read", top.path, r))
        os.rename(vbox + ".away", vbox)
    if levels > 2:
        mid = imgs[levels // 2]
        m = raw(os.path.join(root, "model.raw"), mid.expected())
        g, out = run("-n", 20, "write", mid.path, m, expect="writes in memory")
        check("%s: a middle image: memory overlay, files unchanged" % tag, g and sha(paths + [vbox]) == before, out)
    # writes to the current state: only the top image changes
    m = raw(os.path.join(root, "model.raw"), exp)
    g, out = run("-n", 60, "-r", levels, "write", vbox, m, expect="writes to the file")
    check("%s: current state: writes (copy on write into the newest image)" % tag, g, out)
    after = sha(paths + [vbox])
    check("%s: parents byte-identical after writing" % tag, all(after[p] == before[p] for p in paths[:-1] + [vbox]))
    check("%s: the newest image did change" % tag, after[top.path] != before[top.path])
    try:
        got = read_chain(paths[::-1])
        check("%s: reference reader reads the written chain as the model" % tag, got == readf(m))
    except AssertionError as e:
        check("%s: reference reader accepts the written chain" % tag, False, str(e))
    check("%s: a second run reads the written chain" % tag, *run("read", vbox, m))
    return imgs, vbox


def refusal_tests():
    root = os.path.join(WORK, "refuse")

    def vm(levels=3):
        return make_vm(root, levels)

    def patch(path, off, data):
        with open(path, "r+b") as f:
            f.seek(off)
            f.write(data)

    def expect_fail(what, args, msg):
        g, out = run(*args, ok=False, expect=msg)
        check("refused: " + what, g, out)

    imgs, vbox = vm()
    patch(imgs[1].path, 0x198, new_uuid().bytes_le)      # the middle image changed after the snapshot
    expect_fail("parent changed since the snapshot (uuidParentModify)", ["open", vbox], "has been changed since")
    expect_fail("... also without the .vbox", ["open", imgs[2].path], "has been changed since")

    imgs, vbox = vm()
    os.remove(imgs[0].path)
    expect_fail("missing parent", ["open", imgs[2].path], "was not found")
    g, out = run("open", vbox, ok=False, expect="Pass the VM's .vbox")
    check("refused: missing parent through the .vbox, with advice", g, out)

    imgs, vbox = vm()
    with open(imgs[0].path, "r+b") as f:
        f.truncate(400)
    expect_fail("truncated base image header", ["open", vbox], "was not found")
    os.rename(vbox, vbox + ".away")
    expect_fail("truncated base image header, no .vbox", ["open", imgs[2].path], "was not found")
    os.rename(vbox + ".away", vbox)

    imgs, vbox = vm()
    with open(imgs[2].path, "r+b") as f:
        f.truncate(0x210)
    expect_fail("truncated block map", ["open", vbox], "block map runs past")

    imgs, vbox = vm()
    v = read_vdi(imgs[1].path)
    used = [i for i, e in enumerate(v["map"]) if e < ZERO]
    patch(imgs[1].path, 0x200 + 4 * used[0], struct.pack("<I", 5000))
    expect_fail("block map entry past the data", ["open", vbox], "damaged VDI block map")
    imgs, vbox = vm()
    v = read_vdi(imgs[1].path)
    used = [i for i, e in enumerate(v["map"]) if e < ZERO]
    patch(imgs[1].path, 0x200 + 4 * used[1], struct.pack("<I", v["map"][used[0]]))
    expect_fail("block map with a data block used twice", ["open", vbox], "damaged VDI block map")

    imgs, vbox = vm()
    patch(imgs[1].path, 0x178, struct.pack("<I", 0))
    expect_fail("block size 0", ["open", vbox], "damaged VDI header")
    os.rename(vbox, vbox + ".away")
    expect_fail("block size 0, no .vbox: the skipped file is named", ["open", imgs[2].path], "Skipped")
    os.rename(vbox + ".away", vbox)
    imgs, vbox = vm()
    patch(imgs[2].path, 0x180, struct.pack("<I", 0x7FFFFFFF))
    expect_fail("absurd block count", ["open", vbox], "exceeds a sane limit")
    imgs, vbox = vm()
    patch(imgs[2].path, 0x48, struct.pack("<I", 0x100))
    expect_fail("differencing header without UUIDs", ["open", imgs[2].path], "without parent UUIDs")
    imgs, vbox = vm()
    patch(imgs[2].path, 0x1A8, bytes(16))
    expect_fail("differencing image with no parent UUID", ["open", imgs[2].path], "no parent recorded")
    imgs, vbox = vm()
    patch(imgs[1].path, 0x154, struct.pack("<I", 0x100))
    expect_fail("block map overlapping the header", ["open", vbox], "overlap")

    imgs, vbox = vm()
    patch(imgs[2].path, 0x170, struct.pack("<Q", 8 * MB))   # the newest image smaller than its parent
    g, out = run("open", imgs[2].path, expect="disk is smaller than its parent")
    check("a child smaller than its parent (a VM resized in VirtualBox): opened, with a note", g, out)
    e = raw(os.path.join(root, "half.raw"), imgs[2].expected()[:8 * MB])
    check("... and reads as the child's size", *run("read", imgs[2].path, e))

    # a loop: two differencing images naming each other as parent
    if os.path.exists(root):
        shutil.rmtree(root)
    a = Img(4, 4 * MB, MB)
    b = Img(4, 4 * MB, MB)
    a.link, a.pmodify, b.link, b.pmodify = b.uuid, b.modify, a.uuid, a.modify
    a.write(os.path.join(root, "VM", "a.vdi"))
    b.write(os.path.join(root, "VM", "b.vdi"))
    expect_fail("a loop of two images", ["open", a.path], "loops back")
    c = Img(4, 4 * MB, MB)
    c.link, c.pmodify = c.uuid, c.modify
    c.write(os.path.join(root, "VM", "c.vdi"))
    expect_fail("an image that is its own parent", ["open", c.path], "loops back")

    # 64 images is the limit; 65 is refused
    for n, ok in ((64, True), (65, False)):
        if os.path.exists(root):
            shutil.rmtree(root)
        chain = [Img(1, 64 * 1024, 4096).fill(0.3, 0.1)]
        chain[0].write(os.path.join(root, "VM", "base.vdi"))
        for k in range(n - 1):
            chain.append(Img(4, 64 * 1024, 4096, chain[-1]).fill(0.1, 0.05))
            chain[-1].write(os.path.join(root, "VM", "Snapshots", "%03d.vdi" % k))
        if ok:
            r = raw(os.path.join(root, "e.raw"), chain[-1].expected())
            check("a chain of 64 images reads correctly", *run("read", chain[-1].path, r))
        else:
            expect_fail("a chain of 65 images", ["open", chain[-1].path], "more than 64 images")

    # copies of the base: ambiguous without the .vbox, the .vbox decides
    imgs, vbox = vm()
    shutil.copy(imgs[0].path, os.path.join(os.path.dirname(imgs[0].path), "copy-of-base.vdi"))
    os.rename(vbox, vbox + ".away")
    expect_fail("two files with the parent's UUID and no .vbox", ["open", imgs[2].path], "several files claim")
    os.rename(vbox + ".away", vbox)
    check("... the .vbox's registry picks the right one", *run("open", imgs[2].path))

    # .vbox files
    imgs, vbox = vm()
    expect_fail("unknown snapshot name, with a list", ["-s", "nope", "open", vbox], '"Snapshot 2"')
    expect_fail("-vbox-snapshot with a .vdi", ["-s", "Snapshot 1", "open", imgs[2].path], "needs the VM's .vbox")
    text = readf(vbox).decode()
    for what, bad, msg in (
            ("unterminated element", text[:text.index("</Machine>")], "unterminated element"),
            ("cut inside a tag", text[:text.index("<Hardware>") + 4], "unterminated tag"),
            ("mismatched end tag", text.replace("</MediaRegistry>", "</MediaRegistri>"), "does not match"),
            ("no <Machine>", text.replace("<Machine ", "<Machina ").replace("</Machine>", "</Machina>"), "not a VirtualBox machine"),
            ("bad uuid", text.replace('<HardDisk uuid="{', '<HardDisk uuid="{x', 1), "valid uuid"),
            ("bad entity", text.replace('location="', 'location="&bogus;', 1), "cannot be read"),
            ("NUL character", text.replace('location="', 'location="\0', 1), "cannot be read"),
            ("deep nesting", text.replace("<ExtraData>", "<a>" * 300 + "</a>" * 300 + "<ExtraData>"), "nested too deeply")):
        with open(vbox, "w") as f:
            f.write(bad)
        expect_fail(".vbox with " + what, ["open", vbox], msg)
        g, out = run("open", imgs[2].path, expect="ignoring")
        check("... an auto-found broken .vbox is ignored, the scan finds the chain", g, out)
    with open(vbox, "w") as f:
        f.write(text.replace('location="MyVM.vdi"', 'location="elsewhere/MyVM.vdi"'))
    g, out = run("open", vbox, expect="looking for the image in the folders")
    check("a registry location that is wrong: found by scanning, with a note", g, out)

    # two snapshots with the same name: refused by name, accepted by UUID
    imgs, vbox = vm()
    text = readf(vbox).decode().replace('name="Snapshot 2"', 'name="Snapshot 1"')
    with open(vbox, "w") as f:
        f.write(text)
    expect_fail("two snapshots of the same name", ["-s", "Snapshot 1", "open", vbox], "UUID of the one")
    e = raw(os.path.join(root, "e.raw"), imgs[1].expected())
    check("... picked by UUID instead", *run("-s", str(snap_uuid["Snapshot 2"]), "read", vbox, e))


def entity_names():
    """Snapshot names with XML entities and non-ASCII text."""
    root = os.path.join(WORK, "names")
    imgs, vbox = make_vm(root, 2)
    text = readf(vbox).decode().replace('name="Snapshot 1"', 'name="Before &quot;update&quot; &amp; &#xE4;"')
    with open(vbox, "w") as f:
        f.write(text)
    e = raw(os.path.join(root, "e.raw"), imgs[0].expected())
    check("snapshot name with entities and a character reference", *run("-s", 'Before "update" & \u00e4', "read", vbox, e))


def global_registry_tests():
    """The disks only in VirtualBox's global VirtualBox.xml, as VirtualBox
    keeps them for a VM with linked clones: the .vbox has an empty media
    registry. One image also has a child from another VM (a linked clone)."""
    root = os.path.join(WORK, "global")
    imgs, vbox = make_vm(root, 4)
    paths = [x.path for x in imgs]
    text = readf(vbox).decode()
    a = text.index("<HardDisks>") + len("<HardDisks>")
    b = text.index("</HardDisks>")
    reg = text[a:b]
    folder = os.path.dirname(vbox)
    for x in imgs:   # absolute, forward slashes, as VirtualBox writes them
        reg = reg.replace('location="%s"' % os.path.relpath(x.path, folder), 'location="%s"' % os.path.abspath(x.path))
    clone = Img(4, imgs[1].size, MB, imgs[1]).fill(0.1, 0)
    clone.write(os.path.join(root, "Clone", "Snapshots", "{%s}.vdi" % clone.uuid))
    reg = reg.replace('<HardDisk uuid="{%s}"' % imgs[2].uuid,
                      '<HardDisk uuid="{%s}" location="%s" format="VDI"/><HardDisk uuid="{%s}"' % (clone.uuid, os.path.abspath(clone.path), imgs[2].uuid))
    with open(vbox, "w") as f:
        f.write(text[:a] + text[b:])
    home = os.path.abspath(os.path.join(root, "vboxhome"))
    os.makedirs(home)
    with open(os.path.join(home, "VirtualBox.xml"), "w") as f:
        f.write('<?xml version="1.0"?>\n<VirtualBox xmlns="http://www.virtualbox.org/" version="1.12-windows">\n'
                '  <Global><MachineRegistry><MachineEntry uuid="{%s}" src="%s"/></MachineRegistry>\n'
                '    <MediaRegistry><HardDisks>%s</HardDisks><DVDImages/></MediaRegistry></Global>\n</VirtualBox>\n'
                % (new_uuid(), vbox, reg))
    old = os.environ.get("VBOX_USER_HOME")
    os.environ["VBOX_USER_HOME"] = home
    try:
        r = raw(os.path.join(root, "expected.raw"), imgs[-1].expected())
        check("global registry: read the current state through the .vbox", *run("read", vbox, r))
        e = raw(os.path.join(root, "snap.raw"), imgs[1].expected())
        check("global registry: read snapshot 2 through the .vbox", *run("-s", "Snapshot 2", "read", vbox, e))
        before = sha(paths + [vbox, clone.path])
        m = raw(os.path.join(root, "model.raw"), imgs[1].expected())
        g, out = run("-n", 20, "write", imgs[1].path, m, expect="writes in memory")
        check("global registry: an image with a linked clone on top: memory overlay", g, out)
        check("global registry: ... and no file changed", sha(paths + [vbox, clone.path]) == before)
        m = raw(os.path.join(root, "model.raw"), imgs[-1].expected())
        g, out = run("-n", 40, "write", vbox, m, expect="writes to the file")
        after = sha(paths + [vbox, clone.path])
        check("global registry: current state writes only the newest image", g and
              all(after[p] == before[p] for p in paths[:-1] + [vbox, clone.path]) and after[paths[-1]] != before[paths[-1]], out)
        os.environ["VBOX_USER_HOME"] = os.path.join(root, "nowhere")
        g, out = run("read", vbox, r, ok=False, expect="nor VirtualBox's")
        check("global registry missing: refused with a message naming both", g, out)
    finally:
        if old is None:
            os.environ.pop("VBOX_USER_HOME", None)
        else:
            os.environ["VBOX_USER_HOME"] = old


def confinement_tests():
    """SECURITY.md AUD-03, AUD-20: where a .vbox file may send vslop."""
    root = os.path.join(WORK, "confine")
    # a .vbox given as the disk whose current (written) image is outside its folder
    imgs, vbox = make_vm(root, 1)
    out_dir = os.path.join(root, "elsewhere")
    os.makedirs(out_dir)
    moved = os.path.join(out_dir, "X.vdi")
    os.rename(imgs[0].path, moved)
    text = readf(vbox).decode()
    with open(vbox, "w") as f:
        f.write(text.replace('location="MyVM.vdi"', 'location="%s"' % os.path.abspath(moved)))
    g, out = run("open", vbox, ok=False, expect="outside the .vbox file's folder")
    check("a .vbox whose written disk is outside its folder: refused, with advice", g, out)
    check("... the same disk named directly opens", *run("open", moved))
    # an absolute location that is inside the folder: fine
    os.rename(moved, imgs[0].path)
    with open(vbox, "w") as f:
        f.write(text.replace('location="MyVM.vdi"', 'location="%s"' % os.path.abspath(imgs[0].path)))
    check("a .vbox naming its disk by an absolute path inside its folder opens", *run("open", vbox))
    # a link in the folder to a disk outside: refused as well
    os.rename(imgs[0].path, moved)
    os.symlink(os.path.abspath(moved), imgs[0].path)
    with open(vbox, "w") as f:
        f.write(text)
    g, out = run("open", vbox, ok=False, expect="outside the .vbox file's folder")
    check("a .vbox whose disk is a link out of its folder: refused", g, out)

    # the base (a parent, read only) on another drive, as VirtualBox allows
    imgs, vbox = make_vm(root, 3)
    os.makedirs(out_dir)
    base = os.path.join(out_dir, "base.vdi")
    os.rename(imgs[0].path, base)
    text = readf(vbox).decode()
    with open(vbox, "w") as f:
        f.write(text.replace('location="MyVM.vdi"', 'location="%s"' % os.path.abspath(base)))
    imgs[0].path = base
    r = raw(os.path.join(root, "e.raw"), imgs[-1].expected())
    check("a .vbox given as the disk: a parent outside its folder is followed (read only)", *run("read", vbox, r))
    g, out = run("open", imgs[-1].path, ok=False, expect="not following it")
    check("a .vbox found next to an image: its location outside its folder is not followed", g, out)

    # AUD-20: the .vbox files read while looking for the VM's are capped in bytes
    imgs, vbox = make_vm(root, 2)
    os.rename(vbox, vbox + ".away")
    vmdir = os.path.dirname(vbox)
    for k in range(6):
        with open(os.path.join(vmdir, "big%d.vbox" % k), "wb") as f:
            f.truncate(15 << 20)   # sparse: nothing really read past the cap
    g, out = run("open", imgs[-1].path, expect="of .vbox files near the image")
    check("many large .vbox files near an image: the search stops at its byte cap (the scan still finds the chain)", g, out)


def moved_folder_tests():
    """A VM folder moved (or copied to another drive) whose .vbox, or
    VirtualBox.xml, still names the images by their old absolute paths:
    each is found by its file name in the .vbox's folder or its Snapshots
    folder, and used only when its header's UUID is the registry's."""
    root = os.path.join(WORK, "moved")

    def absolute_vm(levels=3):
        imgs, vbox = make_vm(os.path.join(root, "old"), levels)
        text = readf(vbox).decode()
        folder = os.path.dirname(vbox)
        for x in imgs:   # absolute, as VirtualBox writes them
            text = text.replace('location="%s"' % os.path.relpath(x.path, folder), 'location="%s"' % os.path.abspath(x.path))
        with open(vbox, "w") as f:
            f.write(text)
        return imgs, vbox

    def move(imgs, vbox, to):
        old = os.path.dirname(vbox)
        if os.path.exists(to):
            shutil.rmtree(to)
        os.makedirs(os.path.dirname(to), exist_ok=True)
        os.rename(old, to)
        shutil.rmtree(os.path.join(root, "old"), ignore_errors=True)
        for x in imgs:
            x.path = os.path.join(to, os.path.relpath(x.path, old))
        return os.path.join(to, os.path.basename(vbox))

    imgs, vbox = absolute_vm()
    vbox = move(imgs, vbox, os.path.join(root, "drive2", "VMs", "MyVM"))
    r = raw(os.path.join(root, "e.raw"), imgs[-1].expected())
    g, out = run("read", vbox, r, expect="the VM's folder has moved")
    check("moved folder: the .vbox's absolute paths found again in its folder (by UUID)", g, out)
    e = raw(os.path.join(root, "s.raw"), imgs[1].expected())
    check("moved folder: an older snapshot read too", *run("-s", "Snapshot 2", "read", vbox, e))
    before = sha([x.path for x in imgs])
    m = raw(os.path.join(root, "m.raw"), imgs[-1].expected())
    g, out = run("-n", 30, "write", vbox, m, expect="writes to the file")
    after = sha([x.path for x in imgs])
    check("moved folder: writes go to the moved newest image, its parents unchanged",
          g and all(after[x.path] == before[x.path] for x in imgs[:-1]) and after[imgs[-1].path] != before[imgs[-1].path], out)

    # a file of the same name but another image: not taken
    imgs, vbox = absolute_vm()
    vbox = move(imgs, vbox, os.path.join(root, "drive2", "VMs", "MyVM"))
    other = Img(4, imgs[-1].size, MB, imgs[-2]).fill(0.1, 0)
    other.write(imgs[-1].path)
    g, out = run("open", vbox, ok=False)
    check("moved folder: a file with the name but another UUID is not used", g and "has moved" not in out, out)

    # a link in the moved folder to an image outside it: not taken
    imgs, vbox = absolute_vm(1)
    vbox = move(imgs, vbox, os.path.join(root, "drive2", "VMs", "MyVM"))
    outside = os.path.join(root, "drive2", "outside.vdi")
    os.rename(imgs[0].path, outside)
    os.symlink(os.path.abspath(outside), imgs[0].path)
    g, out = run("open", vbox, ok=False)
    check("moved folder: a link out of the folder is not followed", g and "has moved" not in out, out)

    # the registry only in VirtualBox.xml (absolute paths), the folder moved
    imgs, vbox = absolute_vm()
    text = readf(vbox).decode()
    a = text.index("<HardDisks>") + len("<HardDisks>")
    b = text.index("</HardDisks>")
    reg = text[a:b]
    with open(vbox, "w") as f:
        f.write(text[:a] + text[b:])
    home = os.path.abspath(os.path.join(root, "vboxhome"))
    os.makedirs(home, exist_ok=True)
    with open(os.path.join(home, "VirtualBox.xml"), "w") as f:
        f.write('<?xml version="1.0"?>\n<VirtualBox xmlns="http://www.virtualbox.org/" version="1.12-windows">\n'
                '  <Global><MediaRegistry><HardDisks>%s</HardDisks></MediaRegistry></Global>\n</VirtualBox>\n' % reg)
    vbox = move(imgs, vbox, os.path.join(root, "drive3", "MyVM"))
    old = os.environ.get("VBOX_USER_HOME")
    os.environ["VBOX_USER_HOME"] = home
    try:
        r = raw(os.path.join(root, "g.raw"), imgs[-1].expected())
        g, out = run("read", vbox, r, expect="the VM's folder has moved")
        check("moved folder: VirtualBox.xml's absolute paths found again in the .vbox's folder", g, out)
    finally:
        os.environ["VBOX_USER_HOME"] = old


def main():
    os.makedirs(WORK, exist_ok=True)
    os.environ["VBOX_USER_HOME"] = os.path.join(WORK, "no-vbox-home")   # never the user's own VirtualBox.xml
    for levels in (1, 2, 3, 4):
        chain_tests("chain%d" % levels, levels)
    chain_tests("fixed-base", 3, base_typ=2)
    chain_tests("mixed-blocks", 3, bsizes=[64 * 1024, MB, 256 * 1024])
    refusal_tests()
    entity_names()
    global_registry_tests()
    confinement_tests()
    moved_folder_tests()
    if failures:
        print("FAIL: %d VDI chain check(s): %s" % (len(failures), "; ".join(failures)))
        sys.exit(1)


main()
