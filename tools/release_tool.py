#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Helpers for .github/workflows/release-build.yml, release.yml and
dev-build.yml (docs/RELEASING.md). Standard library only (CODING.md 8).

    tools/release_tool.py tag-check TAG
        TAG is vX.Y.Z or vX.Y.Z-rcN and X.Y.Z is src/version.h's
        VSLOP_VERSION_NUM; prints version=, prerelease= lines (for
        $GITHUB_OUTPUT). Exit 1 otherwise.
    tools/release_tool.py notes VERSION [--changelog FILE]
        CHANGELOG.md's "## [VERSION]" section; when there is none (a
        release candidate before the release commit), the "Unreleased"
        section. Exit 1 when both are empty.
    tools/release_tool.py check-version EXPECTED FILE...
        Every FILE contains EXPECTED (ASCII, or UTF-16LE as in a Windows
        VERSIONINFO): a build from the tag says exactly "X.Y.Z (vX.Y.Z)"
        and no -dirty. Exit 1 otherwise.
    tools/release_tool.py licences OUTDIR [--from DIR]
        The licence texts of the libraries linked into the builds
        (OpenSSL, libtpms, TRE, virglrenderer, libepoxy), taken from the source tarballs pinned in
        tools/third_party.lock (downloaded, or from DIR, and checked against
        the SHA-256 there; a git: pin is fetched by tools/fetch_pinned.sh,
        which checks the commit) into OUTDIR as NAME-VERSION-FILE.
"""
import hashlib
import io
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TAG_RE = re.compile(r"^v(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})(-rc[1-9][0-9]{0,3})?$")
# the licence files in each pinned tarball (paths below its top folder)
LICENCE_FILES = {"openssl": ["LICENSE.txt"], "libtpms": ["LICENSE"], "tre": ["LICENSE"], "virglrenderer": ["COPYING"], "libepoxy": ["COPYING"]}


def die(msg):
    print("release_tool: " + msg, file=sys.stderr)
    sys.exit(1)


def version_num(root=ROOT):
    with open(os.path.join(root, "src", "version.h"), encoding="utf-8") as f:
        m = re.search(r'^#define VSLOP_VERSION_NUM "([0-9.]+)"', f.read(), re.M)
    if not m:
        die("no VSLOP_VERSION_NUM in src/version.h")
    return m.group(1)


def tag_check(tag, root=ROOT):
    m = TAG_RE.match(tag)
    if not m:
        die("tag %r is not vX.Y.Z or vX.Y.Z-rcN" % tag)
    ver = "%s.%s.%s" % m.group(1, 2, 3)
    have = version_num(root)
    if ver != have:
        die("tag %s does not match src/version.h (%s): bump the version first (docs/RELEASING.md)" % (tag, have))
    print("version=" + ver)
    print("prerelease=" + ("true" if m.group(4) else "false"))


def section(text, heading):
    out, on = [], False
    for line in text.splitlines():
        if line.startswith("## "):
            if on:
                break
            on = line.startswith("## [%s]" % heading)
            continue
        if on:
            if re.match(r"^\[[^\]]+\]: ", line):   # the compare links at the bottom
                break
            out.append(line)
    return "\n".join(out).strip()


def notes(version, changelog):
    with open(changelog, encoding="utf-8") as f:
        text = f.read()
    s = section(text, version) or section(text, "Unreleased")
    if not s:
        die("CHANGELOG has no section for %s and nothing under Unreleased" % version)
    print(s)


def check_version(expected, files):
    if "dirty" in expected:
        die("the version %r says the tree had uncommitted changes" % expected)
    pats = [expected.encode(), expected.encode("utf-16-le")]
    bad = 0
    for f in files:
        with open(f, "rb") as fh:
            data = fh.read()
        if not any(p in data for p in pats):
            print("release_tool: %s does not carry the version %r" % (f, expected), file=sys.stderr)
            bad = 1
        else:
            print("%s: %s" % (f, expected))
    if bad:
        sys.exit(1)


def lock_entries(root=ROOT):
    with open(os.path.join(root, "tools", "third_party.lock"), encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            p = line.split()   # NAME VERSION PIN URL [TAG] (tools/fetch_pinned.sh)
            if len(p) not in (4, 5):
                die("tools/third_party.lock: bad line %r" % line)
            yield p[0], p[1], p[2], p[3]


def licences_git(outdir, name, ver, root=ROOT):
    """NAME's licence files from the commit the lock pins (fetch_pinned.sh)."""
    want = LICENCE_FILES[name]
    with tempfile.TemporaryDirectory() as tmp:
        r = subprocess.run([os.path.join(root, "tools", "fetch_pinned.sh"), name, tmp],
                           stdout=subprocess.PIPE, universal_newlines=True)
        if r.returncode != 0:
            die("%s: tools/fetch_pinned.sh refused it" % name)
        src = r.stdout.strip().splitlines()[-1]
        found = []
        for w in want:
            p = os.path.join(src, w)
            if os.path.isfile(p) and not os.path.islink(p):
                shutil.copyfile(p, os.path.join(outdir, "%s-%s-%s" % (name, ver, w)))
                found.append(w)
        if set(found) != set(want):
            die("%s: no %s in its source" % (name, ", ".join(sorted(set(want) - set(found)))))
    print("%s %s: %s" % (name, ver, ", ".join(sorted(found))))


def licences(outdir, from_dir=None, root=ROOT):
    os.makedirs(outdir, exist_ok=True)
    for name, ver, sha, url in lock_entries(root):
        if name not in LICENCE_FILES:
            continue
        if sha.startswith("git:"):   # pinned by commit: tools/fetch_pinned.sh checks it
            licences_git(outdir, name, ver, root)
            continue
        local = os.path.join(from_dir, os.path.basename(url)) if from_dir else None
        if local and os.path.exists(local):
            with open(local, "rb") as f:
                data = f.read()
        else:
            with urllib.request.urlopen(url, timeout=300) as r:   # noqa: S310 (pinned https URL, hash checked)
                data = r.read(256 << 20)
        if hashlib.sha256(data).hexdigest() != sha:
            die("%s: SHA-256 does not match tools/third_party.lock" % url)
        want = LICENCE_FILES[name]
        found = set()
        with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as t:
            for m in t.getmembers():
                parts = m.name.split("/", 1)
                if len(parts) != 2 or parts[1] not in want or not m.isfile():
                    continue
                body = t.extractfile(m).read()
                dst = os.path.join(outdir, "%s-%s-%s" % (name, ver, parts[1]))
                with open(dst, "wb") as o:
                    o.write(body)
                found.add(parts[1])
        if found != set(want):
            die("%s: no %s in the tarball" % (name, ", ".join(sorted(set(want) - found))))
        print("%s %s: %s" % (name, ver, ", ".join(sorted(found))))


def main(argv):
    if len(argv) >= 2 and argv[0] == "tag-check":
        tag_check(argv[1], argv[2] if len(argv) > 2 else ROOT)
    elif len(argv) >= 2 and argv[0] == "notes":
        cl = os.path.join(ROOT, "CHANGELOG.md")
        if len(argv) == 4 and argv[2] == "--changelog":
            cl = argv[3]
        notes(argv[1], cl)
    elif len(argv) >= 3 and argv[0] == "check-version":
        check_version(argv[1], argv[2:])
    elif len(argv) >= 2 and argv[0] == "licences":
        licences(argv[1], argv[3] if len(argv) == 4 and argv[2] == "--from" else None)
    else:
        print(__doc__)
        sys.exit(2)


if __name__ == "__main__":
    main(sys.argv[1:])
