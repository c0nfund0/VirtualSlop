#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Report and check the exploit mitigations of built programs (checksec-style).

    tools/check_hardening.py [--require LIST] [--msvc] FILE...

ELF (Linux): PIE, RELRO (full = with BIND_NOW), non-executable stack, stack
canaries, FORTIFY (*_chk calls), CET (IBT/SHSTK property note). Uses
readelf from binutils.
PE (Windows, any host; no tools needed): ASLR (DYNAMIC_BASE + a relocation
table), high-entropy ASLR (+ image base above 4 GB), DEP (NX_COMPAT), stack
canaries (MinGW: __stack_chk_fail in the symbol table; MSVC /GS: a security
cookie in the load configuration), CFG (/guard:cf), CET shadow stack
compatibility (/CETCOMPAT), that no libssp-0.dll is needed, and "swaprun":
the image is copied to the page file at start (/SWAPRUN:CD /SWAPRUN:NET,
tools/pe_swaprun.py), so the program survives the drive it was started
from going away (0.5).

--require: comma-separated names that must be "yes" for every file (exit 1
otherwise); "default" = what the Makefile's hardened build gives (ELF: pie,
relro, nx, canary, fortify; PE: aslr, heva, dep, nossp, swaprun), --msvc adds cfg,
cet and canary for PE (build.bat's MSVC build). A property that cannot be
told (a stripped static file) is "?" and never fails a check.
Python standard library only (CODING.md 8).
"""
import os
import re
import struct
import subprocess
import sys


def readelf(args, path):
    r = subprocess.run(["readelf", "-W"] + args + [path], capture_output=True, text=True)
    return r.stdout


def elf_props(path):
    p = {}
    hdr = readelf(["-h"], path)
    dyn = readelf(["-d"], path)
    seg = readelf(["-l"], path)
    syms = readelf(["--dyn-syms"], path) + readelf(["-s"], path)
    notes = readelf(["-n"], path)
    typ = re.search(r"Type:\s+(\w+)", hdr)
    pie_flag = re.search(r"FLAGS_1\).*\bPIE\b", dyn)
    p["pie"] = "yes" if typ and typ.group(1) == "DYN" and (pie_flag or "INTERP" in seg or "static-pie" in hdr) else "no"
    if typ and typ.group(1) == "DYN" and not pie_flag and "INTERP" not in seg:
        # a static PIE has no interpreter; it is DYN with a dynamic section
        p["pie"] = "yes" if "DYNAMIC" in seg else "no"
    relro = "GNU_RELRO" in seg
    now = bool(re.search(r"\(FLAGS\).*\bBIND_NOW\b", dyn) or re.search(r"FLAGS_1\).*\bNOW\b", dyn))
    p["relro"] = "full" if relro and now else ("partial" if relro else "no")
    st = re.search(r"GNU_STACK\s+(?:\S+\s+){5}(\S+)", seg)
    p["nx"] = "yes" if st and "E" not in st.group(1) else "no"
    has_syms = bool(re.search(r"\bFUNC\b", syms))
    if "__stack_chk_fail" in syms:
        p["canary"] = "yes"
    else:
        # stripped: the canary load, mov %fs:0x28,%reg (64 48 8b ModRM 25 28 00 00 00)
        with open(path, "rb") as f:
            data = f.read()
        found = re.search(rb"\x64\x48\x8b[\x04\x0c\x14\x1c\x2c\x34\x3c]\x25\x28\x00\x00\x00", data)
        p["canary"] = "yes" if found else ("no" if has_syms else "?")
    chk = set(re.findall(r"\b(__\w+_chk)\b", syms))
    chk.discard("__stack_chk_fail")
    p["fortify"] = "yes (%d)" % len(chk) if chk else ("no" if has_syms else "?")
    feats = re.search(r"x86 feature: ([^\n]*)", notes)
    f = feats.group(1) if feats else ""
    p["cet"] = "yes" if "IBT" in f and "SHSTK" in f else ("partial: " + f if f else "no")
    return p


def pe_props(path):
    with open(path, "rb") as f:
        d = f.read()
    off = struct.unpack_from("<I", d, 0x3C)[0]
    if d[off:off + 4] != b"PE\0\0":
        raise ValueError("not a PE file")
    nsec, = struct.unpack_from("<H", d, off + 6)
    symptr, nsyms = struct.unpack_from("<II", d, off + 12)
    optsz, = struct.unpack_from("<H", d, off + 20)
    opt = off + 24
    magic, = struct.unpack_from("<H", d, opt)
    if magic != 0x20B:
        raise ValueError("not a 64-bit (PE32+) image")
    base, = struct.unpack_from("<Q", d, opt + 24)
    dllch, = struct.unpack_from("<H", d, opt + 70)
    ndirs, = struct.unpack_from("<I", d, opt + 108)
    dirs = [struct.unpack_from("<II", d, opt + 112 + 8 * i) for i in range(min(ndirs, 16))]
    secs = []
    s = opt + optsz
    for i in range(nsec):
        vsz, va, rsz, rptr = struct.unpack_from("<IIII", d, s + 40 * i + 8)
        secs.append((va, max(vsz, rsz), rptr))

    def rva(r):
        for va, sz, ptr in secs:
            if va <= r < va + sz:
                return ptr + r - va
        return None

    def cstr(o):
        return d[o:d.index(b"\0", o)].decode("latin-1")

    p = {}
    reloc = len(dirs) > 5 and dirs[5][1] > 0
    p["aslr"] = "yes" if dllch & 0x40 and reloc else ("no relocations" if dllch & 0x40 else "no")
    p["heva"] = "yes" if dllch & 0x20 and p["aslr"] == "yes" and base >= 1 << 32 else "no"
    p["dep"] = "yes" if dllch & 0x100 else "no"
    ch, = struct.unpack_from("<H", d, off + 22)   # COFF Characteristics: REMOVABLE_ and NET_RUN_FROM_SWAP
    p["swaprun"] = "yes" if ch & 0x0C00 == 0x0C00 else "no"
    dlls = []
    if len(dirs) > 1 and dirs[1][1]:
        o = rva(dirs[1][0])
        while o is not None:
            name_rva = struct.unpack_from("<I", d, o + 12)[0]
            if not name_rva:
                break
            dlls.append(cstr(rva(name_rva)).lower())
            o += 20
    p["nossp"] = "no (needs libssp-0.dll)" if "libssp-0.dll" in dlls else "yes"
    cookie = cfg = 0
    if len(dirs) > 10 and dirs[10][1]:
        o = rva(dirs[10][0])
        size, = struct.unpack_from("<I", d, o)
        if size >= 0x60:
            cookie, = struct.unpack_from("<Q", d, o + 0x58)
        if size >= 0x94:
            cfg = struct.unpack_from("<I", d, o + 0x90)[0] & 0x100   # IMAGE_GUARD_CF_INSTRUMENTED
    # (no FORTIFY column for PE: a static libssp brings every __*_chk
    # function along whether the code calls them or not)
    mingw_canary = None
    if symptr and nsyms:
        mingw_canary = b"__stack_chk_fail" in d[symptr + 18 * nsyms:]
    p["canary"] = "yes" if cookie or mingw_canary else ("no" if mingw_canary is False or (len(dirs) > 10 and dirs[10][1]) else "?")
    p["cfg"] = "yes" if cfg and dllch & 0x4000 else "no"
    cet = False
    if len(dirs) > 6 and dirs[6][1]:
        o = rva(dirs[6][0])
        for i in range(dirs[6][1] // 28):
            typ, = struct.unpack_from("<I", d, o + 28 * i + 12)
            ptr, = struct.unpack_from("<I", d, o + 28 * i + 24)
            if typ == 20 and ptr:   # IMAGE_DEBUG_TYPE_EX_DLLCHARACTERISTICS
                cet = bool(struct.unpack_from("<I", d, ptr)[0] & 1)
    p["cet"] = "yes" if cet else "no"
    return p


def main(argv):
    req, msvc, files = None, False, []
    i = 0
    while i < len(argv):
        if argv[i] == "--require" and i + 1 < len(argv):
            req = argv[i + 1]
            i += 2
            continue
        if argv[i] == "--msvc":
            msvc = True
        else:
            files.append(argv[i])
        i += 1
    if not files:
        print(__doc__.strip())
        return 2
    bad = 0
    for path in files:
        with open(path, "rb") as f:
            magic = f.read(4)
        kind = "elf" if magic == b"\x7fELF" else "pe" if magic[:2] == b"MZ" else None
        if not kind:
            print("%s: neither ELF nor PE" % path)
            bad += 1
            continue
        props = elf_props(path) if kind == "elf" else pe_props(path)
        need = []
        if req:
            for r in req.split(","):
                if r == "default":
                    need += ["pie", "relro", "nx", "canary", "fortify"] if kind == "elf" else ["aslr", "heva", "dep", "nossp", "swaprun"]
                    if msvc and kind == "pe":
                        need += ["cfg", "cet", "canary"]
                elif r:
                    need.append(r)
        missing = [n for n in need if n in props and not (props[n].startswith("yes") or props[n] == "full" or props[n] == "?")]
        print("%-28s %s%s" % (os.path.basename(path), "  ".join("%s=%s" % kv for kv in props.items()),
                              ("   MISSING: " + ", ".join(missing)) if missing else ""))
        bad += bool(missing)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
