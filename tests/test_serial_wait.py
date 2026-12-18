# SPDX-License-Identifier: GPL-2.0-or-later
"""tools/vslop_serial.py against fake serial lines and a fake manager.

Each case starts a TCP server that behaves like vslop's -serial tcp: (one
client, bytes unchanged) with a scripted guest, runs the real command line
in a subprocess and checks its exit status and output. No hypervisor.
"""
import os
import re
import socket
import subprocess
import sys
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOL = os.path.join(ROOT, "tools", "vslop_serial.py")
MGRCTL = os.path.join(ROOT, "tools", "vslop_mgrctl.py")
checks = failed = 0


def check(cond, what, extra=""):
    global checks, failed
    checks += 1
    if not cond:
        failed += 1
        print("FAIL: %s %s" % (what, extra))


class FakeLine:
    """script(conn, got): talks to the one client; got collects its bytes."""

    def __init__(self, script):
        self.ls = socket.socket()
        self.ls.bind(("127.0.0.1", 0))
        self.ls.listen(1)
        self.port = self.ls.getsockname()[1]
        self.got = b""
        self.t = threading.Thread(target=self._run, args=(script,), daemon=True)
        self.t.start()

    def _run(self, script):
        c, _ = self.ls.accept()
        try:
            script(c, self)
        except OSError:
            pass
        finally:
            c.close()
            self.ls.close()

    def recv_until(self, c, needle, secs=5):
        c.settimeout(secs)
        while needle not in self.got:
            d = c.recv(100)
            if not d:
                return False
            self.got += d
        return True


def run(args, env=None, timeout=30):
    e = dict(os.environ)
    e.update(env or {})
    p = subprocess.run([sys.executable, "-I"] + args, capture_output=True, text=True, timeout=timeout, env=e)
    return p.returncode, p.stdout + p.stderr


def tool(port, *steps):
    return run([TOOL, "127.0.0.1:%d" % port] + list(steps))


# 1. SAC-style output: cursor moves, NULs, CRs inside and around the text.
def sac(c, f):
    time.sleep(0.2)
    c.sendall(b"\x1b[2J\x1b[01;01H<?xml version=\"1.0\"?>\r\n<machine-info>\x00</machine-info>\r\n")
    time.sleep(0.2)
    c.sendall(b"\x1b[=3h\x1b[05;01HComputer is booting, SAC started\x1b[0m and initialized.\r\n")
    time.sleep(0.3)
    c.sendall(b"\x1b[40;1HEVENT: The CMD command is now \x1b[1mavailable.\r\nSAC>")
    time.sleep(1)


f = FakeLine(sac)
rc, out = tool(f.port, "windows-kernel", "windows-ready", "--timeout", "5")
check(rc == 0, "SAC presets through escape sequences", out)
check("matched 'SAC started and initialized'" in out, "progress line names the match", out)

# 2. Timeout: rc 1, the last output shown, and it took about the timeout.
def quiet(c, f):
    c.sendall(b"booting...\r\nstill booting\r\n")
    time.sleep(4)


f = FakeLine(quiet)
t0 = time.time()
rc, out = tool(f.port, "expect:never-printed", "--timeout", "1.5")
dt = time.time() - t0
check(rc == 1 and "timed out" in out, "timeout -> 1", out)
check("still booting" in out, "timeout shows the last output", out)
check(1.4 <= dt < 3.5, "timeout length", "%.1fs" % dt)

# 3. The line closes before the match (vslop exited): rc 1 at once.
def closes(c, f):
    c.sendall(b"partial output\r\n")
    time.sleep(0.3)


f = FakeLine(closes)
t0 = time.time()
rc, out = tool(f.port, "linux-login", "--timeout", "20")
check(rc == 1 and "line closed" in out, "early close -> 1", out)
check(time.time() - t0 < 5, "early close does not wait for the timeout")

# 4. --failon: the default catches a panic and an oops, not a user program's
# general protection fault; a given pattern replaces it; "" turns it off.
def panic(c, f):
    c.sendall(b"traps: app[42] general protection fault ip:401000 sp:7ffd error:0\r\n")
    time.sleep(0.2)
    c.sendall(b"Kernel panic - not syncing: VFS: Unable to mount root fs\r\n")
    time.sleep(1)


