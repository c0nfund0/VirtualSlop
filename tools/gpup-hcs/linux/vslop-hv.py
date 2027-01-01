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
  vslop-hv.py sign-file HASH KEY CERT MODULE [DEST]
                             kernel's sign-file / kmodsign arguments (DKMS's
                             sign_file): the host signs MODULE's SHA-256
                             with the VM's key in the host TPM (type 3
                             "sign", 6.10) and this appends the PKCS#7,
                             struct module_signature and the marker. KEY is
                             not read (the key is in the host's TPM); HASH
                             is ignored, it is always SHA-256 (the kernel
                             accepts it whatever CONFIG_MODULE_SIG_HASH).
                             An existing signature is replaced.
Exit code 0 on success, 2 when the host is not there. Standard library only.
"""
import hashlib
import os
import socket
import struct
import sys

HOST_CID = 2
LOG_PORT = 50123
SHOT_PORT = 50124
MAX_ITEM = 32 << 20


def connect(port, timeout=10.0):
    tcp = os.environ.get("VSLOP_HV_TCP")  # tests: the probe's TCP stand-in
    if tcp and port == SHOT_PORT:
        return socket.create_connection(("127.0.0.1", int(tcp)), timeout)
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


MARKER = b"~Module signature appended~\n"
MAX_MODULE = 512 << 20
MAX_P7 = 8192


def unsigned_part(data):
    """the module without an appended signature (sign-file's layout)"""
    if not data.endswith(MARKER):
        return data
    end = len(data) - len(MARKER)
    if end < 12:
        raise ValueError("signature trailer cut short")
    info = data[end - 12:end]
    (sig_len,) = struct.unpack(">I", info[8:12])
    if info[2] != 2 or sig_len == 0 or sig_len > end - 12:
        raise ValueError("unknown signature trailer")
    return data[:end - 12 - sig_len]


def host_sign(digest):
    with connect(SHOT_PORT, 60.0) as s:
        item(s, 3, "sign", digest)
        h = recv_all(s, 8)
        if h[:4] != b"VSR1" or struct.unpack("<I", h[4:])[0] != 1:
            raise OSError("bad answer from the host")
        nl, dl = struct.unpack("<II", recv_all(s, 8))
        if nl > 64 or dl > MAX_P7:
            raise OSError("bad answer from the host")
        name = recv_all(s, nl)
        data = recv_all(s, dl)
    if name == b"error":
        raise OSError("the host refused: " + data.decode("ascii", "replace")[:80])
    if name != b"pkcs7" or len(data) < 64 or data[0] != 0x30:
        raise OSError("bad answer from the host")
    return data


def do_sign_file(args):
    if args[:1] in (["-d"], ["-p"]):
        print("vslop-hv: sign-file: -d and -p are not supported", file=sys.stderr)
        return 1
    if len(args) not in (4, 5):
        print(__doc__, file=sys.stderr)
        return 1
    hash_algo, _key, _cert, module = args[:4]
    dest = args[4] if len(args) == 5 else module
    with open(module, "rb") as f:
        data = f.read(MAX_MODULE + 1)
    if len(data) > MAX_MODULE:
        print("vslop-hv: %s is too large" % module, file=sys.stderr)
        return 1
    body = unsigned_part(data)
    p7 = host_sign(hashlib.sha256(body).digest())
    trailer = struct.pack(">BBBBB3xI", 0, 0, 2, 0, 0, len(p7)) + MARKER
    d = os.path.dirname(os.path.abspath(dest))
    tmp = os.path.join(d, ".%s.vslop-sign.%d" % (os.path.basename(dest), os.getpid()))
    mode = os.stat(module).st_mode & 0o777
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(body + p7 + trailer)
        os.replace(tmp, dest)
    except BaseException:
        os.unlink(tmp)
        raise
    if hash_algo.lower() != "sha256":
        print("vslop-hv: signed %s with sha256 (asked: %s; the kernel accepts both)" %
              (dest, hash_algo))
    return 0


def main(a):
    try:
        if a[:1] == ["log"]:
            return do_log()
        if a[:1] == ["send"] and len(a) == 3:
            return do_send(a[1], a[2])
        if a[:1] == ["fetch"] and len(a) == 2:
            return do_fetch(a[1])
        if a[:1] == ["sign-file"]:
            return do_sign_file(a[1:])
    except (OSError, EOFError, ValueError) as e:
        print("vslop-hv: %s" % e, file=sys.stderr)
        return 2
    print(__doc__, file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
