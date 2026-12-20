#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Runs one vslop with a control port and drives it through a list of steps,
for tests/compat (make_fixtures.sh writes the fixtures with an old vslop,
tests/test_compat.sh loads them with this one). Standard library only.

  compat_run.py VSLOP LOG STEPS... -- VSLOP-OPTIONS...

Each step is one argument:
  cmd LINE     a control-port command; the reply must be OK or DATA
  err LINE     a command whose reply must be ERR
  text REGEX   the text screen (control "text") matches REGEX within 20 s
  reply REGEX  the last command's reply text matches REGEX
  save FILE    the last command's reply text into FILE
  sleep SEC
The machine is switched off (poweroff) after the last step. Exit 0 when
every step passed; the reason on stdout otherwise. vslop gets -display
none and -control 127.0.0.1:PORT,token=... (a free port, a token made up
here, never written anywhere) in front of the options.
"""
import os
import re
import secrets
import socket
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import vslop_ctl  # noqa: E402


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def main():
    argv = sys.argv[1:]
    if "--" not in argv or argv.index("--") < 2:
        print(__doc__)
        return 2
    cut = argv.index("--")
    exe, log, steps, opts = argv[0], argv[1], argv[2:cut], argv[cut + 1:]
    port, tok = free_port(), secrets.token_hex(16)
    with open(log, "w") as lf:
        vm = subprocess.Popen([exe, "-display", "none", "-control", "127.0.0.1:%d,token=%s" % (port, tok)] + opts,
                              stdin=subprocess.DEVNULL, stdout=lf, stderr=subprocess.STDOUT)
    ctl = None
    for _ in range(100):
        if vm.poll() is not None:
            print("FAIL: vslop ended at start (exit %d; log %s)" % (vm.returncode, log))
            return 1
        try:
            ctl = vslop_ctl.Ctl("127.0.0.1:%d" % port, tok)
            break
        except Exception:
            time.sleep(0.1)
    if ctl is None:
        vm.kill()
        print("FAIL: no control port (log %s)" % log)
        return 1
    last = ""

    def cmd(line):
        kind, text, data = ctl.cmd(line)
        return kind, (data.decode("utf-8", "replace") if data else text or "")
    try:
        for st in steps:
            what, _, arg = st.partition(" ")
            if what in ("cmd", "err"):
                kind, last = cmd(arg)
                if (kind == "ERR") != (what == "err"):
                    print("FAIL: %r answered %s %s" % (arg, kind, last))
                    return 1
            elif what == "reply":
                if not re.search(arg, last):
                    print("FAIL: reply %r does not match %r" % (last, arg))
                    return 1
            elif what == "text":
                end = time.time() + 20
                while True:
                    kind, last = cmd("text")
                    if kind == "DATA" and re.search(arg, last):
                        break
                    if time.time() > end:
                        print("FAIL: the screen never showed %r; it shows:\n%s" % (arg, last.rstrip()))
                        return 1
                    time.sleep(0.2)
            elif what == "save":
                with open(arg, "w") as f:
                    f.write(last)
            elif what == "sleep":
                time.sleep(float(arg))
            else:
                print("FAIL: unknown step %r" % st)
                return 2
        cmd("poweroff")
        vm.wait(20)
        return 0
    finally:
        if vm.poll() is None:
            vm.kill()
            vm.wait()


if __name__ == "__main__":
    sys.exit(main())
