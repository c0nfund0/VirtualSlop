#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# tools/ovmf.lock: the pins for the OVMF firmware the releases ship.
#
# Grammar (one directive per line, '#' starts a comment):
#   edk2 TAG COMMIT URL            the EDK2 source (same defaults as tools/build_ovmf.sh)
#   fetch NAME SHA256 URL          a downloaded file, SHA-256-verified into the target dir
#   git NAME COMMIT URL            a source tree fetched from git by commit; the
#                                  fetched commit must be COMMIT (forge-generated
#                                  archives change their bytes, so no SHA-256 of one)
#   cert-extract NAME SHA256 DEB VARS OWNER
#                                  a certificate taken from a variable store inside a
#                                  downloaded .deb (DEB/VARS are names under that deb);
#                                  OWNER is the signature-list owner GUID
#   artifact NAME SHA256           an expected release artifact hash (build/ovmf/NAME)
#
# Subcommands:
#   ovmf_lock.py fetch DIR         download and verify everything (fetch + cert-extract)
#   ovmf_lock.py unpack-tool DIR   the pinned virt-firmware tree into DIR/virt-firmware-COMMIT/
#   ovmf_lock.py verify-artifacts DIR   every artifact line must match DIR/NAME
#   ovmf_lock.py check                 lock file is well-formed
#
# Like tools/third_party.lock: never "latest"; update a line only in its own
# commit, with where the hash was checked noted in the comment above it.
import hashlib, io, os, re, shutil, struct, subprocess, sys, tarfile, tempfile, uuid, zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOCK = os.path.join(ROOT, "tools", "ovmf.lock")

def die(msg):
    sys.stderr.write("ovmf_lock.py: %s\n" % msg)
    sys.exit(1)

def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()

def parse():
    pins = {"edk2": None, "fetch": [], "git": [], "cert_extract": [], "artifact": []}
    for n, line in enumerate(open(LOCK), 1):
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        p = line.split()
        if p[0] == "edk2":
            if len(p) != 4: die("line %d: edk2 TAG COMMIT URL" % n)
            pins["edk2"] = p[1:]
        elif p[0] == "fetch":
            if len(p) != 4: die("line %d: fetch NAME SHA256 URL" % n)
            pins["fetch"].append(p[1:])
        elif p[0] == "git":
            if len(p) != 4 or not re.fullmatch(r"[0-9a-f]{40}", p[2]) or not p[3].startswith("https://"):
                die("line %d: git NAME COMMIT(40 hex) https-URL" % n)
            pins["git"].append(p[1:])
        elif p[0] == "cert-extract":
            if len(p) != 6: die("line %d: cert-extract NAME SHA256 DEB VARS OWNER" % n)
            pins["cert_extract"].append(p[1:])
        elif p[0] == "artifact":
            if len(p) != 3: die("line %d: artifact NAME SHA256" % n)
            pins["artifact"].append(p[1:])
        else:
            die("line %d: unknown directive %r" % (n, p[0]))
    if not pins["edk2"]: die("no edk2 line")
    return pins

def download(url, dest):
    if os.path.exists(dest):
        return
    subprocess.run(["curl", "-fsSL", "-o", dest, url], check=True)

def fetch(dirpath):
    pins = parse()
    os.makedirs(dirpath, exist_ok=True)
    for name, sha, url in pins["fetch"]:
        dest = os.path.join(dirpath, name)
        if not os.path.exists(dest):
            download(url, dest)
        got = sha256_file(dest)
        if got != sha:
            die("fetch %s: sha256 %s, lock says %s (delete %s and retry)" % (name, got, sha, dest))
        print("ok %s %s" % (name, sha))
    # certs extracted from a pinned deb's variable store
    debs = {}
    for name, sha, deb, varstore, owner in pins["cert_extract"]:
        if deb not in debs:
            entry = [f for f in pins["fetch"] if f[0] == deb]
            if not entry: die("cert-extract %s: no fetch line for %s" % (name, deb))
            debs[deb] = os.path.join(dirpath, deb)
        dest = os.path.join(dirpath, name)
        if os.path.exists(dest) and sha256_file(dest) == sha:
            print("ok %s %s" % (name, sha)); continue
        cert = extract_cert(debs[deb], varstore, owner)
        got = hashlib.sha256(cert).hexdigest()
        if got != sha: die("cert-extract %s: sha256 %s, lock says %s" % (name, got, sha))
        with open(dest, "wb") as f: f.write(cert)
        print("ok %s %s" % (name, sha))

def extract_cert(deb, varstore, owner):
    """Pull one X.509 cert (by signature-list owner GUID) out of a variable
    store (PK/KEK/db style) inside a .deb, without installing anything."""
    with tempfile.TemporaryDirectory() as t:
        subprocess.run(["dpkg-deb", "-x", deb, t], check=True)
        path = None
        for base, _, files in os.walk(t):
            for f in files:
                if f == varstore:
                    path = os.path.join(base, f)
        if not path: die("cert-extract: %s not in %s" % (varstore, deb))
        data = open(path, "rb").read()
    want = uuid.UUID(owner).bytes_le
    store = find_varstore(data)
    # EFI_AUTHENTICATED_VARIABLE_HEADER (60 bytes) + UCS-16 name + data
    off = 0
    while off + 60 <= len(store):
        if store[off:off + 2] != b"\xaa\x55":  # StartId
            break
        nsize, dsize = struct.unpack_from("<II", store, off + 36)
        name = store[off + 60:off + 60 + nsize].decode("utf-16-le", "replace").rstrip("\x00")
        dstart = off + 60 + nsize
        if name in ("PK", "KEK", "db", "dbx"):
            data_blob = store[dstart:dstart + dsize]
            cert = find_in_siglists(data_blob, want)
            if cert is not None:
                return cert
        off = (dstart + dsize + 3) & ~3
    die("cert-extract: owner %s not found in %s" % (owner, varstore))

