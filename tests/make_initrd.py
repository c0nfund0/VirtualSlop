#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build a tiny Linux initramfs around a static BusyBox, for vslop -kernel tests.

    python3 tests/make_initrd.py build/initrd.gz [path/to/busybox] [NAME=FILE ...]

The result boots to a shell on the serial console. It is written as a cpio
archive by hand so that the /dev/console device node can be included without
being root. BusyBox must be statically linked (Debian/Ubuntu: busybox-static).
NAME=FILE arguments add files, e.g. lib/modules/usbcore.ko=path/to/usbcore.ko
(their directories are created; executable files stay executable).
"""
import gzip, os, shutil, sys

INIT = b"""#!/bin/sh
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t devtmpfs dev /dev 2>/dev/null
echo
echo "vslop: Linux userspace is up"
uname -srm
exec setsid cttyhack sh
"""

def entry(name, mode, data=b"", rdev=(0, 0), ino=[1]):
    ino[0] += 1
    n = name.encode() + b"\0"
    h = b"070701" + b"".join(b"%08X" % v for v in (
        ino[0], mode, 0, 0, 1, 0, len(data), 0, 0, rdev[0], rdev[1], len(n), 0))
    out = h + n
    out += b"\0" * (-len(out) % 4)
    out += data + b"\0" * (-len(data) % 4)
    return out

def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    bb = sys.argv[2] if len(sys.argv) > 2 else shutil.which("busybox")
    if not bb:
        sys.exit("no busybox found; pass its path")
    data = open(bb, "rb").read()
    if b"statically linked" not in os.popen("file -L '%s'" % bb).read().encode():
        sys.exit("%s is not statically linked" % bb)
    a = b""
    for d in ("bin", "dev", "proc", "sys", "tmp"):
        a += entry(d, 0o040755)
    a += entry("dev/console", 0o020600, rdev=(5, 1))
    a += entry("bin/busybox", 0o100755, data)
    a += entry("bin/sh", 0o120777, b"busybox")
    a += entry("init", 0o100755, INIT)
    dirs = set()
    for arg in sys.argv[3:]:
        name, path = arg.split("=", 1)
        parts = name.split("/")[:-1]
        for i in range(1, len(parts) + 1):
            d = "/".join(parts[:i])
            if d not in dirs and d not in ("bin", "dev", "proc", "sys", "tmp"):
                dirs.add(d)
                a += entry(d, 0o040755)
        mode = 0o100755 if os.access(path, os.X_OK) else 0o100644   # programs stay runnable
        a += entry(name, mode, open(path, "rb").read())
    a += entry("TRAILER!!!", 0)
    a += b"\0" * (-len(a) % 512)
    with gzip.open(sys.argv[1], "wb", 6) as f:
        f.write(a)
    print("wrote %s (%d bytes)" % (sys.argv[1], os.path.getsize(sys.argv[1])))

if __name__ == "__main__":
    main()