f = FakeLine(panic)
rc, out = tool(f.port, "linux-login", "--timeout", "5")
check(rc == 1 and "--failon matched: 'Kernel panic'" in out, "default failon: panic", out)

def oops(c, f):
    c.sendall(b"Oops: general protection fault, probably for non-canonical address 0xdead: 0000 [#1] SMP\r\n")
    time.sleep(1)


f = FakeLine(oops)
rc, out = tool(f.port, "linux-login", "--timeout", "5")
check(rc == 1 and "failon" in out, "default failon: oops", out)

def userfault(c, f):
    c.sendall(b"traps: app[42] general protection fault ip:401000\r\nlocalhost login: ")
    time.sleep(1)


f = FakeLine(userfault)
rc, out = tool(f.port, "linux-login", "--timeout", "5")
check(rc == 0, "a user program's GP fault is not a failure", out)

def bsod(c, f):
    c.sendall(b'<?xml version="1.0"?>\r\n<BP>\r\n<INSTANCE CLASSNAME="BLUESCREEN">\r\n')
    time.sleep(1)


f = FakeLine(bsod)
rc, out = tool(f.port, "windows-ready", "--timeout", "5")
check(rc == 1 and "BLUESCREEN" in out, "default failon: Windows bug check", out)

f = FakeLine(panic)
rc, out = tool(f.port, "expect:Unable to mount", "--failon", "", "--timeout", "5")
check(rc == 0, "--failon '' turns it off", out)

# 5. windows-shutdown: Enter, SAC>, "shutdown", then the line closes.
def sac_prompt(c, f):
    if f.recv_until(c, b"\r"):
        c.sendall(b"\r\nSAC>")
    if f.recv_until(c, b"shutdown\r"):
        c.sendall(b"\r\nSAC>")
        time.sleep(0.3)


f = FakeLine(sac_prompt)
rc, out = tool(f.port, "windows-shutdown", "--timeout", "5")
f.t.join(5)
check(rc == 0 and "line closed" in out, "windows-shutdown", out)
check(f.got == b"\x1b\t0\rshutdown\r", "windows-shutdown sent", repr(f.got))

# A shutdown that never powers off times out.
def sac_stuck(c, f):
    if f.recv_until(c, b"\r"):
        c.sendall(b"\r\nSAC>")
    time.sleep(4)


f = FakeLine(sac_stuck)
rc, out = tool(f.port, "windows-shutdown", "--timeout", "1.5")
check(rc == 1 and "the line to close" in out, "shutdown without power-off -> 1", out)

# 6. Each expect searches only after the previous match.
def order(c, f):
    c.sendall(b"one two\r\n")
    time.sleep(1.5)


f = FakeLine(order)
rc, out = tool(f.port, "expect:two", "expect:one", "--timeout", "1")
check(rc == 1, "expects consume the output in order", out)

# 7. --fresh drops the backlog vslop hands a new client (sent at once),
# not what comes later.
def backlog(c, f):
    c.sendall(b"old-boot login: \r\n")
    time.sleep(1)
    c.sendall(b"new-boot login: ")
    time.sleep(1)


f = FakeLine(backlog)
rc, out = tool(f.port, "expect:old-boot", "--timeout", "2")
check(rc == 0, "backlog is seen without --fresh", out)
f = FakeLine(backlog)
rc, out = tool(f.port, "expect:old-boot", "--fresh", "--timeout", "2")
check(rc == 1, "--fresh drops the backlog", out)
f = FakeLine(backlog)
rc, out = tool(f.port, "expect:new-boot", "--fresh", "--timeout", "3")
check(rc == 0, "--fresh keeps later output", out)

# 8. send: escapes, sleep:, --log keeps raw bytes.
def echo(c, f):
    f.recv_until(c, b"\x01\n")
    c.sendall(b"\x1b[1mgot it\x1b[0m\r\n")
    time.sleep(0.5)


log = os.path.join(ROOT, "build", "serial-wait-test.log")
if os.path.exists(log):
    os.remove(log)
