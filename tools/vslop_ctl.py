#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Client for vslop's control port (vslop -control PORT / pipe:NAME).
Standard library only.

  vslop_ctl.py ADDRESS TOKEN COMMAND [ARGS...]   one command
  vslop_ctl.py ADDRESS TOKEN -                   commands from stdin, one per line

ADDRESS is where the controlled vslop listens:
  HOST:PORT     -control [ADDR:]PORT; from inside another vslop guest with
                -net user,host, the host's 127.0.0.1 is 10.0.2.2
  pipe:NAME     -control pipe:NAME on this machine: Windows
                \\\\.\\pipe\\vslop-NAME; elsewhere the AF_UNIX socket
                $XDG_RUNTIME_DIR/vslop-NAME (else /tmp/vslop-UID/vslop-NAME)
  unix:PATH     an AF_UNIX socket by path (-control pipe:PATH)
TOKEN is the one vslop printed at start ("control: listening on ..., token
..."), or the one given with ,token=; "env" reads it from $VSLOP_TOKEN
instead, which keeps it off the command line; "none" for a pipe started
without a token (vslop greets first; the pipe's access list is the check).

Commands are vslop's (run "help"), sent as given, plus local forms:
  screen FILE.png | FILE.ppm    save the display to FILE
  gdb-stdio                     for stock gdb, over stdin/stdout - the safe
                                default: target remote | vslop_ctl.py ... gdb-stdio
                                (logs in, sends "gdb", which stops the
                                guest, and relays)
  gdb-proxy [127.0.0.1:]LOCALPORT   the same on a local TCP port, for each gdb
                                that connects (target remote :LOCALPORT).
                                Loopback only, and unauthenticated: every
                                local program - and on a Windows host every
                                vslop guest with -net user,host (10.0.2.2) -
                                can use it. Prefer gdb-stdio
Examples:
  vslop_ctl.py 10.0.2.2:5555 env screen shot.png
  vslop_ctl.py 10.0.2.2:5555 env keys 'dir\\r'
  vslop_ctl.py pipe:myvm none key shift down
Exit status: 0 done, 1 vslop said ERR, 2 no connection or wrong token.

As a module: Ctl(addr, token).cmd("text") returns (kind, text, data) with
kind "OK", "ERR" or "DATA" (data: the bytes); connect(addr) gives the raw
Stream (also for -serial pipe:/tcp:, tools/vslop_serial.py).

Text goes over the wire as UTF-8 both ways (vslop's keys and clipboard take
UTF-8); bytes that are not (from a command line in another encoding) are
sent as they are.
"""
import ipaddress
import os
import re
import socket
import sys
import threading
import time

WINDOWS = os.name == "nt"


class CtlError(Exception):
    pass


def local_path(name):
    """pipe:NAME's NAME -> the pipe's or socket's path, as vslop makes it."""
    if WINDOWS:
        if not re.match(r"^[A-Za-z0-9_-][A-Za-z0-9._-]{0,63}$", name):
            raise CtlError("pipe:NAME: 1 to 64 of letters, digits, - _ . (not starting with .)")
        return r"\\.\pipe\vslop-" + name
    if "/" in name:
        return name
    x = os.environ.get("XDG_RUNTIME_DIR", "")
    if x.startswith("/") and os.path.isdir(x):
        try:
            st = os.stat(x)
            if st.st_uid == os.getuid() and not st.st_mode & 0o077:
                return os.path.join(x, "vslop-" + name)
        except OSError:
            pass
    return "/tmp/vslop-%d/vslop-%s" % (os.getuid(), name)


class Stream:
    """A byte stream to vslop: a TCP or AF_UNIX socket, or (Windows) a named
    pipe. recv(n) waits at most `timeout` seconds (None: for ever) and
    raises socket.timeout then; b"" once the other end closed. Reads on a
    Windows pipe poll PeekNamedPipe, so one thread may wait for input while
    another writes (synchronous pipe I/O would serialise the two)."""

    def __init__(self, sock=None, pipe=None, timeout=None):
        self.sock, self.pipe, self.timeout = sock, pipe, timeout
        self.buf = b""
        if sock is not None:
            sock.settimeout(timeout)

    def settimeout(self, t):
        self.timeout = t
        if self.sock is not None:
            self.sock.settimeout(t)

    def _pipe_avail(self):
        import ctypes
        import msvcrt
        h = msvcrt.get_osfhandle(self.pipe.fileno())
        n = ctypes.c_ulong(0)
        if not ctypes.windll.kernel32.PeekNamedPipe(ctypes.c_void_p(h), None, 0, None, ctypes.byref(n), None):
            return -1
        return n.value

    def recv(self, n):
        if self.buf:
            d, self.buf = self.buf[:n], self.buf[n:]
            return d
        return self._raw(n)

    def _raw(self, n):
        if self.sock is not None:
            try:
                return self.sock.recv(n)
            except (ConnectionResetError, ConnectionAbortedError, BrokenPipeError):
                return b""
        end = None if self.timeout is None else time.time() + self.timeout
        while True:
            k = self._pipe_avail()
            if k < 0:
                return b""
            if k:
                return self.pipe.read(min(k, n)) or b""
            if end is not None and time.time() >= end:
                raise socket.timeout("timed out")
            time.sleep(0.002)

    def sendall(self, data):
        if self.sock is not None:
            self.sock.sendall(data)
            return
        mv = memoryview(data)
        while len(mv):
            k = self.pipe.write(mv)
            if not k:
                raise OSError("pipe closed")
            mv = mv[k:]

    def readline(self):
        while b"\n" not in self.buf:
            d = self._raw(65536)
            if not d:
                d, self.buf = self.buf, b""
                return d
            self.buf += d
        i = self.buf.index(b"\n") + 1
        d, self.buf = self.buf[:i], self.buf[i:]
        return d

    def read(self, n):
        out = b""
        while len(out) < n:
            d = self.recv(n - len(out))
            if not d:
                break
            out += d
        return out

    def shutdown_wr(self):
        if self.sock is not None:
            try:
                self.sock.shutdown(socket.SHUT_WR)
            except OSError:
                pass

    def close(self):
        try:
            (self.sock if self.sock is not None else self.pipe).close()
        except OSError:
            pass


def connect(addr, timeout=60):
    """HOST:PORT, pipe:NAME or unix:PATH -> a Stream."""
    if addr.startswith("pipe:") or addr.startswith("unix:"):
        path = addr[5:] if addr.startswith("unix:") else local_path(addr[5:])
        if WINDOWS and addr.startswith("pipe:"):
            end = time.time() + (timeout or 0)
            while True:
                try:
                    return Stream(pipe=open(path, "r+b", buffering=0), timeout=timeout)
                except OSError as e:
                    # ERROR_PIPE_BUSY (231): another client is on it; wait a little
                    if getattr(e, "winerror", None) != 231 or time.time() >= end:
                        raise CtlError("cannot open %s: %s" % (path, e))
                    time.sleep(0.1)
        if not hasattr(socket, "AF_UNIX"):
            raise CtlError("no AF_UNIX sockets here")
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(timeout)
        try:
            s.connect(path)
        except OSError as e:
            s.close()
            raise CtlError("cannot connect to %s: %s" % (path, e))
        return Stream(sock=s, timeout=timeout)
    host, sep, port = addr.rpartition(":")
    if not sep or not port.isdigit():
        raise CtlError("address must be HOST:PORT, pipe:NAME or unix:PATH, not %r" % addr)
    try:
        s = socket.create_connection((host or "127.0.0.1", int(port)), timeout=timeout)
    except OSError as e:
        raise CtlError("cannot connect to %s: %s" % (addr, e))
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    return Stream(sock=s, timeout=timeout)


def login(st, token):
    """Send the token (or, token "none", take vslop's greeting). Returns the
    OK line's text; raises CtlError if refused."""
    if token != "none":
        if "\n" in token or "\r" in token:
            raise CtlError("a token is one line")
        st.sendall(wire(token) + b"\n")
    raw = st.readline()
    if not raw:
        raise CtlError("vslop closed the connection%s" % (" (wrong token?)" if token != "none" else ""))
    r = raw.decode("utf-8", "replace").rstrip("\r\n")
    if not r.startswith("OK"):
        raise CtlError("not accepted: %s%s" % ("wrong token? " if r == "ERR auth" else "", r))
    return r


def wire(text):
    """A command line as vslop takes it: UTF-8. (Not latin-1: that sent
    a-umlaut as the single byte E4, which vslop's clipboard refused as not
    UTF-8 and its keys typed as something else.) surrogateescape gives back
    the raw bytes of a non-UTF-8 command-line argument."""
    return text.encode("utf-8", "surrogateescape")


class Ctl:
    def __init__(self, addr, token, timeout=60):
        self.s = connect(addr, timeout)
        self.f = self.s                  # readline()/read() (vslop_mgrctl.py uses both)
        try:
            self.hello = login(self.s, token)
        except (CtlError, OSError) as e:
            self.s.close()
            raise CtlError(str(e))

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
    """Log in, send "gdb"; returns (Stream, its OK line), the stream now
    speaking GDB's protocol."""
    st = connect(addr, timeout)
    try:
        login(st, token)
        st.sendall(b"gdb\n")
        r = st.readline().decode("utf-8", "replace").rstrip("\r\n")
        if not r.startswith("OK gdb"):
            raise CtlError(r or "vslop closed the connection")
    except (CtlError, OSError) as e:
        st.close()
        raise CtlError(str(e))
    st.settimeout(None)
    return st, r


def _abort(x):
    """End x (a Stream or a socket) so a thread blocked reading it returns."""
    sock = x.sock if isinstance(x, Stream) else x
    try:
        if sock is not None:
            sock.shutdown(socket.SHUT_RDWR)
    except OSError:
        pass
    try:
        x.close()
    except OSError:
        pass


def relay(a, b):
    """Copy both ways between two streams (Stream or socket) until either
    side closes; one thread per direction."""
    def pump(src, dst):
        try:
            while True:
                d = src.recv(65536)
                if not d:
                    break
                dst.sendall(d)
        except OSError:
            pass
        finally:
            _abort(a)
            _abort(b)
    t = threading.Thread(target=pump, args=(b, a), daemon=True)
    t.start()
    pump(a, b)
    t.join(5)


def gdb_proxy(addr, token, local):
    host, sep, port = local.rpartition(":")
    if not port.isdigit() or not 0 < int(port) < 65536:
        raise CtlError("gdb-proxy wants [127.0.0.1:]PORT, not %r" % local)
    # AUD-12: a literal loopback IP only. A name must not pass ("127.evil.com"
    # starts with "127." but may resolve off-loopback): the tokenless relay
    # would then bind a public address.
    if host:
        try:
            la = ipaddress.ip_address(host)
        except ValueError:
            la = None
        if la is None or not la.is_loopback:
            raise CtlError("gdb-proxy listens on a literal loopback IP only (its port has no token): not %r; "
                           "use gdb-stdio, or an ssh tunnel to reach it from elsewhere" % host)
    if WINDOWS:
        print("gdb-proxy: WARNING: on a Windows host every vslop guest with -net user,host reaches this port "
              "as 10.0.2.2 and can debug (stop, read and change) the machine; prefer gdb-stdio "
              "(target remote | python vslop_ctl.py ... gdb-stdio)", file=sys.stderr, flush=True)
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
        v.shutdown_wr()

    threading.Thread(target=up, daemon=True).start()
    while True:
        try:
            d = v.recv(65536)
        except OSError:
            break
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
