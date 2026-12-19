#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Wait for a guest's serial console instead of sleeping. Standard library only.

  vslop_serial.py TARGET STEP... [--timeout S] [--failon REGEX] [--log FILE] [--fresh]
                  [--token T]

TARGET is where vslop's -serial listens: HOST:PORT for tcp: (from inside a
vslop guest with -net user,host, the host's 127.0.0.1 is 10.0.2.2),
pipe:NAME or unix:PATH for pipe: (on this machine, as tools/vslop_ctl.py
takes them), or mgr:NAME for an instance of tools/vslop_mgr.py started
with -serial tcp:auto: its port is looked up with the manager's "list"
($VSLOP_MGR, default 10.0.2.2:5599, and $VSLOP_MGR_TOKEN), on the
manager's host, and its serial token (the manager gives each instance
one) with "token NAME" (a manager without that command: no token).

STEPs run in order on one connection:
  expect:REGEX     wait until REGEX (Python syntax) appears in the output
  send:TEXT        send TEXT; \\r \\n \\t \\\\ and \\xHH are understood
  sleep:SECONDS    pause (between sends; not for waiting on the guest)
  eof              wait until vslop closes the line (the guest powered off)
  sac-login:USER:PASSWORD   Windows: open a command channel in SAC and log
                   in (an elevated cmd.exe); run: steps then go to it.
                   PASSWORD "env" reads $VSLOP_SAC_PASSWORD - use that: a
                   password on the command line is visible to every user
                   of the machine (ps, Task Manager). The password is
                   never written to --log, stdout or stderr: if the guest
                   echoes it, it is shown as ****
  run:COMMAND      in that channel: run COMMAND, print its output on
                   stdout, wait for the prompt to come back (no sleeps)
  PRESET           one of the names below
Presets:
  windows-kernel   "SAC started and initialized": Windows' kernel is up
  windows-ready    "The CMD command is now available": services are up,
                   the logon screen follows in seconds
  windows-shutdown back to the SAC channel, "shutdown", wait for vslop to exit
  windows-restart  back to the SAC channel, "restart", then windows-ready
  grub-skip        GRUB's menu ("GNU GRUB"), then Enter: boots the default
                   entry at once (GRUB must also write to the serial line:
                   GRUB_TERMINAL="console serial" in /etc/default/grub)
  linux-login      a getty's "login:" prompt
  linux-shell      a shell prompt ("# " or "$ " at the end of a line)
Options:
  --timeout S      for each step (default 300); a step that runs out fails
  --failon REGEX   fail as soon as REGEX appears (default: Linux panics and
                   oopses, Windows bug checks); "" for none
  --log FILE       append everything received, unchanged, to FILE
  --fresh          ignore what was printed before connecting (see below)
  --quiet          no progress lines on stderr
  --token T        the line's token (-serial ...,token=T), sent as the first
                   line; "env" reads $VSLOP_SERIAL_TOKEN (keeps it out of
                   process lists). mgr:NAME finds its own

Matching sees the output with VT100/ANSI escape sequences, NULs and carriage
returns taken out (SAC paints its screen with cursor moves); each expect
looks only at output after the previous expect's match.

The guest is not trusted: what this prints of its output (run: results, the
last output after a failure) has every control character but newline and
tab taken out first, so a guest cannot send escape sequences to your
terminal (window title, clipboard, fake text). --log keeps the bytes as
they came (minus a SAC password) - do not cat it to a terminal.

The line takes one client at a time (src/ctl/serial_tcp.c). While nobody is
connected vslop keeps the newest 64 KB of output, and the next client gets
it first - so connecting after the boot still sees its messages, but also
messages from before a reboot. Use one run for a whole sequence (boot,
reboot, boot again), or --fresh to drop that backlog: everything that
arrives in the first 0.3 s after connecting. A second client waits until the
first one leaves. Keep reading while connected: a full buffer makes the
guest's serial port look busy and slows its driver.

Exit status: 0 every step done; 1 a step timed out, --failon matched, or the
line closed early (the last output is shown); 2 usage or connection error.
Examples:
  vslop_serial.py mgr:w11 windows-ready --log boot.log
  vslop_serial.py mgr:w11 windows-shutdown
  vslop_serial.py 10.0.2.2:5560 linux-login send:'root\\r' linux-shell
