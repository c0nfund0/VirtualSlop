# SPDX-License-Identifier: GPL-3.0-or-later
"""The desktop around vslop-agent for tests/test_agent_wlclip.sh: a Wayland
compositor (its list of globals only), an X server (what clip_x11.h uses),
the vslop host on a pty, and wl-copy/wl-paste that log each start."""
import os
import socket
import struct
import subprocess
import sys
import threading
import time
import tty

AGENT, T = sys.argv[1], sys.argv[2]
COOKIE = bytes(range(100, 116))
ROOT = 0x111
UTF8, MIME = b"UTF8_STRING", b"text/plain;charset=utf-8"


running = []


def fail(why):
    for p in running:
        p.kill()
    print("FAIL:", why)
    try:
        print(open(T + "/log").read())
    except OSError:
        pass
    sys.stdout.flush()
    os._exit(1)                       # from any thread


def until(what, f, secs=5.0):
    t0 = time.monotonic()
    while not f():
        if time.monotonic() - t0 > secs:
            fail(what)
        time.sleep(0.01)
    return time.monotonic() - t0


def exactly(c, n):
    b = b""
    while len(b) < n:
        d = c.recv(n - len(b))
        if not d:
            raise OSError("closed")
        b += d
    return b


class Compositor:
    def __init__(self, path, names):
        self.names = names
        self.l = socket.socket(socket.AF_UNIX)
        self.l.bind(path)
        self.l.listen(8)
        threading.Thread(target=self.run, daemon=True).start()

    def run(self):
        while True:
            c, _ = self.l.accept()
            try:
                exactly(c, 24)                       # get_registry -> 2, sync -> 3
                out = b""
                for i, n in enumerate(self.names):
                    s = n + b"\0"
                    s += b"\0" * (-len(s) % 4)
                    body = struct.pack("=II", i + 1, len(n) + 1) + s + struct.pack("=I", 1)
                    out += struct.pack("=II", 2, (8 + len(body)) << 16) + body
                c.sendall(out + struct.pack("=III", 3, 12 << 16, 7))
                c.recv(1)
            except OSError:
                pass
            c.close()


