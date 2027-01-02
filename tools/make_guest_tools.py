#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build the guest tools disc, build/vslop-tools.iso (vslop -guest-tools).

    python3 tools/make_guest_tools.py                  build it
    python3 tools/make_guest_tools.py --from DIR       use files already
                                                       downloaded into DIR
    python3 tools/make_guest_tools.py --check-updates  report newer upstream
                                                       versions; changes nothing

What goes on it comes from tools/guest-tools.lock: pinned versions, each
download checked against its SHA-256 before anything reads it. The disc
holds third-party binaries (virtio-win drivers, the WinFsp installer, the
Virtual Display Driver, App Sandbox Virtual Audio) that
are never committed to this repository; they live in build/ only.

Downloads are untrusted until their hash matches: they go into their own
folder (build/guest-tools/dl), and only after the check are the needed
folders taken out of the virtio-win ISO, with bsdtar (refuses absolute
paths and "..") into an empty folder; links and special files found there
stop the build. Needs: bsdtar (libarchive-tools), and xorriso or
genisoimage. Standard library only.
"""
import hashlib
import json
import os
import re
import shutil
import stat
import subprocess
import sys
import urllib.request
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LOCK = os.path.join(ROOT, "tools", "guest-tools.lock")
TPL = os.path.join(ROOT, "tools", "guest-tools")      # our own scripts and READMEs
WORK = os.path.join(ROOT, "build", "guest-tools")
OUT = os.path.join(ROOT, "build", "vslop-tools.iso")

# Driver packages taken from the virtio-win ISO: the ones for devices vslop
# has (viofs: -share; viogpudo: -vga virtio; NetKVM: -net user,model=virtio;
# vioserial: -agent; vioinput, with viohidkmdf: -virtio-input; viostor: -hd-bus virtio;
# viorng: -rng, on by default; viomem: -mem-max). For Windows 10 and 11, x64 only.
DRIVERS = ["viofs", "viogpudo", "NetKVM", "vioserial", "vioinput", "viostor", "viorng", "viomem"]
# vslop's own guest agent (tools/guest-agent), built by make
AGENT_EXE = os.path.join(ROOT, "build", "vslop-agent.exe")
AGENT_LINUX = os.path.join(ROOT, "build", "vslop-agent")
# the HCS engine's screen service and the Virtual Display Driver's helper
# (tools/guest-agent/win), built by make
SCREEN_EXES = [os.path.join(ROOT, "build", n) for n in ("vslop-screen.exe", "vslop-vdd.exe")]
# what the Virtual Display Driver's zip holds: exactly these plain files
VDD_FILES = {"MttVDD.cat", "MttVDD.dll", "MttVDD.inf", "vdd_settings.xml"}
VDD_FILE_MAX = 16 << 20
# the virtual sound card: these files out of App Sandbox's release zip
VAD_FILES = ("AppSandboxVAD.cat", "AppSandboxVAD.inf", "AppSandboxVAD.sys")
VAD_FILE_MAX = 1 << 20
MS_NOTICE = "NOTICE-Microsoft-samples.txt"
OSES = ["w10", "w11"]
UA = "vslop-guest-tools-builder"


def die(msg):
    sys.exit("make_guest_tools: " + msg)


def read_lock():
    items = {}
    with open(LOCK, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            w = line.split()
            if len(w) != 4 or not re.fullmatch(r"[0-9a-f]{64}", w[2]) or not w[3].startswith("https://"):
                die("%s line %d: want 'name version sha256 https-url'" % (LOCK, n))
            name = w[3].rsplit("/", 1)[1]
            # the file name becomes a path under build/: a plain name only
            if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._+-]{0,127}", name) or ".." in name:
                die("%s line %d: the URL must end in a plain file name" % (LOCK, n))
            if any(i["file"] == name for i in items.values()):
                name = w[0] + "-" + name   # two projects' LICENSE
            items[w[0]] = {"version": w[1], "sha256": w[2], "url": w[3], "file": name}
    for need in ("virtio-win", "winfsp", "vdd", "vdd-license", "vad", "vad-license"):
        if need not in items:
            die("%s has no %s line" % (LOCK, need))
    return items


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def fetch(item, dl, src):
    """The file for item, hash-checked: from --from DIR, the cache, or the URL."""
    path = os.path.join(dl, item["file"])
    if src:
        # copy first, then check the copy: the file in DIR could change
        # between a check of it and the copy
        cand = os.path.join(src, item["file"])
        if os.path.isfile(cand):
            shutil.copyfile(cand, path + ".part")
            if sha256(path + ".part") == item["sha256"]:
                os.replace(path + ".part", path)
            else:
                os.remove(path + ".part")
    if os.path.isfile(path) and sha256(path) == item["sha256"]:
        return path
    print("downloading %s" % item["url"])
    req = urllib.request.Request(item["url"], headers={"User-Agent": UA})
    with urllib.request.urlopen(req, timeout=60) as r, open(path + ".part", "wb") as f:
        shutil.copyfileobj(r, f, 1 << 20)
    got = sha256(path + ".part")
    if got != item["sha256"]:
        os.remove(path + ".part")
        die("%s: SHA-256 %s, the lock file says %s - refused" % (item["file"], got, item["sha256"]))
    os.replace(path + ".part", path)
    return path


def check_tree(top):
    """Only plain files and folders under top (nothing a hostile ISO could
    plant); made writable by us (ISO files come out read-only)."""
    os.chmod(top, 0o755)
    for d, dirs, files in os.walk(top):
        for n in dirs + files:
            p = os.path.join(d, n)
            st = os.lstat(p)
            if not (stat.S_ISREG(st.st_mode) or stat.S_ISDIR(st.st_mode)):
                die("unexpected link or special file in the extracted drivers: %s" % p)
            os.chmod(p, 0o755 if stat.S_ISDIR(st.st_mode) else 0o644)


def extract_drivers(iso, dest):
    # The ISO stores identical files once, as hard links between folders
    # (w11 -> 2k25 and so on), so take each driver's whole folder out first,
    # then copy the Windows 10/11 x64 packages from it.
    stage = dest + ".stage"
    if os.path.exists(stage):
        shutil.rmtree(stage)
    os.makedirs(stage)
    # Only the packages we use and the folders their hard links point into
    # (a whole driver folder can link into another driver's: vioserial's
    # Windows 7/XP packages into pvpanic's).
    want = ["%s/%s/amd64/*" % (d, o) for d in DRIVERS for o in OSES]
    r = subprocess.run(["bsdtar", "-t", "-v", "-f", iso] + want, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode:
        die("bsdtar could not list %s:\n%s" % (iso, r.stdout.decode(errors="replace")))
    pats = set(want)
    for line in r.stdout.decode(errors="replace").splitlines():
        m = re.search(r" link to ([A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+/amd64)/[^/]+$", line)
        if m:
            pats.add(m.group(1) + "/*")
            continue
        # newer ISOs also link into the top-level amd64/OS/ folders (viostor):
        # just the file linked to, not that whole folder
        m = re.search(r" link to (amd64/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+)$", line)
        if m:
            pats.add(m.group(1))
    r = subprocess.run(["bsdtar", "-x", "-f", iso, "-C", stage, "--no-same-owner", "--no-same-permissions",
                        "--exclude", "*.pdb"] + sorted(pats),   # .pdb: debug symbols, most of the size
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode:
        die("bsdtar could not take the driver folders out of %s:\n%s" % (iso, r.stdout.decode(errors="replace")))
    check_tree(stage)
    os.makedirs(dest)
    for d in DRIVERS:
        for o in OSES:
            shutil.copytree(os.path.join(stage, d, o, "amd64"), os.path.join(dest, d, o, "amd64"))
    shutil.rmtree(stage)
    lic = os.path.join(dest, "LICENSE-virtio-win.txt")
    for name in ("virtio-win_license.txt", "LICENSE"):
        r = subprocess.run(["bsdtar", "-x", "-O", "-f", iso, name], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        if r.returncode == 0 and r.stdout:
            with open(lic, "wb") as f:
                f.write(r.stdout)
            break
    else:
        die("no licence file found in %s" % iso)
    check_tree(dest)
    for d in DRIVERS:
        for o in OSES:
            p = os.path.join(dest, d, o, "amd64")
            if not any(n.endswith(".inf") for n in os.listdir(p)) or not any(n.endswith(".cat") for n in os.listdir(p)):
                die("%s has no .inf or .cat" % p)


def extract_vdd(zpath, dest):
    """The Virtual Display Driver's files (already hash-checked) into dest:
    exactly VDD_FILES, plain names, each at most VDD_FILE_MAX bytes, or
    the build stops."""
    with zipfile.ZipFile(zpath) as z:
        infos = z.infolist()
        names = [i.filename for i in infos]
        if sorted(names) != sorted(VDD_FILES):
            die("%s holds %s, expected exactly %s" % (zpath, sorted(names), sorted(VDD_FILES)))
        os.makedirs(dest)
        for i in infos:
            if i.is_dir() or i.file_size > VDD_FILE_MAX:
                die("%s: %s is a folder or too large" % (zpath, i.filename))
            with z.open(i) as src, open(os.path.join(dest, i.filename), "wb") as out:
                left = VDD_FILE_MAX + 1
                while True:
                    b = src.read(1 << 20)
                    if not b:
                        break
                    left -= len(b)
                    if left <= 0:
                        die("%s: %s is larger than it says" % (zpath, i.filename))
                    out.write(b)
    check_tree(dest)


def extract_vad(zpath, dest):
    """The virtual sound card's three files out of App Sandbox's release zip
    (already hash-checked) into dest; the zip's other files are not read.
    Its member names have backslashes."""
    with zipfile.ZipFile(zpath) as z:
        os.makedirs(dest)
        for name in VAD_FILES:
            got = [i for i in z.infolist() if i.filename.replace("\\", "/") == "drivers/" + name]
            if len(got) != 1 or not 0 < got[0].file_size <= VAD_FILE_MAX:
                die("%s: no drivers/%s, or too large" % (zpath, name))
            with z.open(got[0]) as src:
                b = src.read(VAD_FILE_MAX + 1)
            if len(b) != got[0].file_size:
                die("%s: %s is not as large as it says" % (zpath, name))
            with open(os.path.join(dest, name), "wb") as out:
                out.write(b)
    check_tree(dest)


def mkiso(tree, out):
    if shutil.which("xorriso"):
        cmd = ["xorriso", "-as", "mkisofs"]
    elif shutil.which("genisoimage"):
        cmd = ["genisoimage"]
    else:
        die("needs xorriso or genisoimage to write the ISO")
    # Joliet with long names for Windows, Rock Ridge for Linux
    cmd += ["-quiet", "-J", "-joliet-long", "-r", "-V", "VSLOP_TOOLS", "-o", out + ".part", tree]
    subprocess.run(cmd, check=True)
    os.replace(out + ".part", out)


def build(src):
    if not shutil.which("bsdtar"):
        die("needs bsdtar (package libarchive-tools)")
    for f in [AGENT_EXE, AGENT_LINUX] + SCREEN_EXES:
        if not os.path.isfile(f):
            die("%s missing: run make first (it builds the guest agent and the screen service; "
                "the .exe files need MinGW-w64)" % f)
    lock = read_lock()
    dl = os.path.join(WORK, "dl")
    os.makedirs(dl, exist_ok=True)
    vw = fetch(lock["virtio-win"], dl, src)
    wf = fetch(lock["winfsp"], dl, src)
    vz = fetch(lock["vdd"], dl, src)
    vl = fetch(lock["vdd-license"], dl, src)
    az = fetch(lock["vad"], dl, src)
    al = fetch(lock["vad-license"], dl, src)

    tree = os.path.join(WORK, "tree")
    if os.path.exists(tree):
        shutil.rmtree(tree)
    win = os.path.join(tree, "windows")
    shutil.copytree(os.path.join(TPL, "windows"), win)
    shutil.copytree(os.path.join(TPL, "linux"), os.path.join(tree, "linux"))
    for f in ("install.cmd", "install.sh"):   # in the root: they start the two above
        shutil.copy(os.path.join(TPL, f), tree)
    # the boot splash logo beside linux/vslop-logo.sh (tools/make_icon.py draws it)
    shutil.copyfile(os.path.join(ROOT, "docs", "assets", "vslop-icon.png"),
                    os.path.join(tree, "linux", "vslop-logo.png"))
    extract_drivers(vw, os.path.join(win, "drivers"))
    os.makedirs(os.path.join(win, "agent"))
    shutil.copyfile(AGENT_EXE, os.path.join(win, "agent", "vslop-agent.exe"))
    shutil.copyfile(AGENT_LINUX, os.path.join(tree, "linux", "vslop-agent"))
    os.chmod(os.path.join(tree, "linux", "vslop-agent"), 0o755)
    # its source, for linux/install.sh to build when the static binary does not run
    lsrc = os.path.join(tree, "linux", "src")
    os.makedirs(os.path.join(lsrc, "ctl"))
    for f, to in (("tools/guest-agent/vslop-agent.c", "vslop-agent.c"), ("tools/guest-agent/winlist_x11.h", "winlist_x11.h"),
                  ("tools/guest-agent/clip_x11.h", "clip_x11.h"),
                  ("src/ctl/agent_proto.c", "agent_proto.c"),
                  ("src/ctl/agent_proto.h", "ctl/agent_proto.h"), ("src/version.h", "version.h")):
        shutil.copyfile(os.path.join(ROOT, f), os.path.join(lsrc, to))
    # the HCS engine's fast view: the screen service, the VDD helper, the driver
    os.makedirs(os.path.join(win, "screen"))
    for f in SCREEN_EXES:
        shutil.copyfile(f, os.path.join(win, "screen", os.path.basename(f)))
    extract_vdd(vz, os.path.join(win, "vdd"))
    shutil.copyfile(vl, os.path.join(win, "vdd", "LICENSE-VirtualDisplayDriver.txt"))
    extract_vad(az, os.path.join(win, "vad"))
    shutil.copyfile(al, os.path.join(win, "vad", "LICENSE-AppSandbox.txt"))
    # both drivers grew out of Microsoft's samples (MS-PL): its notice goes along
    for d in ("vdd", "vad"):
        shutil.copyfile(os.path.join(TPL, "windows", MS_NOTICE), os.path.join(win, d, MS_NOTICE))
    os.makedirs(os.path.join(win, "winfsp"))
    shutil.copyfile(wf, os.path.join(win, "winfsp", lock["winfsp"]["file"]))

    with open(os.path.join(TPL, "README.txt"), encoding="utf-8") as f:
        readme = f.read()
    rows = "".join("  %-11s %-12s sha256 %s\n              %s\n" % (n, i["version"], i["sha256"], i["url"])
                   for n, i in sorted(lock.items()))
    readme = readme.replace("@CONTENTS@", rows.rstrip("\n"))
    with open(os.path.join(tree, "README.txt"), "w", encoding="utf-8", newline="\r\n") as f:
        f.write(readme)
    v = {n: {"version": i["version"], "sha256": i["sha256"]} for n, i in lock.items()}
    for n, f in [("vslop-agent.exe", AGENT_EXE), ("vslop-agent", AGENT_LINUX)] + \
            [(os.path.basename(f), f) for f in SCREEN_EXES]:
        v[n] = {"version": "built", "sha256": sha256(f)}
    with open(os.path.join(tree, "versions.json"), "w", encoding="utf-8") as f:
        json.dump(v, f, indent=1)
    mkiso(tree, OUT)
    print("wrote %s (%.1f MB)" % (OUT, os.path.getsize(OUT) / 1e6))


def check_updates():
    """Report newer upstream versions. Reads two public pages; writes nothing."""
    lock = read_lock()
    found = 0
    req = urllib.request.Request("https://fedorapeople.org/groups/virt/virtio-win/direct-downloads/stable-virtio/virtio-win.iso",
                                 method="HEAD", headers={"User-Agent": UA})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            m = re.search(r"/virtio-win-([0-9.]+-[0-9]+)/", r.geturl())
        latest = m.group(1) if m else "?"
    except OSError as e:
        latest = "? (%s)" % e
    print("virtio-win: pinned %s, upstream stable %s" % (lock["virtio-win"]["version"], latest))
    found += latest not in ("?", lock["virtio-win"]["version"]) and not latest.startswith("?")
    req = urllib.request.Request("https://api.github.com/repos/winfsp/winfsp/releases/latest",
                                 headers={"User-Agent": UA, "Accept": "application/vnd.github+json"})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            d = json.load(r)
        msi = [a["name"] for a in d.get("assets", []) if re.fullmatch(r"winfsp-[0-9.]+\.msi", a.get("name", ""))]
        latest = msi[0][len("winfsp-"):-4] if msi else "?"
    except (OSError, ValueError) as e:
        latest = "? (%s)" % e
    print("winfsp:     pinned %s, upstream latest %s" % (lock["winfsp"]["version"], latest))
    found += not latest.startswith("?") and latest != lock["winfsp"]["version"]
    req = urllib.request.Request("https://api.github.com/repos/VirtualDrivers/Virtual-Display-Driver/releases/latest",
                                 headers={"User-Agent": UA, "Accept": "application/vnd.github+json"})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            latest = str(json.load(r).get("tag_name", "?"))
    except (OSError, ValueError) as e:
        latest = "? (%s)" % e
    print("vdd:        pinned %s, upstream latest %s" % (lock["vdd"]["version"], latest))
    found += not latest.startswith("?") and latest != lock["vdd"]["version"]
    req = urllib.request.Request("https://api.github.com/repos/jamesstringer90/appsandbox/releases/latest",
                                 headers={"User-Agent": UA, "Accept": "application/vnd.github+json"})
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            latest = str(json.load(r).get("tag_name", "?")).lstrip("v")
    except (OSError, ValueError) as e:
        latest = "? (%s)" % e
    print("vad:        pinned %s, upstream latest %s" % (lock["vad"]["version"], latest))
    found += not latest.startswith("?") and latest != lock["vad"]["version"]
    if found:
        print("A newer version exists. To take it: edit tools/guest-tools.lock in its own commit "
              "(version, URL, SHA-256 and where the hash came from), rebuild, test in a guest.")
    else:
        print("Up to date.")


def main(argv):
    if argv[1:2] == ["--check-updates"]:
        check_updates()
    elif argv[1:2] == ["--from"] and len(argv) == 3:
        build(argv[2])
    elif len(argv) == 1:
        build(None)
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