"""
import os
import re
import socket
import sys
import time

PRESETS = {
    "windows-kernel": ["expect:SAC started and initialized"],
    "windows-ready": ["expect:The CMD command is now available"],
    "windows-shutdown": ["send:\\x1b\\t0", "send:\\r", "expect:SAC>", "send:shutdown\\r", "eof"],
    "windows-restart": ["send:\\x1b\\t0", "send:\\r", "expect:SAC>", "send:restart\\r",
                        "expect:SAC started and initialized", "expect:The CMD command is now available"],
    "grub-skip": ["expect:GNU GRUB", "send:\\r"],
    "linux-login": ["expect:login: *$"],
    "linux-shell": ["expect:[#$] *$"],
}
# Linux: a panic, or an oops ("... [#1] SMP" - not a user program's "traps:
# ... general protection fault" line). Windows: EMS reports a bug check as
# <INSTANCE CLASSNAME="BLUESCREEN">.
FAILON = r"Kernel panic|Oops:|BUG: unable to handle|\[#\d+\]|BLUESCREEN|\*\*\* STOP:"

# CSI (ESC [ ... final), OSC (a window title: to BEL, ESC \\ or the end of the
# line - cmd.exe in a SAC channel), other ESC sequences, lone ESC x pairs.
_OSC = re.compile(r"\x1b\][^\x07\x1b\r\n]*(?:\x07|\x1b\\|(?=[\r\n]))")
_ESC = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]|\x1b\][^\x07\x1b\r\n]*(?:\x07|\x1b\\|(?=[\r\n]))|\x1b[@-Z\\-_=>()][0-9A-Za-z]?")


def clean(text):
    """Output as a regex should see it: no escape sequences, NULs or CRs."""
    text = _ESC.sub("", text)
    return text.replace("\x00", "").replace("\r", "\n")


# C0 and C1 controls but tab and newline, and DEL: what may not reach a
# terminal from the guest (a lone ESC or an 8-bit CSI left over by clean()).
_CTL = re.compile(r"[\x00-\x08\x0b-\x1f\x7f-\x9f]")


def printable(text):
    """Guest output made safe to print to the user's terminal."""
    return _CTL.sub("", text)


class Fail(Exception):
    pass


def unescape(s):
    out, i = [], 0
    while i < len(s):
        c = s[i]
        if c == "\\" and i + 1 < len(s):
            n = s[i + 1]
            if n in "rnt\\":
                out.append({"r": "\r", "n": "\n", "t": "\t", "\\": "\\"}[n])
                i += 2
                continue
            if n == "x" and re.match(r"[0-9a-fA-F]{2}", s[i + 2:i + 4]):
                out.append(chr(int(s[i + 2:i + 4], 16)))
                i += 4
                continue
        out.append(c)
        i += 1
    return "".join(out)


def expand(steps):
    out = []
    for s in steps:
        if s in PRESETS:
            out.extend(PRESETS[s])
        elif s == "eof" or re.match(r"(expect|send|sleep|run|sac-login):", s, re.S):
            out.append(s)
        else:
            raise ValueError("unknown step %r (expect:RE, send:TEXT, sleep:S, eof, or a preset: %s)"
                             % (s, ", ".join(sorted(PRESETS))))
    return out


