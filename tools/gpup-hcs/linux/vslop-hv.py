#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""vslop-hv - a Linux guest's side of gpup_hcs_probe's HvSocket services
(docs/GPUP_PLAN.md 6.2). AF_VSOCK to the host (CID 2); Hyper-V maps port N
to the service id N-facb-11e6-bd58-64006a7986d3 the probe listens on.

  vslop-hv.py log            stdin, line by line, to port 50123 (the run
                             log's "hv|" lines); also echoed to stdout
  vslop-hv.py send NAME FILE a text file to port 50124 (hvshot's "VSH1"
                             item, type 1): the host writes it to --out
  vslop-hv.py fetch DIR      the files of the probe's --in folder (type 3
                             "files") into DIR, plain names only
Exit code 0 on success, 2 when the host is not there. Standard library only.
"""
import os
import socket
import struct
import sys

HOST_CID = 2
LOG_PORT = 50123
SHOT_PORT = 50124
MAX_ITEM = 32 << 20


def connect(port, timeout=10.0):
    s = socket.socket(socket.AF_VSOCK, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect((HOST_CID, port))
    return s


def recv_all(s, n):
    b = bytearray()
    while len(b) < n:
        c = s.recv(min(65536, n - len(b)))
        if not c:
            raise EOFError("host closed")
        b += c
    return bytes(b)


def item(s, typ, name, data):
    nb = name.encode()[:64]
    s.sendall(b"VSH1" + struct.pack("<III", typ, len(nb), len(data)) + nb + data)


def plain(name):
    return (0 < len(name) <= 64 and not name.startswith(".") and
            all(c.isascii() and (c.isalnum() or c in ".-_") for c in name))


def do_log():
    try:
        s = connect(LOG_PORT)
        s.settimeout(None)
    except OSError as e:
        print("vslop-hv: no host log (%s)" % e, file=sys.stderr)
        s = None
    for line in sys.stdin.buffer:
        sys.stdout.buffer.write(line)
        sys.stdout.flush()
        if s:
            try:
                s.sendall(line)
            except OSError:
                s = None
    return 0 if s else 2


def do_send(name, path):
    with open(path, "rb") as f:
        data = f.read(MAX_ITEM + 1)
    if len(data) > MAX_ITEM:
        data = data[:MAX_ITEM]
    with connect(SHOT_PORT) as s:
        item(s, 1, name, data)
    return 0


def do_fetch(dest):
    # root-only: the folder may carry a private key (MOK.priv, 6.9)
    os.umask(0o077)
    os.makedirs(dest, exist_ok=True)
    os.chmod(dest, 0o700)
    got = 0
    with connect(SHOT_PORT, 60.0) as s:
        item(s, 3, "files", b"")
        h = recv_all(s, 8)
        if h[:4] != b"VSR1":
            return 2
        (n,) = struct.unpack("<I", h[4:])
        for _ in range(min(n, 32)):
            nl, dl = struct.unpack("<II", recv_all(s, 8))
            if nl > 64 or dl > MAX_ITEM:
                return 2
            name = recv_all(s, nl).decode("utf-8", "replace")
            data = recv_all(s, dl)
            if not plain(name) or not data:
                continue
            tmp = os.path.join(dest, "." + name + ".tmp")
            with open(tmp, "wb") as f:
                f.write(data)
            os.replace(tmp, os.path.join(dest, name))
            got += 1
    print("vslop-hv: fetched %d file(s) into %s" % (got, dest))
    return 0


def main(a):
    try:
        if a[:1] == ["log"]:
            return do_log()
        if a[:1] == ["send"] and len(a) == 3:
            return do_send(a[1], a[2])
        if a[:1] == ["fetch"] and len(a) == 2:
            return do_fetch(a[1])
    except (OSError, EOFError) as e:
        print("vslop-hv: %s" % e, file=sys.stderr)
        return 2
    print(__doc__, file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