class XServer:
    """One client at a time; the test copies with copy() and reads with paste()."""

    def __init__(self, path):
        self.path, self.names, self.ids = path, {}, {}
        for i, n in ((4, b"ATOM"), (31, b"STRING")):
            self.names[i], self.ids[n] = n, i
        self.lock = threading.RLock()
        self.props, self.clip, self.owned, self.incr = {}, {}, False, None
        self.c = None
        self.ready = False
        self.refused = 0
        self.answers = []
        self.start()

    def start(self):
        self.l = socket.socket(socket.AF_UNIX)
        self.l.bind(self.path)
        self.l.listen(8)
        threading.Thread(target=self.run, args=(self.l,), daemon=True).start()

    def stop(self):
        self.l.shutdown(socket.SHUT_RDWR)
        self.l.close()
        os.unlink(self.path)
        if self.c:
            self.c.shutdown(socket.SHUT_RDWR)
        until("the X client's thread ends", lambda: self.c is None)

    def atom(self, n):
        if n not in self.ids:
            self.ids[n] = 200 + len(self.ids)
            self.names[self.ids[n]] = n
        return self.ids[n]

    def run(self, lsock):
        while True:
            try:
                c, _ = lsock.accept()
            except OSError:
                return
            try:
                self.client(c)
            except OSError:
                pass
            self.ready = False
            self.owned = False
            c.close()
            self.c = None

    def client(self, c):
        self.c = c
        order, major, _, nn, dn, _ = struct.unpack("=BxHHHHH", exactly(c, 12))
        auth = exactly(c, nn + -nn % 4)[:nn], exactly(c, dn + -dn % 4)[:dn]
        if order != (0x6C if sys.byteorder == "little" else 0x42) or major != 11 or auth != (b"MIT-MAGIC-COOKIE-1", COOKIE):
            self.refused += 1
            c.sendall(struct.pack("=BBHHH", 0, 4, 11, 0, 1) + b"nope")
            return
        vendor = b"fake "
        body = struct.pack("=IIIIHHBBBBBBBBI", 1, 0x400000, 0x1FFFFF, 0, len(vendor), 65535, 1, 1, 0, 0, 32, 32, 8, 255, 0)
        body += vendor + b"\0" * (-len(vendor) % 4) + b"\0" * 8 + struct.pack("=I", ROOT) + b"\0" * 36
        c.sendall(struct.pack("=BxHHH", 1, 11, 0, len(body) // 4) + body)
        self.seq = 0
        while True:
            op, detail, n = struct.unpack("=BBH", exactly(c, 4))
            b = exactly(c, n * 4 - 4)
            with self.lock:
                self.seq = (self.seq + 1) & 0xFFFF
                self.request(c, op, detail, b)

    def reply(self, detail, rest, extra=b""):
        extra += b"\0" * (-len(extra) % 4)
        self.c.sendall(struct.pack("=BBHI", 1, detail, self.seq, len(extra) // 4) + rest.ljust(24, b"\0") + extra)

    def event(self, code, rest, detail=0):
        self.c.sendall((struct.pack("=BBH", code, detail, self.seq) + rest).ljust(32, b"\0"))

    def request(self, c, op, detail, b):
        if op == 98:
            self.reply(0, struct.pack("=BBBB", b[4:10] == b"XFIXES", 140, 87, 0))
        elif op == 16:
            n = struct.unpack("=H", b[:2])[0]
            self.reply(0, struct.pack("=I", self.atom(b[4:4 + n])))
        elif op == 1:
            self.win = struct.unpack("=I", b[:4])[0]
        elif op == 140 and detail == 0:
            self.reply(0, struct.pack("=II", 5, 0))
        elif op == 140 and detail == 2:
            if struct.unpack("=III", b) != (ROOT, self.atom(b"CLIPBOARD"), 7):
                fail("SelectSelectionInput")
            self.ready = True
        elif op == 19:
            self.props.pop(struct.unpack("=II", b)[1], None)
        elif op == 24:
            _, sel, target, prop, tm = struct.unpack("=IIIII", b)
            v = self.clip.get(self.names[target])
            if v is None:
                prop = 0
            elif len(v) > 100000:                    # in parts
                self.props[prop] = (self.atom(b"INCR"), 32, struct.pack("=I", len(v)))
                self.incr = [prop, target, [v[i:i + 90001] for i in range(0, len(v), 90001)] + [b""]]
            else:
                self.props[prop] = (target, 8, v)
            self.event(31, struct.pack("=IIIII", tm, self.win, sel, target, prop))
        elif op == 20:
            _, prop, _, off, ln = struct.unpack("=IIIII", b)
            t, f, v = self.props.get(prop, (0, 0, b""))
            part = v[off * 4:off * 4 + ln * 4]
            after = len(v) - off * 4 - len(part)
            self.reply(f, struct.pack("=III", t, after, len(part) // (f // 8 or 1)), part)
            if detail and not after and prop in self.props:
                del self.props[prop]
                self.event(28, struct.pack("=IIIB", self.win, prop, 0, 1))
                if self.incr and self.incr[0] == prop:
                    p = self.incr[2].pop(0)
                    self.props[prop] = (self.incr[1], 8, p)
                    if not self.incr[2]:
                        self.incr = None
                    self.event(28, struct.pack("=IIIB", self.win, prop, 0, 0))
        elif op == 22:
            self.owned = True
            self.event(87, struct.pack("=IIIII", ROOT, self.win, self.atom(b"CLIPBOARD"), 0, 0))
        elif op == 18:
            _, prop, t, f, n = struct.unpack("=IIIBxxxI", b[:20])
            old = self.props[prop][2] if detail == 2 else b""
            self.props[prop] = (t, f, old + b[20:20 + n * f // 8])
        elif op == 25:
            self.answers.append(struct.unpack("=I", b[8 + 20:8 + 24])[0])

    def copy(self, **by_target):
        """Another program copies: utf8=, mime=, image="""
        with self.lock:
            if self.owned:
                self.owned = False
                self.event(29, struct.pack("=III", 0, self.win, self.atom(b"CLIPBOARD")))
            self.clip = {{"utf8": UTF8, "mime": MIME, "image": b"image/png"}[k]: v for k, v in by_target.items()}
            self.event(87, struct.pack("=IIIII", ROOT, 0x200001, self.atom(b"CLIPBOARD"), 0, 0))

    def paste(self, target):
        """Another program asks the agent, the clipboard's owner; None = refused"""
        with self.lock:
            prop, self.answers = self.atom(b"PASTE"), []
            self.event(30, struct.pack("=IIIIII", 0, self.win, 0x300001, self.atom(b"CLIPBOARD"), self.atom(target), prop))
        until("no answer to a paste", lambda: self.answers)
        return self.props.pop(prop)[2] if self.answers[0] == prop else None


class Host:
    def __init__(self):
        self.m, s = os.openpty()
        tty.setraw(s)
        self.lock = threading.Lock()
        self.port, self.keep, self.clips, self.hello = os.ttyname(s), s, [], 0
        threading.Thread(target=self.run, daemon=True).start()

    def send(self, t, b):
        b = struct.pack("<HHI", 0x5356, t, len(b)) + b
        with self.lock:
            while b:
                b = b[os.write(self.m, b[:2000]):]

    def run(self):
        buf = b""
        while True:
            buf += os.read(self.m, 65536)
            while len(buf) >= 8:
                _, t, n = struct.unpack("<HHI", buf[:8])
                if len(buf) < 8 + n:
                    break
                b, buf = buf[8:8 + n], buf[8 + n:]
                if t == 1:
                    self.hello += 1
                    self.send(1, struct.pack("<HHI", 1, 0, 15) + b"fake host")
                elif t == 2:
                    self.clips.append(b)


def starts(tool):
    try:
        return open(T + "/" + tool + ".log").read().count("\n")
    except OSError:
        return 0


class Agent:
    def __init__(self, wayland, display):
        for f in ("wl-paste.log", "wl-copy.log", "copied"):
            if os.path.exists(T + "/" + f):
                os.unlink(T + "/" + f)
        self.host = Host()
        env = {"PATH": T + "/bin:/usr/bin:/bin", "HOME": T, "XDG_RUNTIME_DIR": T, "WAYLAND_DISPLAY": wayland,
               "XAUTHORITY": T + "/auth", "ASAN_OPTIONS": "detect_leaks=0"}
        if display:
            env["DISPLAY"] = display
        self.p = subprocess.Popen([AGENT, "--port", self.host.port, "--no-open", "--no-power", "--no-time"],
                                  env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=open(T + "/log", "w"))
        running.append(self.p)
        until("the agent does not connect", lambda: self.host.hello)

    def got(self, text, what):
        s = until(what + ": did not reach the host", lambda: text in self.host.clips)
        if s > 1.0:
            fail("%s: took %.1f s" % (what, s))
        return s

    def stop(self):
        self.p.terminate()
        if self.p.wait(10) != 0:
            fail("the agent's exit status %d" % self.p.returncode)


os.mkdir(T + "/bin")
for tool, does in (("wl-paste", "cat %s/wl-text" % T), ("wl-copy", "cat > %s/copied" % T)):
    with open(T + "/bin/" + tool, "w") as f:
        f.write("#!/bin/sh\necho start >> %s/%s.log\n%s\n" % (T, tool, does))
    os.chmod(T + "/bin/" + tool, 0o755)
with open(T + "/wl-text", "wb") as f:
    f.write(b"from wl-paste")
be = lambda *l: b"".join(struct.pack(">H", len(x)) + x for x in l)
with open(T + "/auth", "wb") as f:
    f.write(struct.pack(">H", 0) + be(b"\x7f\0\0\1", b"0", b"MIT-MAGIC-COOKIE-1", b"x" * 16) +
            struct.pack(">H", 256) + be(b"elsewhere", b"9", b"MIT-MAGIC-COOKIE-1", b"y" * 16) +
            struct.pack(">H", 256) + be(b"this", b"0", b"MIT-MAGIC-COOKIE-1", COOKIE))
Compositor(T + "/gnome", [b"wl_compositor", b"wl_seat", b"zwlr_data_control_manager_v1x"])
Compositor(T + "/kde", [b"wl_compositor", b"zwlr_data_control_manager_v1", b"wl_seat"])

# 1. GNOME: nothing copied, nothing started
x = XServer(T + "/X")
x.clip = {UTF8: b"there before"}
a = Agent("gnome", T + "/X")
time.sleep(5)
if starts("wl-paste"):
    fail("nothing was copied, and wl-paste was started %d times in 5 s" % starts("wl-paste"))
until("the X client does not start", lambda: x.ready)
a.got(b"there before", "what was on the clipboard at the start")
x.copy(utf8="kopioitu ä".encode())
t = a.got("kopioitu ä".encode(), "a copy")
x.copy(mime=b"mime only")
a.got(b"mime only", "text offered as text/plain;charset=utf-8 only")
x.copy(utf8=b"a\r\nb\r\n")
a.got(b"a\nb\n", "CR LF line ends")
n = len(a.host.clips)
x.copy(image=b"\x89PNG")
time.sleep(0.5)
x.copy(utf8=b"\xff\xfe not UTF-8")
time.sleep(0.5)
x.copy(utf8=b"")
time.sleep(0.5)
if len(a.host.clips) != n:
    fail("something that is no text reached the host: %r" % a.host.clips[n:])
big = b"0123456789abcde\n" * 65536
x.copy(utf8=big)
a.got(big, "1 MB in parts")
x.copy(utf8=big + b"x")
time.sleep(0.5)
x.copy(utf8=big[:90000])
a.got(big[:90000], "90 kB in one property, after a text too big to take")
if big + b"x" in a.host.clips or len(a.host.clips) != n + 2:
    fail("a text over 1 MB was sent")
# half a text, as GNOME hands over when something else is copied meanwhile
x.copy(utf8=b"half " * 1000)
time.sleep(0.05)
x.copy(utf8=b"the whole one")
a.got(b"the whole one", "a copy right after another")
if b"half " * 1000 in a.host.clips:
    fail("a text replaced while it was read was sent")

# 2. the host's text: served over X11, no wl-copy
for text in ("isännältä ö".encode(), big):
    a.host.send(2, text)
    until("the agent does not take the clipboard", lambda: x.owned)
    until("the host's text", lambda: x.paste(UTF8) == text)
    if x.paste(MIME) != text or x.paste(b"image/png") is not None or len(x.paste(b"TARGETS")) % 4:
        fail("the host's text by another target")
    x.owned = False
if starts("wl-copy"):
    fail("wl-copy was started")
if len(a.host.clips) != n + 3:
    fail("the host's own text came back")

# 3. XWayland goes away and comes back
x.stop()
time.sleep(0.5)
x.start()
until("not connected again", lambda: x.ready, 8)
x.copy(utf8=b"after a restart")
a.got(b"after a restart", "a copy after XWayland's restart")
if starts("wl-paste"):
    fail("wl-paste was started")
a.stop()
x.stop()

# 4. no XWayland, or one that refuses: nothing polled, the host's text through wl-copy
open(T + "/auth", "wb").close()
x.start()
for display in (None, T + "/none", T + "/X"):
    a = Agent("gnome", display)
    time.sleep(2.5)
    a.host.send(2, b"host text")
    until("wl-copy without XWayland", lambda: os.path.exists(T + "/copied") and open(T + "/copied", "rb").read() == b"host text")
    if starts("wl-paste") or starts("wl-copy") != 1:
        fail("DISPLAY=%s: wl-paste started %d times, wl-copy %d" % (display, starts("wl-paste"), starts("wl-copy")))
    a.stop()
if not x.refused:
    fail("the X server took a client without the cookie")

# 5. data-control: wl-paste opens no window and is polled
a = Agent("kde", T + "/X")
until("wl-paste with data-control", lambda: b"from wl-paste" in a.host.clips)
with open(T + "/wl-text", "wb") as f:
    f.write(b"again")
until("wl-paste with data-control: a change", lambda: b"again" in a.host.clips)
a.stop()
print("PASS: agent clipboard on Wayland: GNOME through XWayland (a copy in %d ms), wl-paste never started; polled with data-control" % (t * 1000))
