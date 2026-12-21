#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Checks on the OVMF release artifacts, driven by tests/test_ovmf_package.sh:
#
#   ovmf_check.py lock                 tools/ovmf.lock is well-formed
#   ovmf_check.py vars VARSFILE        the ms variable store: 540672-byte store,
#                                      SecureBoot=1, and the pinned certificates
#                                      (tools/ovmf.lock) in PK/KEK/db
#   ovmf_check.py artifacts DIR        every artifact line matches DIR/NAME
import hashlib, os, struct, sys, uuid

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import ovmf_lock  # noqa: E402

def siglist_certs(blob):
    """{owner_guid: cert_sha256} for every X.509 entry in the signature lists."""
    x509 = uuid.UUID("a5c059a1-94e4-4aa7-87b5-ab155c2bf072").bytes_le
    out = []
    off = 0
    while off + 28 <= len(blob):
        lsize, hsize, ssize = struct.unpack_from("<III", blob, off + 16)
        if lsize == 0 or off + lsize > len(blob):
            break
        if blob[off:off + 16] == x509:
            p = off + 28 + hsize
            while p + ssize <= off + lsize:
                owner = str(uuid.UUID(bytes_le=blob[p:p + 16]))
                out.append((owner, hashlib.sha256(blob[p + 16:p + ssize]).hexdigest()))
                p += ssize
        off += lsize
    return out

def read_vars(path):
    data = open(path, "rb").read()
    if len(data) != 540672:
        sys.stderr.write("ovmf_check: %s is %d bytes, not the 540672-byte 4M store\n" % (path, len(data)))
        sys.exit(1)
    store = ovmf_lock.find_varstore(data)
    variables = {}
    off = 0
    while off + 60 <= len(store):
        if store[off:off + 2] != b"\xaa\x55":
            break
        nsize, dsize = struct.unpack_from("<II", store, off + 36)
        name = store[off + 60:off + 60 + nsize].decode("utf-16-le", "replace").rstrip("\x00")
        variables[name] = store[off + 60 + nsize:off + 60 + nsize + dsize]
        off = (off + 60 + nsize + dsize + 3) & ~3
    return variables

def check_vars(path):
    pins = ovmf_lock.parse()
    cert_sha = {}
    for name, sha, url in pins["fetch"]:
        if name.endswith((".crt", ".der")):
            cert_sha[sha] = name
    for name, sha, deb, varstore, owner in pins["cert_extract"]:
        cert_sha[sha] = name
    v = read_vars(path)
    for need in ("PK", "KEK", "db"):
        if need not in v:
            sys.stderr.write("ovmf_check: no %s in %s\n" % (need, path)); sys.exit(1)
    sb = v.get("SecureBootEnable", v.get("SecureBoot", b""))
    if sb != b"\x01":
        sys.stderr.write("ovmf_check: SecureBoot is not 1 in %s\n" % path); sys.exit(1)
    got = {n: siglist_certs(v[n]) for n in ("PK", "KEK", "db")}
    # every pinned cert must be enrolled in PK, KEK or db
    for sha, name in cert_sha.items():
        where = [n for n in got if sha in [h for _, h in got[n]]]
        if not where:
            sys.stderr.write("ovmf_check: pinned cert %s (%s) not in PK/KEK/db of %s\n" % (name, sha[:16], path))
            sys.exit(1)
        print("ok %s in %s" % (name, ",".join(where)))
    print("ok %s: 540672-byte store, SecureBoot=1, %d pinned certs enrolled" % (path, len(cert_sha)))

def main():
    if len(sys.argv) < 3:
        sys.stderr.write(__doc__); sys.exit(1)
    if sys.argv[1] == "lock":
        ovmf_lock.check()
    elif sys.argv[1] == "vars":
        check_vars(sys.argv[2])
    elif sys.argv[1] == "artifacts":
        ovmf_lock.verify_artifacts(sys.argv[2])
    else:
        sys.stderr.write(__doc__); sys.exit(1)

if __name__ == "__main__":
    main()