f = FakeLine(echo)
rc, out = tool(f.port, "sleep:0.1", r"send:a\\b\tc\x01\n", "expect:got it", "--log", log, "--timeout", "5")
check(rc == 0 and f.got == b"a\\b\tc\x01\n", "send escapes", repr(f.got) + out)
check(open(log, "rb").read() == b"\x1b[1mgot it\x1b[0m\r\n", "--log is raw")

# 8b. A cursor-position query (BusyBox's prompt) is answered like a
# terminal would, before the next send; the command then arrives whole.
def dsr(c, f):
    c.sendall(b"localhost:~# \x1b[6n")
    ok = f.recv_until(c, b"\x1b[24;1R")
    f.dsr_first = ok and f.got.startswith(b"\x1b[24;1R")
    if f.recv_until(c, b"echo hi\r"):
        c.sendall(b"echo hi\r\nhi-42\r\nlocalhost:~# ")
    time.sleep(0.5)
line = FakeLine(dsr)
rc, out = tool(line.port, "linux-shell", "send:echo hi\\r", "expect:hi-42")
line.t.join(5)
check(rc == 0 and getattr(line, "dsr_first", False), "cursor query answered before the command", out + repr(line.got))

# 8c. SAC's command channel: cmd, ch -sn, the login, a first line that
# loses its first 16 characters (as on WHP), run: output without the echo,
# the prompt or a window-title sequence.
def sac_cmd(c, f):
    c.sendall(b"old backlog: Channel: Cmd0007\r\nSAC>")
    if not f.recv_until(c, b"\x1b\t0\r"): return
    c.sendall(b"\r\nSAC>")
    if not f.recv_until(c, b"cmd\r"): return
    c.sendall(b"\r\nThe Command Prompt session was successfully launched.\r\nSAC>\r\nEVENT: A new channel\r\nChannel: Cmd0002\r\nSAC>")
    if not f.recv_until(c, b"ch -sn Cmd0002\r"): return
    c.sendall(b"Name: Cmd0002\r\nUse any other key to view this channel.")
    f.got = b""
    if not f.recv_until(c, b"\r"): return
    c.sendall(b"\x1b[2J\r\nPlease enter login credentials.\r\nUsername: ")
    if not f.recv_until(c, b"Admin\r"): return
    c.sendall(b"Admin\r\nDomain  : ")
    f.got = b""
    if not f.recv_until(c, b"\r"): return
    c.sendall(b"\r\nPassword: ")
    if not f.recv_until(c, b"s3cret\r"): return
    c.sendall(b"******\r\nMicrosoft Windows\r\nC:\\Windows\\System32>")
    f.got = b""
    if not f.recv_until(c, b"\r"): return
    first = f.got[16:]                                  # the first 16 are lost
    c.sendall(first + b"\r\nC:\\Windows\\System32>")
    f.first_ok = first.strip() == b""
    f.got = b""
    if not f.recv_until(c, b"\r"): return
    cmd = f.got[:-1]
    c.sendall(cmd + b"\r\n\x1b]0;Administrator: cmd.exe - " + cmd + b"\r\nhello-42\r\n\r\nC:\\Windows\\System32>\x1b]0;Administrator: C:\\Windows\\system32\\cmd.exe")
    # at the end the tool closes the channel: exit, back to SAC, ch -cn
    f.got = b""
    if not f.recv_until(c, b"exit\r"): return
    if not f.recv_until(c, b"\x1b\t0\r"): return
    c.sendall(b"\r\nSAC>")
    f.got = b""
    if not f.recv_until(c, b"ch -cn Cmd0002\r"): return
    c.sendall(b"\r\nSAC>")
    f.closed = True
    time.sleep(0.5)
line = FakeLine(sac_cmd)
rc, out = run([TOOL, "127.0.0.1:%d" % line.port, "sac-login:Admin:env", "run:echo hello-42", "--quiet"],
              env={"VSLOP_SAC_PASSWORD": "s3cret"})
line.t.join(5)
lines = [l for l in out.splitlines() if l.strip()]
check(rc == 0 and lines == ["hello-42"] and getattr(line, "first_ok", False) and getattr(line, "closed", False),
      "sac-login + run: (lost first characters, echo, title and prompt removed, channel closed at the end)", repr(out))

