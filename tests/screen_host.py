#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The host's end of the fast view for tests/test_screen_wine.sh: takes the
guest program's stream on 127.0.0.1 (VSLOP_FV_TCP), checks every message as
vslop does, and prints what a test wants to know: frames, the longest time
between two frames, HELLOs, capture changes, and where the pictures came
from (the stand-in duplication's have red 0xD0).

usage: screen_host.py PORTFILE SECONDS [STALL_AT STALL_MS]
FV_INPUT=N: after 3 s, N relative mouse moves at once with a click in the
middle, then a mark; "ack_ms" is when the guest had replayed them all.
"""
import json
import os
import socket
import struct
import sys
import threading
import time

portfile, seconds = sys.argv[1], float(sys.argv[2])
stall_at, stall_ms = (float(sys.argv[3]), float(sys.argv[4])) if len(sys.argv) > 4 else (None, 0)
ls = socket.socket()
ls.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
ls.bind(("127.0.0.1", 0))
ls.listen(1)
ls.settimeout(60)
with open(portfile + ".new", "w") as f:
    f.write(str(ls.getsockname()[1]))
os.replace(portfile + ".new", portfile)
s, _ = ls.accept()
s.settimeout(10)


def get(n):
    b = bytearray()
    while len(b) < n:
        c = s.recv(min(1 << 20, n - len(b)))
        if not c:
            raise EOFError
        b += c
    return bytes(b)


r = dict(frames=0, gdi=0, dup=0, hellos=0, caps=[], gap_ms=0, gap_at=0, switches=[], first_ms=None, bad=[], stats=[],
         bits={}, order=0)
r["ack_ms"] = None
moves, marked = int(os.environ.get("FV_INPUT", "0")), [None]


def burst():
    time.sleep(3)
    msg = lambda typ, b: struct.pack("<III", 0x31465356, typ, len(b)) + b
    move = lambda buttons: msg(14, struct.pack("<iiIi", 1, 0, buttons, 0))
    marked[0] = time.monotonic()
    s.sendall(move(0) * (moves // 2) + move(1) * 50 + move(0) * (moves // 2) + msg(13, struct.pack("<IIQ", 77, 0, 0)))


if moves:
    threading.Thread(target=burst, daemon=True).start()
size = None
t0 = last = time.monotonic()
src, colour = None, None
try:
    while time.monotonic() - t0 < seconds:
        magic, typ, n = struct.unpack("<III", get(12))
        if magic != 0x31465356 or n > 7680 * 4320 * 4 + 65536:
            r["bad"].append("header %x type %d len %d" % (magic, typ, n))
            break
        b = get(n)
        now = time.monotonic()
        if typ == 1:
            w, h, cap, hz, _ = struct.unpack("<IIIIQ", b)
            size = (w, h)
            r["hellos"] += 1
        elif typ in (2, 8):
            bpp = 4 if typ == 2 else 3
            _, _, seq, acc, nr, _ = struct.unpack("<QQIIII", b[:32])
            o = 32
            px = end = b"\0\0\0"
            for _ in range(nr):
                x, y, rw, rh = struct.unpack("<iiii", b[o:o + 16])
                o += 16
                if not size or x < 0 or y < 0 or rw <= 0 or rh <= 0 or x + rw > size[0] or y + rh > size[1]:
                    r["bad"].append("rectangle %r of %r" % ((x, y, rw, rh), size))
                last_px = o + bpp * (rw * rh - 1)
                px, end = b[o:o + 3], b[last_px:last_px + 3]
                o += rw * rh * bpp
            if o != n:
                r["bad"].append("frame length %d, not %d" % (n, o))
            new = "dup" if px[2] == 0xD0 else "gdi"
            if new == "dup":
                if px != end:
                    r["bad"].append("a torn picture")
                if src == "dup" and (px[0] - colour) % 256 > 128:
                    r["order"] += 1
                colour = px[0]
            if new != src:
                r["switches"].append([round(now - t0, 2), new])
                src = new
            if r["frames"]:
                if (now - last) * 1000 > r["gap_ms"]:
                    r["gap_ms"], r["gap_at"] = round((now - last) * 1000), round(now - t0, 2)
            else:
                r["first_ms"] = round((now - t0) * 1000)
            last = now
            r["frames"] += 1
            r[new] += 1
            r["bits"][str(bpp * 8)] = r["bits"].get(str(bpp * 8), 0) + 1
            if stall_at is not None and now - t0 > stall_at:
                time.sleep(stall_ms / 1000)
                stall_at = None
                last = time.monotonic()
        elif typ == 7 and struct.unpack("<I", b[:4])[0] == 77:
            r["ack_ms"] = round((now - marked[0]) * 1000)
        elif typ == 16:
            r["caps"].append(struct.unpack("<I", b[:4])[0])
        elif typ == 6:
            r["stats"].append(b.decode("ascii", "replace"))
except (EOFError, OSError) as e:
    r["bad"].append("connection: %r" % (e,))
print(json.dumps(r))