def mgr_lookup(name):
    """mgr:NAME -> (HOST:PORT of the instance's serial line, its token or
    None), via the manager. Works with managers from before "token NAME"
    (their list rows carry the control token; the serial line has none)."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from vslop_ctl import Ctl, CtlError
    addr = os.environ.get("VSLOP_MGR", "10.0.2.2:5599")
    token = None
    try:
        c = Ctl(addr, os.environ.get("VSLOP_MGR_TOKEN", ""), timeout=30)
        kind, text, data = c.cmd("list")
        if re.match(r"^[a-z0-9-]{1,32}$", name):
            k2, t2, _ = c.cmd("token " + name)
            w = t2.split() if k2 == "OK" else []
            if len(w) == 4 and w[2] == "serial" and w[3] != "-":
                token = w[3]
        c.close()
    except (CtlError, OSError) as e:
        raise OSError("manager %s: %s" % (addr, e))
    for row in (data or b"").decode("utf-8", "replace").splitlines():
        w = row.split()
        if w and w[0] == name:
            if "serial" not in w or w[w.index("serial") + 1] == "-":
                raise OSError("instance %s has no serial line (start it with -serial tcp:auto)" % name)
            state = w[5] if len(w) > 5 else "?"     # NAME build SHA pid N STATE up ...
            if state != "running":
                raise OSError("instance %s is not running (%s)" % (name, state))
            port = w[w.index("serial") + 1].rpartition(":")[2]
            return "%s:%s" % (addr.rpartition(":")[0] or "127.0.0.1", port), token
    raise OSError("no instance named %s" % name)


class Line:
    def __init__(self, addr, log=None, fresh=False, quiet=False, token=None):
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        from vslop_ctl import connect, CtlError
        try:
            self.s = connect(addr, timeout=10)    # HOST:PORT, pipe:NAME, unix:PATH
        except CtlError as e:
            raise OSError(str(e))
        if token:
            # the first line is the token; vslop answers nothing, and a
            # wrong one closes the line (seen as "closed" on the first read)
            self.s.sendall(token.encode("latin-1") + b"\n")
        self.log = open(log, "ab") if log else None
        self.secrets = []     # bytes never written to the log or shown (a SAC password)
        self.held = b""       # log bytes held back: they may be the start of a secret
        self.text = ""        # cleaned output
        self.mark = 0         # say(): where the answer to the last send starts
        self.part = ""        # an escape sequence not yet whole
        self.channel = None   # the SAC command channel sac-login opened
        self.pos = 0          # expects search from here
        self.eof = False
        self.quiet = quiet
        self.t0 = time.time()
        if fresh:
            self._read(0.3, keep=False)

    def _read(self, secs, keep=True):
        """Take what arrives within secs. Returns False once the line closed."""
        if self.eof:
            return False
        end = time.time() + secs
        while True:
            left = end - time.time()
            if left <= 0:
                return True
            self.s.settimeout(min(left, 0.5))
            try:
                d = self.s.recv(65536)
            except socket.timeout:
                continue
            except (ConnectionResetError, ConnectionAbortedError, BrokenPipeError):
                d = b""
            if not d:
                self.eof = True
                return False
            if b"\x1b[6n" in d:
                # a terminal's cursor-position query (BusyBox's shell sends
                # one at each prompt and waits a moment): answer as a
                # terminal would, or the next text sent is taken as the
                # answer and lost (CI, 2026-12-17)
                self.s.sendall(b"\x1b[24;1R")
            if self.log:
                self._log(d)
            if keep:
                # an escape sequence split between two reads is cleaned
                # only once it is whole: hold back a trailing partial one
                t = self.part + d.decode("latin-1")
                self.part = ""
                e = t.rfind("\x1b")
                # a window title (ESC ] ... BEL) can be long and arrive
                # without its end yet; anything else is short
                osc = t.startswith("\x1b]", e)
                limit = 1024 if osc else 32
                whole = _OSC.match(t, e) if osc else _ESC.match(t, e)
                if e >= 0 and len(t) - e < limit and not whole:
                    t, self.part = t[:e], t[e:]
                before = len(self.text)
                self.text += clean(t)
                if self.secrets:
                    self._scrub_text(before)
                if len(self.text) > 4 << 20:          # bound memory: keep the newest 1 MB
                    cut = len(self.text) - (1 << 20)
                    self.text = self.text[cut:]
                    self.pos = max(0, self.pos - cut)

    def _log(self, d):
        """Append to --log with every secret replaced. A secret split
        between two reads is caught by holding back the tail that could
        start one until more arrives (or the line closes)."""
        d = self.held + d
        self.held = b""
        for sec in self.secrets:
            d = d.replace(sec, b"****")
        keep = max((len(x) for x in self.secrets), default=1) - 1
        for k in range(min(keep, len(d)), 0, -1):
            if any(sec.startswith(d[-k:]) for sec in self.secrets):
                d, self.held = d[:-k], d[-k:]
                break
        self.log.write(d)
        self.log.flush()

    def _scrub_text(self, before):
        """Replace secrets in the cleaned text from a little before `before`
        (a secret may straddle two reads) to the end."""
        start = max(0, before - max(len(x) for x in self.secrets))
        tail = self.text[start:]
        for sec in self.secrets:
            tail = tail.replace(sec.decode("latin-1"), "****")
        if tail != self.text[start:]:
            self.text = self.text[:start] + tail
            self.pos = min(self.pos, len(self.text))
            self.mark = min(self.mark, len(self.text))

    def close(self):
        if self.log:
            if self.held:
                self.log.write(self.held)
                self.held = b""
            self.log.close()
            self.log = None
        self.s.close()

    def note(self, msg):
        if not self.quiet:
            print("vslop_serial: %6.1fs %s" % (time.time() - self.t0, msg), file=sys.stderr)

    def tail(self, n=600):
        t = re.sub(r"[ \t]{4,}", "  ", self.text[-4 * n:])
        t = re.sub(r"\n\s*\n+", "\n", t)
        return printable(t[-n:])

    PROMPT = r"[A-Za-z]:\\[^\n>]*>\s*\Z"   # cmd.exe's prompt at the very end of the output

    def wait_for(self, regex, timeout, failon):
        self.run("expect:" + regex, timeout, failon)

    def say(self, data, pace=False):
        """Send, and look for answers only in what comes after it (the
        backlog vslop hands a new client holds older prompts). pace: a few
        bytes at a time, as fast as a person types - Windows' SAC loses
        keys that arrive faster (the start of a long command, on WHP)."""
        self.pos = self.mark = len(self.text)
        if not pace:
            self.s.sendall(data)
            return
        for i in range(0, len(data), 4):
            self.s.sendall(data[i:i + 4])
            self._read(0.01)
        self.pos = self.mark

    def sac_login(self, arg, timeout, failon):
        user, _, pw = arg.partition(":")
        if pw == "env":
            pw = os.environ.get("VSLOP_SAC_PASSWORD", "")
        if len(pw) >= 3:
            # never logged or shown, even if the guest echoes it (short ones
            # would blank out ordinary text, and SAC does not echo anyway)
            self.secrets.append(pw.encode("latin-1"))
        self.say(b"\x1b\t0\r")                 # to the SAC channel, whatever was shown
        self.wait_for(r"SAC>", timeout, failon)
        self.say(b"cmd\r")
        self.wait_for(r"Channel: (Cmd\d+)", timeout, failon)
        name = re.findall(r"Channel: (Cmd\d+)", self.text[self.mark:])[-1]
        self.wait_for(r"SAC>", timeout, failon)
        self.say(("ch -sn %s\r" % name).encode())
        self.wait_for(r"Use any other key to view this channel", timeout, failon)
        self.say(b"\r")
        self.wait_for(r"Username: *\Z", timeout, failon)
        self.say((user + "\r").encode("latin-1"))
        self.wait_for(r"Domain *: *\Z", timeout, failon)
        self.say(b"\r")
        self.wait_for(r"Password: *\Z", timeout, failon)
        self.say((pw + "\r").encode("latin-1"))
        self.wait_for(self.PROMPT + "|Unable to authenticate|failed", timeout, failon)
        if not re.search(self.PROMPT, self.text[self.mark:]):
            raise Fail("SAC login as %s failed" % user)
        # The first line typed into a new channel loses its first 16
        # characters (Windows 11 on WHP, 2026-12-17; later lines arrive
        # whole): give it a line of spaces to lose - what is left is an
        # empty command, and cmd answers with a prompt.
        self.say(b" " * 40 + b"\r", pace=True)
        self.wait_for(self.PROMPT, timeout, failon)
        self.note("logged in to %s as %s" % (name, user))
        self.channel = name

    def close_channel(self):
        """Close the command channel sac-login opened: SAC allows 10, and
        each run would otherwise leave one behind ("maximum number of
        channels has been reached")."""
        name, self.channel = self.channel, None
        if not name or self.eof:
            return
        try:
            self.say(b"exit\r", pace=True)
            self._read(0.5)
            self.say(b"\x1b\t0\r")
            self.wait_for(r"SAC>", 10, None)
            self.say(("ch -cn %s\r" % name).encode())
            self.wait_for(r"SAC>", 10, None)
            self.note("closed %s" % name)
        except (Fail, OSError):
            pass

    def run_cmd(self, cmd, timeout, failon):
        start = len(self.text)
        self.say((cmd + "\r").encode("latin-1"), pace=True)
        self.wait_for(self.PROMPT, timeout, failon)
        out = self.text[start:]
        out = re.sub(self.PROMPT, "", out)
        if out.startswith(cmd):                     # the echo of the command
            out = out[len(cmd):]
        out = re.sub(r"\n\s*\n+", "\n", out).strip("\n")
        print(printable(out))
        sys.stdout.flush()

    def run(self, step, timeout, failon):
        if step.startswith("sac-login:"):
            self.sac_login(step[10:], timeout, failon)
            return
        if step.startswith("run:"):
            self.run_cmd(step[4:], timeout, failon)
            return
        if step.startswith("send:"):
            self.s.sendall(unescape(step[5:]).encode("latin-1"))
            self.note("sent %s" % step[5:])
            return
        if step.startswith("sleep:"):
            self._read(float(step[6:]))
            return
        rx = re.compile(step[7:], re.M) if step != "eof" else None
        fx = re.compile(failon, re.M) if failon else None
        checked = self.pos
        end = time.time() + timeout
        while True:
            if fx:
                m = fx.search(self.text, max(0, checked - 200))
                if m:
                    raise Fail("--failon matched: %r" % m.group(0))
            checked = len(self.text)
            if rx:
                m = rx.search(self.text, self.pos)
                if m:
                    self.pos = m.end()
                    self.note("matched %r" % m.group(0).strip())
                    return
            if self.eof:
                if not rx:
                    self.note("line closed (vslop exited)")
                    return
                raise Fail("line closed before %r" % step[7:])
            left = end - time.time()
            if left <= 0:
                raise Fail("timed out after %gs waiting for %s" % (timeout, "the line to close" if not rx else repr(step[7:])))
            self._read(min(left, 0.25))


def main(argv):
    args, steps = [], []
    opts = {"--timeout": "300", "--failon": FAILON, "--log": None, "--token": None}
    flags = set()
    i = 1
    while i < len(argv):
        a = argv[i]
        if a in opts and i + 1 < len(argv):
            opts[a] = argv[i + 1]
            i += 2
            continue
        if a in ("--fresh", "--quiet"):
            flags.add(a)
        elif a in ("-h", "--help"):
            print(__doc__.strip())
            return 0
        else:
            args.append(a)
        i += 1
    if len(args) < 2:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    target, steps = args[0], args[1:]
    try:
        steps = expand(steps)
        timeout = float(opts["--timeout"])
        if opts["--failon"]:
            re.compile(opts["--failon"])
        for s in steps:
            if s.startswith("expect:"):
                re.compile(s[7:])
            if s.startswith("sac-login:") and s[10:].partition(":")[2] not in ("", "env"):
                print("vslop_serial: note: a password on the command line is visible to other users "
                      "(process lists); prefer sac-login:USER:env with $VSLOP_SAC_PASSWORD", file=sys.stderr)
    except (ValueError, re.error) as e:
        print("vslop_serial: %s" % e, file=sys.stderr)
        return 2
    try:
        token = opts["--token"]
        if token == "env":
            token = os.environ.get("VSLOP_SERIAL_TOKEN", "")
        if token and not re.match(r"^[A-Za-z0-9._~+/=-]{8,128}$", token):
            raise OSError("--token: 8 to 128 of A-Z a-z 0-9 . _ ~ + / = -")
        if target.startswith("mgr:"):
            addr, mtok = mgr_lookup(target[4:])
            token = token or mtok
        else:
            addr = target
        line = Line(addr, opts["--log"], "--fresh" in flags, "--quiet" in flags, token)
    except OSError as e:
        print("vslop_serial: %s" % e, file=sys.stderr)
        return 2
    try:
        for s in steps:
            line.run(s, timeout, opts["--failon"])
        return 0
    except Fail as e:
        print("vslop_serial: %s; last output:\n%s" % (e, line.tail()), file=sys.stderr)
        return 1
    except OSError as e:
        print("vslop_serial: %s" % e, file=sys.stderr)
        return 2
    finally:
        line.close_channel()
        line.close()


if __name__ == "__main__":
    sys.exit(main(sys.argv))
