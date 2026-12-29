#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""A stand-in for vslop for tests/test_mgr.py: prints its arguments and its
VSLOP_* environment variables (and any holding "token"), and with -control
serves the control port's login and "poweroff". -m 1: exit 3
at once; -m 2: refuse poweroff (the manager must terminate it); -create P MB:
make the file and exit. -serial tcp:A:P[,token=T]: says "fake serial
hello" to each client (after its token line, if T).
Like vslop since serial tokens, it holds "pipe:NAME[,token=SECRET]" (the
manager looks for that before giving -serial a token), and like vslop
since the default TPM, "-tpm none: no TPM" (the manager then checks the
default DISK.tpm file as it would a -tpm FILE)."""
import json
import os
import socket
import sys
import threading
import time

a = sys.argv[1:]
print("fake vslop args: " + json.dumps(a), flush=True)
print("fake vslop env: " + json.dumps({k: v for k, v in sorted(os.environ.items())
                                       if k.startswith("VSLOP_") or "token" in v}), flush=True)
opt = {a[i]: a[i + 1] for i in range(len(a) - 1) if a[i].startswith("-")}
if "-create" in opt:
    with open(a[a.index("-create") + 1], "wb") as f:
        f.truncate(int(a[a.index("-create") + 2]) << 20)
    print("created", flush=True)
    sys.exit(0)
if opt.get("-m") == "1":
    sys.exit(3)


def serial(spec):
    addr, _, tok = spec[4:].partition(",token=")
    host, port = addr.rsplit(":", 1)
    ls = socket.socket()
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind((host, int(port)))
    ls.listen(1)
    while True:
        s, _ = ls.accept()
        if tok and s.makefile("rb").readline().decode().strip() != tok:
            s.close()
            continue
        s.sendall(b"fake serial hello\r\n")
        time.sleep(0.5)
        s.close()


if opt.get("-serial", "").startswith("tcp:"):
    threading.Thread(target=serial, args=(opt["-serial"],), daemon=True).start()
if "-control" in opt:
    addr, tok = opt["-control"].split(",token=")
    host, port = addr.rsplit(":", 1)
    ls = socket.socket()
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind((host, int(port)))
    ls.listen(1)
    print("control: listening", flush=True)
    while True:
        s, _ = ls.accept()
        f = s.makefile("rb")
        if f.readline().decode().strip() != tok:
            s.sendall(b"ERR wrong token\n"); s.close(); continue
        s.sendall(b"OK vslop\n")
        for line in f:
            if line.strip() == b"poweroff" and opt.get("-m") != "2":
                s.sendall(b"OK poweroff\n")
                s.close()
                print("powered off", flush=True)
                sys.exit(0)
            s.sendall(b"ERR no\n")
        s.close()
while True:
    time.sleep(1)
