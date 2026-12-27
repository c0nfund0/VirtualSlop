#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Write the seed corpora of the appliance fuzz targets (tests/fuzz/corpus/
inflate, ovf, img, ova) with tests/make_ova.py's writers: small, valid
inputs of each kind for the fuzzer to mutate. None is a known crash.

  python3 -I tests/fuzz/make_ova_seeds.py
"""
import gzip
import os
import sys
import tempfile
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import make_ova  # noqa: E402  (tests/make_ova.py)


def put(target, name, data):
    d = os.path.join(HERE, "corpus", target)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, name), "wb") as f:
        f.write(data)


def make(argv):
    """tests/make_ova.py with these arguments, in this process (its small grains)"""
    old = sys.argv
    sys.argv = ["make_ova.py"] + argv
    try:
        make_ova.main()
    finally:
        sys.argv = old


def main():
    make_ova.GRAIN = 8   # 4 KB grains (the smallest vslop reads): small seeds
    text = b"VirtualSlop imports appliances. " * 40 + bytes(range(256))
    # inflate: u8 mode (wrap | bound << 2), then the stream
    put("inflate", "zlib", bytes([1 | 4 << 2]) + zlib.compress(text, 9))
    put("inflate", "gzip-two-members", bytes([2 | 4 << 2]) + gzip.compress(text[:500]) + gzip.compress(text[500:]))
    put("inflate", "raw-stored", bytes([0 | 4 << 2]) + zlib.compress(text, 0)[2:-4])
    put("inflate", "raw-fixed", bytes([0 | 4 << 2]) + zlib.compress(b"abcabcabcabc" * 30, 1)[2:-4])
    # img: u8 cfg (bit 0 raw allowed; bound (cfg >> 1) + 1 MB), then the image
    data = bytearray(70000)
    data[:512] = bytes(range(256)) * 2
    data[66000:66100] = b"x" * 100
    zero = bytes(1 << 20)
    put("img", "vmdk-stream", bytes([4 << 1]) + make_ova.vmdk_stream(bytes(data)))
    put("img", "vmdk-sparse", bytes([4 << 1]) + make_ova.vmdk_sparse(bytes(data[:512])))
    put("img", "vhd-fixed", bytes([4 << 1]) + make_ova.vhd_fixed(bytes(data[:4096])))
    put("img", "vhd-dynamic-empty", bytes([4 << 1]) + make_ova.vhd_dynamic(zero * 4))
    put("img", "vdi-empty", bytes([4 << 1]) + make_ova.vdi_image(zero * 2)[:1024])   # no blocks: the header and map only
    desc = make_ova.vmdk_descriptor(4096, "monolithicFlat", 'RW 2048 FLAT "a-flat.vmdk" 0\nRW 2048 ZERO')
    put("img", "vmdk-descriptor", bytes([4 << 1]) + desc)
    put("img", "raw", bytes([1 | 4 << 1]) + bytes(data[:2048]))
    # ovf and ova: VirtualBox's and VMware's style
    with tempfile.TemporaryDirectory() as t:
        raw = os.path.join(t, "r.img")
        with open(raw, "wb") as f:
            f.write(bytes(data[:4096]))
        make([os.path.join(t, "vbox.ova"), "--disk", raw, "--efi", "--tpm", "--usb", "--sound", "--cdrom", "--nics", "2"])
        make([os.path.join(t, "vmw.ova"), "--disk", raw, "--style", "vmware", "--os", "windows11_64Guest", "--cim", "103",
              "--efi", "--secure-boot", "--controller", "nvme", "--mf", "sha1", "--tar-format", "gnu"])
        make([os.path.join(t, "pax.ova"), "--disk", raw, "--tar-format", "pax", "--gzip", "--chunk", "4096", "--mf", "sha512"])
        make([os.path.join(t, "o.ovf"), "--disk", raw, "--style", "vmware", "--controller", "scsi"])
        for n in ("vbox", "vmw", "pax"):
            with open(os.path.join(t, n + ".ova"), "rb") as f:
                put("ova", n, b"\x01" + f.read())
        with open(os.path.join(t, "o.ovf"), "rb") as f:
            put("ovf", "vmware-scsi", f.read())
        with open(os.path.join(t, "o.mf"), "rb") as f:
            put("ova", "manifest", b"\x00" + f.read())
        import tarfile
        with tarfile.open(os.path.join(t, "vbox.ova")) as tf:
            put("ovf", "virtualbox", tf.extractfile("vbox.ovf").read())
    return 0


if __name__ == "__main__":
    sys.exit(main())