# 8d. A hostile guest: it echoes the SAC password (split over two sends)
# and its command output carries terminal escapes (RIS, an OSC 52 clipboard
# write, an 8-bit CSI, BEL). The password must not reach --log, stdout or
# stderr; nothing printed may hold a control character.
def sac_hostile(c, f):
    if not f.recv_until(c, b"\x1b\t0\r"): return
    c.sendall(b"\r\nSAC>")
    if not f.recv_until(c, b"cmd\r"): return
    c.sendall(b"\r\nChannel: Cmd0003\r\nSAC>")
    if not f.recv_until(c, b"ch -sn Cmd0003\r"): return
    c.sendall(b"Use any other key to view this channel.")
    f.got = b""
    if not f.recv_until(c, b"\r"): return
    c.sendall(b"Username: ")
    if not f.recv_until(c, b"Admin\r"): return
    c.sendall(b"Domain  : ")
    f.got = b""
    if not f.recv_until(c, b"\r"): return
    c.sendall(b"Password: ")
    if not f.recv_until(c, b"hunter22\r"): return
    c.sendall(b"hun")                                   # the echo, in two pieces
    time.sleep(0.3)
    c.sendall(b"ter22\r\nC:\\Windows\\System32>")
    f.got = b""
    if not f.recv_until(c, b"\r"): return
    c.sendall(b"\r\nC:\\Windows\\System32>")
    f.got = b""
    if not f.recv_until(c, b"\r"): return
    c.sendall(f.got[:-1] + b"\r\nA\x1bcB\x1b]52;c;ZXZpbA==\x07C\x9b2JD\x07E hunter22\r\nC:\\Windows\\System32>")
    time.sleep(0.5)
line = FakeLine(sac_hostile)
log = os.path.join(ROOT, "build", "serial-wait-hostile.log")
if os.path.exists(log):
    os.remove(log)
rc, out = run([TOOL, "127.0.0.1:%d" % line.port, "sac-login:Admin:env", "run:dir", "--log", log],
              env={"VSLOP_SAC_PASSWORD": "hunter22"})
line.t.join(5)
with open(log, "rb") as lf:
    raw = lf.read()
check(rc == 0, "hostile SAC: login and run still work", repr(out))
check(b"hunter22" not in raw and b"****" in raw, "the echoed password is not in --log", repr(raw[-300:]))
check("hunter22" not in out, "the echoed password is not printed", repr(out))
check(re.search(r"A.*B.*C.*D.*E \*\*\*\*", out) is not None, "the command's text is kept", repr(out))
check(not any(ord(ch) < 32 and ch not in "\n\t" or 0x7f <= ord(ch) <= 0x9f for ch in out),
      "no control characters reach the terminal", repr(out))
rc, out = run([TOOL, "127.0.0.1:1", "sac-login:Admin:pw123"])
check("command line" in out, "a password on the command line is warned about", repr(out))

# 9. Usage and connection errors -> 2.
s = socket.socket()
s.bind(("127.0.0.1", 0))
free = s.getsockname()[1]
s.close()
rc, out = tool(free, "linux-login")
check(rc == 2, "connection refused -> 2", out)
rc, out = tool(free, "bogus-step")
check(rc == 2 and "unknown step" in out, "unknown step -> 2", out)
rc, out = tool(free, "expect:(")
check(rc == 2, "bad regex -> 2", out)
rc, out = run([TOOL, "nohostport", "linux-login"])
check(rc == 2, "bad address -> 2", out)

# 10. mgr:NAME through a fake manager (token, then "list" as DATA; with
# serial_token, also "token NAME" as vslop_mgr.py has it since 2026-12-19,
# else "ERR unknown command" as older ones answer), and vslop_mgrctl.py's
# "serial" command.
def fake_mgr(rows, token="t0k", serial_token=None):
    ls = socket.socket()
    ls.bind(("127.0.0.1", 0))
    ls.listen(4)

    def serve():
        while True:
            try:
                c, _ = ls.accept()
            except OSError:
                return
            fh = c.makefile("rb")
            if fh.readline().strip().decode() != token:
                c.sendall(b"ERR token\n")
                c.close()
                continue
            c.sendall(b"OK vslop_mgr\n")
            for ln in fh:
                w = ln.strip().decode()
                if w == "list":
                    b = rows.encode()
                    c.sendall(b"DATA %d list\n" % len(b) + b)
                elif w.startswith("token ") and serial_token:
                    c.sendall(b"OK control - serial %s\n" % serial_token.encode())
                elif w == "quit":
                    c.sendall(b"OK bye\n")
                    break
                else:
                    c.sendall(b"ERR unknown command (try help)\n")
            fh.close()
            c.close()
    threading.Thread(target=serve, daemon=True).start()
    return ls


