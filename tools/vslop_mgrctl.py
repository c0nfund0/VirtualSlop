#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Client for tools/vslop_mgr.py, the host's vslop instance manager.
Standard library only.

  vslop_mgrctl.py HOST:PORT TOKEN COMMAND [ARGS...]

HOST:PORT: where the manager listens; from inside a vslop guest with
-net user (not nohost), 10.0.2.2:5599. "env" for either reads $VSLOP_MGR /
$VSLOP_MGR_TOKEN instead (keeps the token off the command line).

Commands:
  upload FILE                       store a vslop build; prints its SHA256
  deploy FILE NAME [VAR=VALUE...] [-- ARG...]
                                    upload FILE and start it as NAME; adds
                                    -control auto if ARGs have no -control
  start NAME BUILD [VAR=VALUE...] [-- ARG...]
                                    BUILD: SHA256, an 8+ digit prefix, or latest
                                    VAR=VALUE: the instance's environment,
                                    VSLOP_DEBUG=WORDS and VSLOP_GPUP_* only
                                    (the manager's help lists the rules)
  stop NAME | kill NAME | log NAME [BYTES] | list | builds | files
  rmbuild SHA | rminst NAME | help
  token NAME                        NAME's control and serial tokens ("list"
                                    shows none; managers before 2026-12-19
                                    lack this command and show them in list)
  serial NAME STEP... [OPTION...]   wait on / talk to NAME's serial line
                                    (-serial tcp:auto): tools/vslop_serial.py
                                    with mgr:NAME, e.g. serial w11 windows-ready
ARGs are vslop's, as on a command line here; file names are absolute
host paths, images:REL, disks:REL, or relative to the instance's folder.
Example:
  vslop_mgrctl.py env env deploy build/vslop.exe w11 -- -bios images:OVMF.fd \\
      -m 8192 -smp 2 -usb -net user -hda disks:w11.vdi -cdrom images:w11.iso
then drive it with tools/vslop_ctl.py 10.0.2.2:PORT TOKEN ... (PORT and
TOKEN from the "started" line, or "token NAME"). Exit status: 0 done, 1
ERR, 2 no connection or wrong token.
"""
import hashlib
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from vslop_ctl import Ctl, CtlError   # noqa: E402  same protocol


def quote(a):
    """One argument for the manager's quoting: '...' or "...", no escapes."""
    if a and not re.search(r"[\s'\"]", a):
        return a
    if "'" not in a:
        return "'" + a + "'"
    if '"' not in a:
        return '"' + a + '"'
    raise CtlError("an argument may not hold both ' and \": %r" % a)


def upload(c, path):
    with open(path, "rb") as f:
        data = f.read()
    sha = hashlib.sha256(data).hexdigest()
    kind, text, _ = c.cmd("upload %s %d" % (sha, len(data)))
    if kind == "OK" and text.startswith("exists"):
        return sha, "exists"
    if kind != "OK" or not text.startswith("send"):
        raise CtlError("%s %s" % (kind, text))
    c.s.sendall(data)
    raw = c.f.readline().decode("latin-1").rstrip("\r\n")
    if not raw.startswith("OK"):
        raise CtlError(raw)
    return sha, "stored"


def main(argv):
    if len(argv) < 4:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    addr, token, cmd, rest = argv[1], argv[2], argv[3], argv[4:]
    if addr == "env":
        addr = os.environ.get("VSLOP_MGR", "10.0.2.2:5599")
    if token == "env":
        token = os.environ.get("VSLOP_MGR_TOKEN", "")
    if cmd == "serial" and rest:               # runs locally; the manager only gives the port
        import vslop_serial
        os.environ["VSLOP_MGR"], os.environ["VSLOP_MGR_TOKEN"] = addr, token
        return vslop_serial.main(["vslop_serial.py", "mgr:" + rest[0]] + rest[1:])
    try:
        c = Ctl(addr, token, timeout=120)
        if cmd == "upload" and len(rest) == 1:
            sha, how = upload(c, rest[0])
            print("%s %s" % (sha, how))
            return 0
        if cmd in ("start", "deploy") and len(rest) >= 2:
            name, first = rest[0], rest[1]
            if cmd == "deploy":                 # deploy FILE NAME, start NAME BUILD
                name, first = first, name
            args, env = rest[2:], []
            while args and args[0] != "--" and not args[0].startswith("-"):
                env.append(args.pop(0))
            if args and args[0] == "--":
                args = args[1:]
            if cmd == "deploy":
                first, how = upload(c, first)
                print("build %s %s" % (first, how))
                if "-control" not in args:
                    args = args + ["-control", "auto"]
            line = "start %s %s %s" % (name, first, " ".join(quote(a) for a in env + args))
            kind, text, _ = c.cmd(line.rstrip())
            print(("%s %s" % (kind, text)).rstrip(), file=sys.stdout if kind == "OK" else sys.stderr)
            return 0 if kind == "OK" else 1
        kind, text, data = c.cmd(" ".join([cmd] + rest))
        if kind == "DATA":
            sys.stdout.buffer.write(data)
            sys.stdout.flush()
            return 0
        print(("%s %s" % (kind, text)).rstrip(), file=sys.stdout if kind == "OK" else sys.stderr)
        return 0 if kind == "OK" else 1
    except (CtlError, OSError) as e:
        print("vslop_mgrctl: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
