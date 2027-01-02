#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The Linux guest agent receiving files, without a guest: the real program on
a pseudo terminal as its port, this script as the host.

    python3 tests/test_agent_recv.py AGENT FOLDER

A plain file, shortcuts and folder settings (saved with a harmless ending), a
file larger than the disk (refused before anything is written), and a plain
one again. FOLDER must not exist yet."""
import os, re, select, struct, subprocess, sys, time, tty

def number(name):
    h = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../src/ctl/agent_proto.h")).read()
    return int(re.search(r"\bAGP_%s\s*=\s*(\d+)" % name, h).group(1))

HELLO, START, DATA, END, DONE = map(number, ("HELLO", "FILE_START", "FILE_DATA", "FILE_END", "FILE_DONE"))
E_OK, E_NOSPACE = number("E_OK"), number("E_NOSPACE")
fails = checks = 0

def check(ok, what):
    global fails, checks
    checks += 1
    if not ok:
        fails += 1
        print("FAIL:", what)

def main():
    agent, folder = sys.argv[1:3]
    host, port = os.openpty()
    tty.setraw(host)
    tty.setraw(port)
    p = subprocess.Popen([agent, "--port", os.ttyname(port), "--dir", folder, "--clip", "none", "--no-power", "--no-time"],
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    buf = b""

    def send(t, body):
        m = struct.pack("<HHI", 0x5356, t, len(body)) + body
        while m:
            m = m[os.write(host, m):]

    def want(t, secs):
        """the next message of type t, None if it does not come"""
        nonlocal buf
        end = time.monotonic() + secs
        while True:
            while len(buf) >= 8:
                magic, kind, n = struct.unpack("<HHI", buf[:8])
                assert magic == 0x5356, "not a message: %r" % buf[:16]
                if len(buf) < 8 + n:
                    break
                body, buf = buf[8:8 + n], buf[8 + n:]
                if kind == t:
                    return body
            left = end - time.monotonic()
            if left <= 0 or not select.select([host], [], [], left)[0]:
                return None
            buf += os.read(host, 65536)

    def start(i, name, size):
        send(START, struct.pack("<IIQ", i, 0, size) + name.encode())

    def whole(i, name, saved):
        data = b"data of %d" % i
        start(i, name, len(data))
        send(DATA, struct.pack("<I", i) + data)
        send(END, struct.pack("<I", i))
        b = want(DONE, 10)
        check(b == struct.pack("<II", i, E_OK), "%s: answered %r" % (name, b))
        f = os.path.join(folder, saved)
        check(os.path.isfile(f) and open(f, "rb").read() == data, "%s is saved as %s: %s" % (name, saved, os.listdir(folder)))

    try:
        check(want(HELLO, 10) is not None, "the agent says hello")
        send(HELLO, struct.pack("<HHI", 3, 0, 3) + b"test")
        whole(1, "plain.txt", "plain.txt")
        whole(2, "link.url", "link.url_")
        whole(3, "a.LNK", "a.LNK_")
        whole(4, "desktop.ini", "desktop.ini_")
        longest = "x" * 196 + ".url"
        whole(5, longest, longest + "_")
        start(6, "huge", 1 << 60)
        b = want(DONE, 3)
        check(b == struct.pack("<II", 6, E_NOSPACE), "larger than the disk: answered %r" % b)
        check(not [n for n in os.listdir(folder) if n.startswith(".vslop-partial") or n.startswith("huge")], "nothing of it on the disk")
        whole(7, "after.txt", "after.txt")
    finally:
        p.terminate()
        err = p.communicate(timeout=10)[1].decode(errors="replace")
        if fails:
            print(err)
    print("%d checks, %d failed" % (checks, fails))
    return 1 if fails else 0

sys.exit(main())
