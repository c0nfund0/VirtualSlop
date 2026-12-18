#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Client for vslop's control port (vslop -control PORT). Standard library only.

  vslop_ctl.py HOST:PORT TOKEN COMMAND [ARGS...]   one command
  vslop_ctl.py HOST:PORT TOKEN -                   commands from stdin, one per line

HOST:PORT is where the controlled vslop listens; from inside another vslop
guest with -net user, the host's 127.0.0.1 is 10.0.2.2. TOKEN is the one
vslop printed at start ("control: listening on ..., token ..."); "env" reads
it from $VSLOP_TOKEN instead, which keeps it off the command line.

Commands are vslop's (run "help"), sent as given, plus local forms:
  screen FILE.png | FILE.ppm    save the display to FILE
  gdb-proxy [ADDR:]LOCALPORT    for stock gdb: listen on LOCALPORT (127.0.0.1
                                unless ADDR), and for each gdb that connects
                                log in, send "gdb" (this stops the guest) and
                                relay; in gdb: target remote :LOCALPORT
  gdb-stdio                     the same over stdin/stdout, for
                                gdb's target remote | vslop_ctl.py ... gdb-stdio
Examples:
  vslop_ctl.py 10.0.2.2:5555 env screen shot.png
  vslop_ctl.py 10.0.2.2:5555 env keys 'dir\\r'
  vslop_ctl.py 10.0.2.2:5555 env key shift down
Exit status: 0 done, 1 vslop said ERR, 2 no connection or wrong token.

As a module: Ctl(addr, token).cmd("text") returns (kind, text, data) with
kind "OK", "ERR" or "DATA" (data: the bytes).

Text goes over the wire as UTF-8 both ways (vslop's keys and clipboard take
UTF-8); bytes that are not (from a command line in another encoding) are
sent as they are.
"""
import os
import select
import socket
import sys
import threading


class CtlError(Exception):
    pass


def wire(text):
    """A command line as vslop takes it: UTF-8. (Not latin-1: that sent
    a-umlaut as the single byte E4, which vslop's clipboard refused as not
    UTF-8 and its keys typed as something else.) surrogateescape gives back
    the raw bytes of a non-UTF-8 command-line argument."""
    return text.encode("utf-8", "surrogateescape")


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
        try:
            kind, text, _ = self.cmd(token)
        except (CtlError, OSError):
            self.s.close()
            raise
        if kind != "OK":
            self.s.close()
            raise CtlError("not accepted: wrong token? (%s %s)" % (kind, text))

    def cmd(self, line):
        if "\n" in line or "\r" in line:
            raise CtlError("one command per line")
        self.s.sendall(wire(line) + b"\n")
        raw = self.f.readline()
        if not raw:
            raise CtlError("vslop closed the connection")
        head = raw.rstrip(b"\r\n").decode("utf-8", "replace")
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


def gdb_connect(addr, token, timeout=30):
    """Log in, send "gdb"; returns the socket, now speaking GDB's protocol."""
    host, sep, port = addr.rpartition(":")
    if not sep or not port.isdigit():
        raise CtlError("address must be HOST:PORT, not %r" % addr)
    try:
        s = socket.create_connection((host or "127.0.0.1", int(port)), timeout=timeout)
    except OSError as e:
        raise CtlError("cannot connect to %s: %s" % (addr, e))

    def line():   # byte by byte: nothing after the line may be read here
        b = b""
        while not b.endswith(b"\n"):
            c = s.recv(1)
            if not c:
                raise CtlError("vslop closed the connection")
            b += c
        return b.decode("utf-8", "replace").rstrip("\r\n")

    s.sendall(wire(token) + b"\n")
    r = line()
    if not r.startswith("OK"):
        raise CtlError("not accepted: wrong token? (%s)" % r)
    s.sendall(b"gdb\n")
    r = line()
    if not r.startswith("OK gdb"):
        raise CtlError(r)
    s.settimeout(None)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    return s, r


def relay(a, b):
    """Copy between two sockets until either side closes."""
    try:
        while True:
            r, _, _ = select.select([a, b], [], [])
            for s in r:
                d = s.recv(65536)
                if not d:
                    return
                (b if s is a else a).sendall(d)
    except OSError:
        pass
    finally:
        for s in (a, b):
            try:
                s.close()
            except OSError:
                pass


def gdb_proxy(addr, token, local):
    host, sep, port = local.rpartition(":")
    if not port.isdigit() or not 0 < int(port) < 65536:
        raise CtlError("gdb-proxy wants [ADDR:]PORT, not %r" % local)
    ls = socket.socket()
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        ls.bind((host or "127.0.0.1", int(port)))
    except OSError as e:
        raise CtlError("cannot listen on %s: %s" % (local, e))
    ls.listen(1)
    print("gdb-proxy: listening on %s:%s for gdb (target remote %s:%s); Ctrl-C ends"
          % (host or "127.0.0.1", port, host or "", port), flush=True)
    while True:
        g, peer = ls.accept()
        try:
            v, hello = gdb_connect(addr, token)
        except CtlError as e:
            print("gdb-proxy: %s" % e, file=sys.stderr, flush=True)
            g.close()
            continue
        g.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        print("gdb-proxy: gdb from %s:%d; vslop: %s" % (peer[0], peer[1], hello), flush=True)
        relay(g, v)
        print("gdb-proxy: session ended; the guest runs on", flush=True)


def gdb_stdio(addr, token):
    v, _ = gdb_connect(addr, token)
    inp, out = sys.stdin.buffer, sys.stdout.buffer

    def up():
        try:
            while True:
                d = inp.read1(65536) if hasattr(inp, "read1") else os.read(inp.fileno(), 65536)
                if not d:
                    break
                v.sendall(d)
        except OSError:
            pass
        try:
            v.shutdown(socket.SHUT_WR)
        except OSError:
            pass

    threading.Thread(target=up, daemon=True).start()
    while True:
        d = v.recv(65536)
        if not d:
            break
        out.write(d)
        out.flush()
    return 0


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
            if hasattr(out, "buffer"):    # the bytes as vslop sent them (UTF-8), whatever the console's encoding
                out.flush()
                out.buffer.write(data)
                out.buffer.flush()
            else:
                out.write(data.decode("utf-8", "replace"))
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
        if words[0] == "gdb-proxy" and len(words) == 2:
            gdb_proxy(addr, token, words[1])
        if words == ["gdb-stdio"]:
            return gdb_stdio(addr, token)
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
    try:
        sys.exit(main(sys.argv))
    except KeyboardInterrupt:
        sys.exit(0)