def ready(c, f):
    c.sendall(b"EVENT: The CMD command is now available.\r\n")
    time.sleep(1)


f = FakeLine(ready)
rows = ("w11 build 0123456789ab pid 7 running up 30s control 127.0.0.1:5000 token aa serial 127.0.0.1:%d\n"
        "off build 0123456789ab pid 8 exited_0 up 9s control - token - serial 127.0.0.1:%d\n"
        "noser build 0123456789ab pid 9 running up 9s control 127.0.0.1:5001 token bb serial -\n") % (f.port, f.port)
m = fake_mgr(rows)
env = {"VSLOP_MGR": "127.0.0.1:%d" % m.getsockname()[1], "VSLOP_MGR_TOKEN": "t0k"}
rc, out = run([TOOL, "mgr:w11", "windows-ready", "--timeout", "5"], env)
check(rc == 0, "mgr:NAME finds the port", out)
rc, out = run([TOOL, "mgr:off", "windows-ready"], env)
check(rc == 2 and "not running" in out, "mgr: exited instance -> 2", out)
rc, out = run([TOOL, "mgr:noser", "windows-ready"], env)
check(rc == 2 and "no serial line" in out, "mgr: no -serial -> 2", out)
rc, out = run([TOOL, "mgr:nope", "windows-ready"], env)
check(rc == 2 and "no instance" in out, "mgr: unknown -> 2", out)
rc, out = run([TOOL, "mgr:w11", "windows-ready"], dict(env, VSLOP_MGR_TOKEN="wrong"))
check(rc == 2, "mgr: wrong token -> 2", out)
f = FakeLine(ready)
m2 = fake_mgr("w11 build 0123456789ab pid 7 running up 30s control 127.0.0.1:5000 token aa serial 127.0.0.1:%d\n" % f.port)
rc, out = run([MGRCTL, "127.0.0.1:%d" % m2.getsockname()[1], "env", "serial", "w11", "windows-ready", "--timeout", "5"],
              {"VSLOP_MGR_TOKEN": "t0k"})
check(rc == 0, "vslop_mgrctl.py serial NAME", out)
# a manager that gives a serial token: it goes first on the line
def ready_after_token(c, f):
    if not f.recv_until(c, b"\n"):
        return
    if f.got != b"s3rial-token-1\n":
        return                          # wrong token: closed, as vslop does
    c.sendall(b"EVENT: The CMD command is now available.\r\n")
    time.sleep(1)


f = FakeLine(ready_after_token)
m3 = fake_mgr("w11 build 0123456789ab pid 7 running up 30s control 127.0.0.1:5000 token * serial 127.0.0.1:%d\n" % f.port,
              serial_token="s3rial-token-1")
rc, out = run([TOOL, "mgr:w11", "windows-ready", "--timeout", "5"], dict(env, VSLOP_MGR="127.0.0.1:%d" % m3.getsockname()[1]))
check(rc == 0, "mgr:NAME sends the serial token from \"token NAME\"", out)
f = FakeLine(ready_after_token)
rc, out = run([TOOL, "127.0.0.1:%d" % f.port, "windows-ready", "--timeout", "5", "--token", "env"], {"VSLOP_SERIAL_TOKEN": "s3rial-token-1"})
check(rc == 0, "--token env", out)
f = FakeLine(ready_after_token)
rc, out = run([TOOL, "127.0.0.1:%d" % f.port, "windows-ready", "--timeout", "5", "--token", "wrong-token-1"])
check(rc == 1 and "closed" in out, "wrong --token: the line closes -> 1", out)
m.close()
m2.close()
m3.close()

print("%d checks, %d failed" % (checks, failed))
sys.exit(1 if failed else 0)
