#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Smoke test of a vslop build on a real hypervisor, driven only through the
control port, so it runs the same on Windows/WHP (the self-hosted runner,
.github/workflows/whp-bench.yml) and Linux/KVM (no window, no terminal
needed):

  whp_smoke.py VSLOP BOOTDEMO_IMG [SECONDS]

Boots bootdemo.img with -display none, waits for its banner on the text
screen, types keys and waits for their echo, then powers the machine off
and checks vslop exits. Exit status 0 = pass. Standard library only.
"""
import os
import secrets
import socket
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools"))
from vslop_ctl import Ctl, CtlError  # noqa: E402


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    vslop, img = argv[1], argv[2]
    limit = float(argv[3]) if len(argv) > 3 else 60
    port, token = free_port(), secrets.token_hex(16)
    cmd = [vslop, "-fda", img, "-display", "none", "-control", "127.0.0.1:%d,token=%s" % (port, token)]
    log = open("whp-smoke-vslop.log", "wb")
    p = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
    end = time.time() + limit
    step = "connect to the control port"
    try:
        c = None
        while c is None:
            if p.poll() is not None:
                raise CtlError("vslop exited (%d) before its control port answered" % p.returncode)
            try:
                c = Ctl("127.0.0.1:%d" % port, token, timeout=10)
            except CtlError:
                if time.time() > end:
                    raise
                time.sleep(0.5)

        def wait_text(want):
            while True:
                kind, _, data = c.cmd("text")
                if kind == "DATA" and want in data.decode("latin-1"):
                    return
                if time.time() > end:
                    raise CtlError("no %r on the screen; it shows:\n%s" % (want, (data or b"").decode("latin-1")))
                time.sleep(0.5)

        step = "boot to the banner"
        wait_text("vslop test OK")
        step = "type keys"
        kind, text, _ = c.cmd("keys XYZ")
        if kind != "OK":
            raise CtlError("keys: %s %s" % (kind, text))
        wait_text("XYZ")
        step = "power off"
        c.cmd("poweroff")
        try:
            p.wait(timeout=20)
        except subprocess.TimeoutExpired:
            raise CtlError("vslop still running 20 s after poweroff")
        print("PASS: %s booted bootdemo.img, took keys, powered off (exit %d)" % (vslop, p.returncode))
        return 0
    except (CtlError, OSError) as e:
        print("FAIL at '%s': %s (vslop's output: whp-smoke-vslop.log)" % (step, e))
        return 1
    finally:
        if p.poll() is None:
            p.kill()
            p.wait()
        log.close()


if __name__ == "__main__":
    sys.exit(main(sys.argv))