def find_in_siglists(data, want):
    # EFI_SIGNATURE_LIST: type guid(16) + listsize(4) + hdrsize(4) + sigsize(4),
    # entries: owner guid(16) + signature
    x509 = uuid.UUID("a5c059a1-94e4-4aa7-87b5-ab155c2bf072").bytes_le
    off = 0
    while off + 28 <= len(data):
        lsize, hsize, ssize = struct.unpack_from("<III", data, off + 16)
        if lsize == 0 or off + lsize > len(data): break
        if data[off:off + 16] == x509:
            p = off + 28 + hsize
            while p + ssize <= off + lsize:
                if data[p:p + 16] == want:
                    return data[p + 16:p + ssize]
                p += ssize
        off += lsize
    return None

def find_varstore(fv):
    # EFI_FIRMWARE_VOLUME_HEADER: zero vector(16) + fs guid(16) + len(8) +
    # sig(4) + attr(4) + hdrlen(2) + checksum(2) + extoff(2) + rsvd(1) + rev(1)
    # + block map; an ext header (FvName guid + size) may follow the header.
    if fv[40:44] != b"_FVH": die("not a firmware volume")
    hdrlen, _checksum, extoff = struct.unpack_from("<HHH", fv, 48)
    start = hdrlen
    if extoff:
        extsize = struct.unpack_from("<I", fv, extoff + 16)[0]
        start = (extoff + extsize + 7) & ~7
    # skip the VARIABLE_STORE_HEADER (guid + size + format + state) and any
    # padding up to the first variable (StartId 0x55AA)
    for off in range(start, start + 32, 4):
        if fv[off:off + 2] == b"\xaa\x55":
            return fv[off:]
    die("no variable store header found")

def unpack_tool(dirpath):
    pins = parse()
    entries = [g for g in pins["git"] if g[0] == "virt-firmware"]
    if not entries: die("no git virt-firmware line")
    name, commit, url = entries[0]
    dest = os.path.join(dirpath, "%s-%s" % (name, commit))
    with tempfile.TemporaryDirectory() as tmp:
        repo = os.path.join(tmp, "repo")
        git = ["git", "-C", repo, "-c", "protocol.version=2", "-c", "fetch.fsckObjects=true"]
        subprocess.run(["git", "init", "-q", repo], check=True)
        if subprocess.run(git + ["fetch", "-q", "--depth", "1", "--no-tags", url, commit]).returncode:
            die("git %s: fetching %s from %s failed" % (name, commit, url))
        got = subprocess.run(git + ["rev-parse", "--verify", "FETCH_HEAD^{commit}"],
                             stdout=subprocess.PIPE, universal_newlines=True, check=True).stdout.strip()
        if got != commit: die("git %s: got commit %s, lock says %s" % (name, got, commit))
        tree = os.path.join(tmp, "tree")
        os.mkdir(tree)
        tarball = subprocess.run(git + ["archive", "--format=tar", commit], stdout=subprocess.PIPE, check=True).stdout
        with tarfile.open(fileobj=io.BytesIO(tarball)) as t: t.extractall(tree, filter="data")
        if os.path.exists(dest): shutil.rmtree(dest)
        shutil.move(tree, dest)
    print("ok %s %s" % (name, commit))

def verify_artifacts(dirpath):
    pins = parse()
    bad = 0
    for name, sha in pins["artifact"]:
        path = os.path.join(dirpath, name)
        if not os.path.exists(path):
            print("MISSING %s" % name); bad += 1; continue
        got = sha256_file(path)
        if got != sha:
            print("MISMATCH %s: %s != %s" % (name, got, sha)); bad += 1
        else:
            print("ok %s %s" % (name, sha))
    if bad: die("%d artifact(s) failed verification" % bad)

def check():
    pins = parse()
    print("ok: edk2 %s %s" % (pins["edk2"][0], pins["edk2"][1]))
    for name, sha, url in pins["fetch"]: print("ok fetch %s %s" % (name, sha))
    for name, commit, url in pins["git"]: print("ok git %s %s" % (name, commit))
    for name, sha, deb, vs, owner in pins["cert_extract"]: print("ok cert %s %s (from %s)" % (name, sha, deb))
    for name, sha in pins["artifact"]: print("ok artifact %s %s" % (name, sha))

def main():
    if len(sys.argv) < 2: die(__doc__)
    cmd = sys.argv[1]
    if cmd == "check": check()
    elif cmd == "fetch": fetch(sys.argv[2])
    elif cmd == "unpack-tool": unpack_tool(sys.argv[2])
    elif cmd == "verify-artifacts": verify_artifacts(sys.argv[2])
    else: die("unknown command %r" % cmd)

if __name__ == "__main__":
    main()
