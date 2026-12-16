#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Client for vslop's control port (vslop -control PORT). Standard library only.

  vslop_ctl.py HOST:PORT TOKEN COMMAND [ARGS...]   one command
  vslop_ctl.py HOST:PORT TOKEN -                   commands from stdin, one per line

HOST:PORT is where the controlled vslop listens; from inside another vslop
guest with -net user, the host's 127.0.0.1 is 10.0.2.2. TOKEN is the one
vslop printed at start ("control: listening on ..., token ..."); "env" reads
it from $VSLOP_TOKEN instead, which keeps it off the command line.

Commands are vslop's (run "help"), sent as given, plus one local form:
  screen FILE.png | FILE.ppm    save the display to FILE
Examples:
  vslop_ctl.py 10.0.2.2:5555 env screen shot.png
  vslop_ctl.py 10.0.2.2:5555 env keys 'dir\\r'
  vslop_ctl.py 10.0.2.2:5555 env key shift down
Exit status: 0 done, 1 vslop said ERR, 2 no connection or wrong token.

As a module: Ctl(addr, token).cmd("text") returns (kind, text, data) with
kind "OK", "ERR" or "DATA" (data: the bytes).
"""
import os
import socket
import sys


class CtlError(Exception):
    pass


class Ctl:
    def __init__(self, addr, token, timeout=60):
        host, sep, port = addr.rpartition(":")
        if not sep or not port.isdigit():
            raise CtlError("address must be HOST:PORT, not %r" % addr)
        try:
            self.s = socket.create_connection((host or "127.0.0.1", int(port)), timeout=timeout)
        except OSError as e:
            raise CtlError("cannot connect to %s: %s" % (addr, e))
        self.f = self.s.makefile("rb")
        kind, text, _ = self.cmd(token)
        if kind != "OK":
            raise CtlError("not accepted: wrong token? (%s %s)" % (kind, text))

    def cmd(self, line):
        if "\n" in line or "\r" in line:
            raise CtlError("one command per line")
        self.s.sendall(line.encode("latin-1") + b"\n")
        raw = self.f.readline()
        if not raw:
            raise CtlError("vslop closed the connection")
        head = raw.rstrip(b"\r\n").decode("latin-1")
        if head.startswith("DATA "):
            parts = head.split(" ", 2)
            n = int(parts[1])
            data = self.f.read(n)
            if len(data) != n:
                raise CtlError("connection closed in the middle of a reply")
            return "DATA", parts[2] if len(parts) > 2 else "", data
        kind, _, text = head.partition(" ")
        return kind, text, None

    def close(self):
        try:
            self.cmd("quit")
        except (CtlError, OSError):
            pass
        self.s.close()


def run(c, line, out=sys.stdout):
    """One command; prints the reply. Returns 0 (done) or 1 (ERR)."""
    words = line.split()
    save = None
    if len(words) == 2 and words[0] == "screen" and words[1] not in ("png", "ppm"):
        save = words[1]
        line = "screen ppm" if save.lower().endswith(".ppm") else "screen png"
    kind, text, data = c.cmd(line)
    if kind == "DATA":
        if save:
            with open(save, "wb") as f:
                f.write(data)
            print("saved %s (%s, %d bytes)" % (save, text, len(data)), file=out)
        elif text == "text":
            out.write(data.decode("latin-1"))
        elif out.isatty():
            print("%s: %d bytes of binary data; give a file name: screen FILE.png" % (text, len(data)), file=sys.stderr)
            return 1
        else:
            out.flush()
            out.buffer.write(data)
            out.buffer.flush()
        return 0
    if kind == "OK":
        print(("OK " + text).rstrip(), file=out)
        return 0
    print("%s %s" % (kind, text), file=sys.stderr)
    return 1


def main(argv):
    if len(argv) < 4:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    addr, token, words = argv[1], argv[2], argv[3:]
    if token == "env":
        token = os.environ.get("VSLOP_TOKEN", "")
    try:
        c = Ctl(addr, token)
        if words == ["-"]:
            rc = 0
            for line in sys.stdin:
                line = line.rstrip("\r\n")
                if line.strip():
                    rc |= run(c, line)
        else:
            rc = run(c, " ".join(words))
        c.close()
        return rc
    except CtlError as e:
        print("vslop_ctl: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
