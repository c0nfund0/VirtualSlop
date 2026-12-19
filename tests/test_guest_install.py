# SPDX-License-Identifier: GPL-3.0-or-later
"""A fake vslop host for tests/test_guest_install.sh: a pty whose slave
stands in for the agent's virtio-serial port. Writes the slave's path to
argv[1], then answers every HELLO the agent sends (each new session) with
the host's HELLO. Runs until killed."""
import os
import struct
import sys
import tty

m, s = os.openpty()
tty.setraw(s)                      # bytes through unchanged; s stays open, so the settings stay
path = os.ttyname(s)
with open(sys.argv[1] + ".tmp", "w") as f:
    f.write(path)
os.rename(sys.argv[1] + ".tmp", sys.argv[1])

name = b"fake vslop host"
body = struct.pack("<HHI", 1, 0, 15) + name
hello = struct.pack("<HHI", 0x5356, 1, len(body)) + body
buf = b""
while True:
    try:
        d = os.read(m, 65536)
    except OSError:                # the agent closed the slave; wait for the next one
        import time
        time.sleep(0.1)
        continue
    buf += d
    while len(buf) >= 8:
        magic, typ, n = struct.unpack("<HHI", buf[:8])
        if magic != 0x5356:
            buf = b""
            break
        if len(buf) < 8 + n:
            break
        if typ == 1:
            os.write(m, hello)
            print("hello answered", flush=True)
        buf = buf[8 + n:]
