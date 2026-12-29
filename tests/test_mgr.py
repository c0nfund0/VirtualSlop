#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""tests/test_mgr.py - tools/vslop_mgr.py on Linux, against a fake vslop
(tests/mgr_fake_vslop.py) and, when built, the real build/vslop (which
exits at once here without /dev/kvm: an instance that ends by itself).
Run by tests/test_mgr.sh under python3 -X dev. Every case talks to a real
manager process over TCP with tools/vslop_mgrctl.py's code."""
import hashlib
import json
import os
import random
import shutil
import socket
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
from vslop_ctl import Ctl, CtlError          # noqa: E402
import vslop_mgrctl                         # noqa: E402

B = os.path.join(ROOT, "build", "mgr-test")
FAILS = []


SERIAL_TOKENS = []


def write(p, data):
    with open(p, "wb" if isinstance(data, bytes) else "w") as f:
        f.write(data)


def read(p, mode="rb"):
    with open(p, mode) as f:
        return f.read()


def check(ok, what):
    if not ok:
        FAILS.append(what)
        print("FAIL: " + what, flush=True)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def start_mgr(args, port, env=None):
    log = open(os.path.join(B, "mgr-%d.log" % port), "w")
    p = subprocess.Popen([sys.executable, "-X", "dev", os.path.join(ROOT, "tools", "vslop_mgr.py")] + args,
                         stdout=log, stderr=subprocess.STDOUT, env=dict(os.environ, **env) if env else None)
    log.close()
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=1).close()
            return p
        except OSError:
            if p.poll() is not None:
                break
            time.sleep(0.1)
    raise SystemExit("manager did not start: " + read(os.path.join(B, "mgr-%d.log" % port), "r"))


def ctl(addr, tok):
    return Ctl(addr, tok, timeout=30)


def main():
    shutil.rmtree(B, ignore_errors=True)
    for d in ("mgr", "images", "disks", "outside", "stable"):
        os.makedirs(os.path.join(B, d))
    img, dsk, out = (os.path.join(B, d) for d in ("images", "disks", "outside"))
    write(os.path.join(img, "boot.iso"), b"iso" * 100)
    write(os.path.join(dsk, "a.img"), b"\0" * 4096)
    write(os.path.join(dsk, "b.img"), b"\0" * 4096)
    write(os.path.join(out, "secret.img"), b"secret")
    stable = os.path.join(B, "stable", "dev.vdi")
    write(stable, b"stable disk")
    os.symlink(os.path.join(out, "secret.img"), os.path.join(img, "escape.iso"))
    os.symlink(out, os.path.join(dsk, "outdir"))
    os.symlink(stable, os.path.join(dsk, "stable-link.vdi"))
    os.link(stable, os.path.join(dsk, "stable-hard.vdi"))
    shutil.copy(os.path.join(ROOT, "tests", "bootdemo.img"), os.path.join(dsk, "bootdemo.img"))
    for d in ("sh1", "sh3", "../stable/inner"):              # -share folders
        os.makedirs(os.path.join(dsk, d))
    os.makedirs(os.path.join(img, "isodir"))
    write(os.path.join(dsk, "sh3", "c.img"), b"\0" * 4096)

    # AUD-19: resolve() must return the path it actually checked - if the
    # same path is resolved a second time after the containment check
    # (the old TOCTOU), the test's realpath reports an escaping path
    import vslop_mgr
    m = vslop_mgr.Manager.__new__(vslop_mgr.Manager)
    m.images, m.disks, m.protect = [vslop_mgr.norm(img)], [vslop_mgr.norm(dsk)], []
    inst0 = vslop_mgr.Instance.__new__(vslop_mgr.Instance)
    inst0.folder = os.path.join(B, "mgr")
    inst0.ro, inst0.rw, inst0.rop, inst0.rwp = set(), set(), set(), set()
    target = os.path.join(dsk, "a.img")
    real_realpath, seen = os.path.realpath, [0]
    def sneaky_realpath(p, *a, **k):
        r = real_realpath(p, *a, **k)
        if os.path.abspath(p) == os.path.abspath(target):
            seen[0] += 1
            if seen[0] > 1:
                return os.path.join(out, "escaped.img")   # second resolution of the checked path
        return r
    os.path.realpath = sneaky_realpath
    try:
        got = m.resolve(target, inst0, "rw")
    finally:
        os.path.realpath = real_realpath
    check(got == vslop_mgr.norm(target) and seen[0] == 1,
          "AUD-19: resolve() returned the checked path, no second realpath (%d resolutions of it)" % seen[0])

    # check_env() directly: what cannot arrive over a line (a line break,
    # which "$" in a regular expression would let through at the end)
    for w in ("VSLOP_DEBUG=stat\n", "VSLOP_GPUP_COPY=1\n", "VSLOP_GPUP_COPY\n=1", "VSLOP_DEBUG=st\0at", "VSLOP_DEBUG=stat\r"):
        try:
            vslop_mgr.check_env([w])
            check(False, "check_env() took %r" % w)
        except vslop_mgr.Refused:
            pass
    check(vslop_mgr.check_env(["VSLOP_DEBUG=gpup", "VSLOP_GPUP_VGPU_LUID=0:1f"]) ==
          {"VSLOP_DEBUG": "gpup", "VSLOP_GPUP_VGPU_LUID": "0:1f"}, "check_env() takes the allowed ones")

    port, tok = free_port(), "test-token-" + "x" * 20
    tokfile = os.path.join(B, "token")
    write(tokfile, tok + "\n")
    mgr = start_mgr(["--dir", os.path.join(B, "mgr"), "--port", str(port), "--token-file", tokfile,
                     "--images", img, "--disks", dsk, "--disks", os.path.join(B, "stable"), "--protect", stable,
                     "--protect", os.path.join(B, "stable", "inner"),
                     "--max-instances", "3", "--max-upload-mb", "16"], port,
                    env={"VSLOP_MGR_TOKEN": tok, "LEAKY_THING": "x" + tok, "VSLOP_DEBUG": "stat"})
    addr = "127.0.0.1:%d" % port
    try:
        run_cases(addr, tok, port)
    finally:
        try:
            c = ctl(addr, tok)
            for n in ("t1", "t2", "t3", "t4", "t5", "t6", "t7", "real"):
                c.cmd("kill " + n)
            c.close()
        except Exception:
            pass
        mgr.terminate()
        mgr.wait(10)
    pe_cases()
    limits_cases()
    log = read(os.path.join(B, "mgr", "audit.log"), "r")
    check("start t1" in log and "OK started t1" in log, "audit log records commands and results")
    check("'(start t7 env)' -> VSLOP_DEBUG=gpup,hyperv,stat\n" in log and
          "'(start t7 env)' -> VSLOP_GPUP_STOREPATH=nv_dispsig.inf_amd64_0123456789abcdef\n" in log and
          "'(start t1 env)' -> (none)\n" in log, "audit log records each start's environment")
    check(tok not in log and "token=secret-token" not in log and "secret-token-1" not in log and
          all(t not in log for t in SERIAL_TOKENS if t), "audit log holds no tokens")
    if FAILS:
        print("%d failed" % len(FAILS))
        return 1
    print("ok: %d manager cases" % CASES[0])
    return 0


CASES = [0]


def run_cases(addr, tok, port):
    def case(ok, what):
        CASES[0] += 1
        check(ok, what)

    # --- login
    try:
        ctl(addr, "wrong-token-123456")
        case(False, "wrong token accepted")
    except CtlError:
        case(True, "")
    r = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "vslop_mgrctl.py"), addr, "bad-token-1234567", "list"],
                       capture_output=True)
    case(r.returncode == 2, "client exit status 2 for a wrong token")
    lan = lan_addr()
    if lan:
        try:
            socket.create_connection((lan, port), timeout=2).close()
            case(False, "manager reachable on %s" % lan)
        except OSError:
            case(True, "")
    c = ctl(addr, tok)

    # --- uploads
    fake = read(os.path.join(ROOT, "tests", "mgr_fake_vslop.py"))
    sha = hashlib.sha256(fake).hexdigest()
    k, t, _ = c.cmd("upload %s %d" % ("0" * 64, len(fake)))
    case(k == "OK" and t.startswith("send"), "upload header: %s %s" % (k, t))
    c.s.sendall(fake)
    case(c.f.readline().startswith(b"ERR hash mismatch"), "hash mismatch refused")
    k, t, _ = c.cmd("upload %s %d" % (sha, 17 << 20))
    case(k == "ERR" and "size" in t, "oversized upload refused: %s" % t)
    k, t, _ = c.cmd("upload nothex 100")
    case(k == "ERR", "bad upload line")
    junk = os.urandom(5000)
    k, t, _ = c.cmd("upload %s %d" % (hashlib.sha256(junk).hexdigest(), len(junk)))
    c.s.sendall(junk)
    case(c.f.readline().startswith(b"ERR not an executable"), "non-executable refused")
    path = os.path.join(B, "fake")
    write(path, fake)
    case(vslop_mgrctl.upload(c, path) == (sha, "stored"), "upload stored")
    case(vslop_mgrctl.upload(c, path) == (sha, "exists"), "second upload: exists")
    k, t, d = c.cmd("builds")
    case(k == "DATA" and d.startswith(sha.encode()), "builds lists it: %r" % d)
    stored = os.path.join(B, "mgr", "builds", sha, "vslop")
    case(read(stored) == fake and os.access(stored, os.X_OK), "stored file intact and executable")

    def start(line):
        return c.cmd("start " + line)

    # --- refused starts
    bad = [
        ("BAD %s" % sha[:8], "NAME"),
        ("t1 %s" % sha[:6], "prefix"),
        ("t1 %s -monitor stdio" % sha[:8], "unknown option"),
        ("t1 %s whatever" % sha[:8], "positional"),
        ("t1 %s -hda" % sha[:8], "missing value"),
        ("t1 %s -cdrom ../../outside/secret.img" % sha[:8], "relative escape"),
        ("t1 %s -cdrom %s" % (sha[:8], os.path.join(out_dir(), "secret.img")), "absolute outside"),
        ("t1 %s -cdrom /etc/passwd" % sha[:8], "absolute system file"),
        ("t1 %s -cdrom images:escape.iso" % sha[:8], "symlink escape"),
        ("t1 %s -guest-tools images:escape.iso" % sha[:8], "-guest-tools symlink escape"),
        ("t1 %s -guest-tools" % sha[:8], "-guest-tools without a file (the default is next to the build, not allowed here)"),
        ("t1 %s -cdrom images:../outside/secret.img" % sha[:8], "images:.. escape"),
        ("t1 %s -hda disks:outdir/secret.img" % sha[:8], "symlinked folder escape"),
        ("t1 %s -hda images:boot.iso" % sha[:8], "writable disk in read-only folder"),
        ("t1 %s -hda %s" % (sha[:8], os.path.join(B, "stable", "dev.vdi")), "protected disk"),
        ("t1 %s -cdrom disks:stable-link.vdi" % sha[:8], "protected disk through a symlink"),
        ("t1 %s -hda disks:stable-hard.vdi" % sha[:8], "protected disk through a hard link"),
        ("t1 %s -hda disks:nul" % sha[:8], "device name"),
        ("t1 %s -hda disks:a.img:stream" % sha[:8], "stream"),
        ("t1 %s -hda disks:nosuchdir/x.img" % sha[:8], "missing folder"),
        ("t1 %s -cdrom images:none.iso" % sha[:8], "missing read-only file"),
        ("t1 %s -net user,host" % sha[:8], "-net user,host"),
        ("t1 %s -net user,nohost,host" % sha[:8], "-net user,nohost,host"),
        ("t1 %s -net user,restrict=lan" % sha[:8], "-net restrict=lan"),
        ("t1 %s -net user,restrict=internet,restrict=internet" % sha[:8], "-net restrict twice"),
        ("t1 %s -net tap" % sha[:8], "-net tap"),
        ("t1 %s -net user,model=rtl8139" % sha[:8], "-net model unknown"),
        ("t1 %s -net user,model=virtio,model=virtio" % sha[:8], "-net model twice"),
        ("t1 %s -control 0.0.0.0:5000" % sha[:8], "-control on all addresses"),
        ("t1 %s -control 10.0.0.1:5000,token=abcdefgh1" % sha[:8], "-control on another address"),
        ("t1 %s -control 5000,token=short" % sha[:8], "-control short token"),
        ("t1 %s -control 5000,foo=bar" % sha[:8], "-control unknown setting"),
        ("t1 %s -serial tcp:0.0.0.0:5000" % sha[:8], "-serial on all addresses"),
        ("t1 %s -serial file:x" % sha[:8], "-serial file"),
        ("t1 %s -smp 99" % sha[:8], "-smp 99"),
        ("t1 %s -m 1;rm" % sha[:8], "-m not a number"),
        ("t1 %s -append 'a" % sha[:8], "unbalanced quote"),
        ("t1 %s -create disks:a.img 10" % sha[:8], "-create over an existing file"),
        ("t1 %s -screenshot images:shot.ppm" % sha[:8], "-screenshot into read-only folder"),
        ("t1 %s -kbd de" % sha[:8], "-kbd de"),
        ("t1 %s -rtc gmt" % sha[:8], "-rtc gmt"),
        ("t1 %s -vga qxl" % sha[:8], "-vga qxl"),
        ("t1 %s -uuid 0123-x" % sha[:8], "-uuid not a UUID"),
        ("t1 %s -werror ignore" % sha[:8], "-werror other than stop/report"),
        ("t1 %s -on-crash ignore" % sha[:8], "-on-crash other than stop/exit"),
        ("t1 %s -sandbox off" % sha[:8], "-sandbox (gone: the sandbox is always on)"),
        ("t1 %s -sandbox on" % sha[:8], "-sandbox on (gone too)"),
        ("t1 %s -hd-bus scsi" % sha[:8], "-hd-bus other than ide/ahci/virtio"),
        ("t1 %s -display vnc" % sha[:8], "-display other than window/none"),
        ("t1 %s -close later" % sha[:8], "-close other than ask/background/shutdown/poweroff"),
        ("t1 %s -attach ../x" % sha[:8], "-attach with a path"),
        ("t1 %s -attach .x" % sha[:8], "-attach starting with a dot"),
        ("t1 %s -uuid 0123abcd-4567-89ab-cdef-0011223344fg" % sha[:8], "-uuid with a non-hex digit"),
        ("t1 %s -vbox-snapshot x" % sha[:8], "-vbox-snapshot"),
        ("t1 %s -bios-vars images:x.vars" % sha[:8], "-bios-vars in a read-only folder"),
        ("t1 %s -bios-vars disks:y.vars -bios-vars-from images:nosuch.vars" % sha[:8], "-bios-vars-from: a missing template"),
        ("t1 %s -config disks:a.cfg" % sha[:8], "-config"),
        ("t1 %s -share w" % sha[:8], "-share without ="),
        ("t1 %s -share a/b=disks:sh1" % sha[:8], "-share bad tag"),
        ("t1 %s -share %s=disks:sh1" % (sha[:8], "t" * 37), "-share long tag"),
        ("t1 %s -share w=disks:" % sha[:8], "-share of the whole --disks folder"),
        ("t1 %s -share w=disks:." % sha[:8], "-share of the whole --disks folder, dot"),
        ("t1 %s -share w=%s" % (sha[:8], os.path.join(B, "disks")), "-share of --disks by path"),
        ("t1 %s -share w=disks:sh1/.." % sha[:8], "-share sh1/.. (the --disks folder)"),
        ("t1 %s -share w=disks:../outside" % sha[:8], "-share disks:.. escape"),
        ("t1 %s -share w=%s" % (sha[:8], out_dir()), "-share outside"),
        ("t1 %s -share w=/" % sha[:8], "-share /"),
        ("t1 %s -share w=disks:outdir" % sha[:8], "-share symlinked folder"),
        ("t1 %s -share w=disks:nosuch" % sha[:8], "-share missing folder"),
        ("t1 %s -share w=disks:a.img" % sha[:8], "-share of a file"),
        ("t1 %s -share w=images:isodir" % sha[:8], "-share writable in --images"),
        ("t1 %s -share w=%s" % (sha[:8], os.path.join(B, "stable", "inner")), "-share protected folder"),
        ("t1 %s -share w=disks:sh1,rw" % sha[:8], "-share ,rw"),
        ("t1 %s -share w=disks:sh1,reserve=abc" % sha[:8], "-share reserve= not a number"),
        ("t1 %s -share w=disks:sh1,reserve=-1" % sha[:8], "-share reserve= negative"),
        ("t1 %s -share w=disks:sh1,reserve=" % sha[:8], "-share reserve= empty"),
        ("t1 %s -share w=disks:sh1,reserve=12345678" % sha[:8], "-share reserve= too large"),
        ("t1 %s -share w=disks:sh1,reserve=1,reserve=2" % sha[:8], "-share reserve= twice"),
        ("t1 %s -share w=disks:sh1,uid=x" % sha[:8], "-share uid= not a number"),
        ("t1 %s -share w=disks:sh1,gid=1234567890" % sha[:8], "-share gid= too large"),
        ("t1 %s -share w=disks:sh1,uid=1,uid=2" % sha[:8], "-share uid= twice"),
        ("t1 %s -share w=disks:sh1,ro,ro" % sha[:8], "-share ,ro twice"),
        ("t1 %s -usbdev usbip:192.168.1.5:3240,busid=1-4" % sha[:8], "-usbdev on another host"),
        ("t1 %s -usbdev usbip:localhost,busid=1-4" % sha[:8], "-usbdev by host name"),
        ("t1 %s -usbdev usbip:127.0.0.1:70000,busid=1-4" % sha[:8], "-usbdev port out of range"),
        ("t1 %s -usbdev usbip:127.0.0.1,busid=1-4,x" % sha[:8], "-usbdev trailing option"),
        ("t1 %s -usbdev 1-4;x" % sha[:8], "-usbdev bad bus ID"),
        ("t1 %s -usbdev ../1-4" % sha[:8], "-usbdev bus ID with a path"),
        ("t1 %s -usbdev 1-1 -usbdev 1-2 -usbdev 1-3 -usbdev 1-4 -usbdev 1-5" % sha[:8], "-usbdev five times"),
    ]
    for line, what in bad:
        k, t, _ = start(line)
        case(k == "ERR", "start refused (%s): %s %s" % (what, k, t))

    # --- good starts
    k, t, _ = start("t1 %s -m 64 -hda disks:a.img -cdrom images:boot.iso -net user -control auto -append 'console=ttyS0 quiet'" % sha[:10])
    case(k == "OK" and "control 127.0.0.1:" in t and " token " in t, "start t1: %s %s" % (k, t))
    k, t, _ = start("t2 latest -hda disks:a.img")
    case(k == "ERR" and "in use" in t, "disk in use by t1 refused: %s" % t)
    k, t, _ = start("t2 latest -cdrom disks:a.img")
    case(k == "ERR" and "in use" in t, "disk in use (read-only) refused: %s" % t)
    k, t, _ = start("t1 latest -fda disks:b.img")
    case(k == "ERR" and "running" in t, "name running refused")
    k, t, _ = start("t2 %s -m 2 -fda disks:b.img -cdrom images:boot.iso -net user,model=virtio,restrict=internet -control 127.0.0.1:%d,token=secret-token-1 -serial tcp:auto"
                    % (sha, free_port()))
    case(k == "OK" and "serial 127.0.0.1:" in t and "token secret-token-1" in t, "start t2: %s" % t)
    k, t, _ = start("t3 latest -m 1")
    case(k == "OK", "start t3 (exits 3)")
    time.sleep(1.0)
    k, t, d = c.cmd("list")
    d = d.decode() if d else ""
    case(k == "DATA" and "t1 build" in d and "t3 build" in d and "exited_3" in d, "list: %r" % d)
    case("secret-token-1" not in d and " token * serial 127.0.0.1:" in d and " token - serial -" in d, "list shows no tokens: %r" % d)
    k, t, _ = c.cmd("token t2")
    w = t.split()
    case(k == "OK" and len(w) == 4 and w[:2] == ["control", "secret-token-1"] and w[2] == "serial" and len(w[3]) == 32,
         "token t2: control and the forced serial token: %s" % t)
    SERIAL_TOKENS.append(w[3] if len(w) == 4 else "")
    k, t, _ = c.cmd("token t3")
    case(k == "OK" and t == "control - serial -", "token t3 (none): %s" % t)
    k, t, _ = c.cmd("token nosuch")
    case(k == "ERR", "token of an unknown instance: %s" % t)
    # vslop_serial.py mgr:t2: the port from list, the token from "token"
    env = dict(os.environ, VSLOP_MGR=addr, VSLOP_MGR_TOKEN=tok)
    r = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "vslop_serial.py"), "mgr:t2", "expect:fake serial hello",
                        "--timeout", "10", "--quiet"], env=env, capture_output=True, text=True, timeout=60)
    case(r.returncode == 0, "vslop_serial.py mgr:t2 with the serial token: %s %s" % (r.returncode, r.stderr[-300:]))
    k, t, d = c.cmd("log t1")
    log = d.decode() if d else ""
    case(k == "DATA" and '"user,nohost"' in log and '"console=ttyS0 quiet"' in log and
         os.path.join(B, "disks", "a.img") in log, "t1 got nohost, quoted -append and the real disk path: %r" % log)
    k, t, d = c.cmd("log t2 100000")
    case(k == "DATA" and '"user,nohost,model=virtio,restrict=internet"' in d.decode() and '"tcp:127.0.0.1:' in d.decode(),
         "t2 args (nohost added, model and restrict kept): %r" % d)
    case(k == "DATA" and (",token=%s\"" % SERIAL_TOKENS[-1]) in d.decode(), "t2's -serial got its token")
    # an older build (no serial tokens): -serial without one; ,token= refused
    old = fake.replace(b"pipe:NAME[,token=SECRET]", b"(older build)")
    write(os.path.join(B, "fake-old"), old)
    sha_old, _ = vslop_mgrctl.upload(c, os.path.join(B, "fake-old"))
    k, t, _ = start("t6 %s -serial tcp:auto" % sha_old)
    k2, t2, d2 = c.cmd("log t6")
    case(k == "OK" and ",token=" not in (d2 or b"").decode(), "older build: -serial without a token: %s %r" % (t, d2))
    c.cmd("kill t6")
    k, t, _ = start("t7 %s -serial tcp:auto,token=abcdefgh12" % sha_old)
    case(k == "ERR" and "older" in t, "older build: -serial ,token= refused: %s" % t)
    c.cmd("rminst t6")
    k, t, d = c.cmd("files")
    case(k == "DATA" and b"images:boot.iso 300 " in d and b"disks:a.img 4096" in d and b"secret" not in d, "files: %r" % d)

    # 4 running at most 3: t1, t2 (+t3 exited) -> t4 may start, a fifth not
    k, t, _ = start("t4 latest -cdrom images:boot.iso")
    k2, t2, _ = start("t5 latest -cdrom images:boot.iso")
    case(k == "OK" and k2 == "ERR" and "max-instances" in t2, "max instances 3: %s / %s" % (t, t2))

    # rmbuild while in use
    k, t, _ = c.cmd("rmbuild " + sha[:8])
    case(k == "ERR" and "in use" in t, "rmbuild in use refused")

    # --- stops
    k, t, _ = c.cmd("stop t1")
    case(k == "OK" and "powered off" in t and "exit 0" in t, "stop t1 through its control port: %s" % t)
    k, t, _ = c.cmd("stop t2")
    case(k == "OK" and "terminated" in t, "stop t2 (refuses poweroff): %s" % t)
    k, t, _ = c.cmd("kill t4")
    case(k == "OK" and "killed" in t, "kill t4: %s" % t)
    k, t, _ = c.cmd("stop nosuch")
    case(k == "ERR", "stop unknown")
    k, t, _ = c.cmd("rminst t1")
    case(k == "OK" and not os.path.exists(os.path.join(B, "mgr", "instances", "t1")), "rminst t1")
    # the folder is gone, the disk is free again
    k, t, _ = start("t1 latest -hda disks:a.img -create new.img 1")
    case(k == "OK", "start with -create in the instance folder: %s" % t)
    time.sleep(1.0)
    case(os.path.getsize(os.path.join(B, "mgr", "instances", "t1", "new.img")) == 1 << 20, "-create made the file")

    # --- shares, -nested, -kbd
    k, t, _ = start("t5 latest -hda disks:sh3/c.img")
    case(k == "OK", "start t5 with a disk in sh3: %s" % t)
    for sh in ("w=disks:sh3", "r=disks:sh3,ro"):
        k, t, _ = start("t6 latest -m 1 -share " + sh)
        case(k == "ERR" and "in use" in t, "share %s holding t5's disk refused: %s" % (sh, t))
    k, t, _ = start("t6 latest -m 1 -share w=disks:sh3/..")
    case(k == "ERR", "share sh3/.. (the --disks folder) refused: %s" % t)
    k, t, _ = start("t6 latest -m 1 -nested -gditext -kbd fi -rtc utc -vga virtio -uuid 0123abcd-4567-89ab-cdef-0011223344ff -guest-tools images:boot.iso -bios-vars disks:t6.vars -bios-vars-from images:boot.iso -display none -attach t6-x.1 -werror report -disk-reserve 500 -close background -on-crash exit -hd-bus virtio -audio wav:disks:t6.wav -share w=disks:sh1,uid=1000,reserve=500,gid=100 -share r=images:isodir,reserve=0,ro -usbdev 1-4 -usbdev usbip:127.0.0.1,busid=3-1.2")
    case(k == "OK", "start t6 with shares: %s" % t)
    time.sleep(0.5)
    k, t, d = c.cmd("log t6 100000")
    d = d.decode() if d else ""
    case(k == "DATA" and '"w=%s,reserve=500,uid=1000,gid=100"' % os.path.join(B, "disks", "sh1") in d and
         '"r=%s,ro,reserve=0"' % os.path.join(B, "images", "isodir") in d and '"-nested"' in d and '"fi"' in d and '"utc"' in d and
         '"virtio"' in d and '"-guest-tools", "%s"' % os.path.join(B, "images", "boot.iso") in d and
         '"0123abcd-4567-89ab-cdef-0011223344ff"' in d and '"-bios-vars", "%s"' % os.path.join(B, "disks", "t6.vars") in d and
         '"-usbdev", "1-4"' in d and '"-usbdev", "usbip:127.0.0.1:3240,busid=3-1.2"' in d and
         '"-bios-vars-from", "%s"' % os.path.join(B, "images", "boot.iso") in d and '"-display", "none"' in d and '"-attach", "t6-x.1"' in d and
         '"-werror", "report"' in d and '"-disk-reserve", "500"' in d and '"-close", "background"' in d and '"-on-crash", "exit"' in d and '"-sandbox"' not in d and '"-hd-bus", "virtio"' in d and
         '"-audio", "wav:%s"' % os.path.join(B, "disks", "t6.wav") in d,
         "t6 got the real share paths, -nested, -kbd, -rtc, -vga, -uuid, -guest-tools, -bios-vars, -display, -attach, -werror, -disk-reserve, -close, -on-crash, no -sandbox, -hd-bus, -audio and -usbdev: %r" % d[-800:])
    # -nested on|off, -agent off, -tpm none pass (2026-12-19); the
    # default TPM (-bios + -hda, no -tpm) is checked like a -tpm FILE: allowed
    # next to a disk in --disks (nothing added), "-tpm none" where not allowed
    c.cmd("kill t6")
    k, t, _ = start("t6 latest -m 1 -nested off -agent off -agent -nested on -tpm none -hyperv relaxed,stimer-direct -hyperv -fda disks:bootdemo.img")
    case(k == "OK", "start t6 with -nested off, -agent off: %s" % t)
    time.sleep(0.5)
    k, t, d = c.cmd("log t6 100000")
    d = d.decode() if d else ""
    case('"-nested", "off", "-agent", "off", "-agent", "-nested", "on", "-tpm", "none", "-hyperv", "relaxed,stimer-direct", "-hyperv", "-fda"' in d,
         "on/off, -tpm none and -hyperv [LIST] passed: %r" % d[-300:])
    c.cmd("kill t6")
    k, t, _ = start("t6 latest -m 1 -bios images:boot.iso -hda disks:b.img")
    case(k == "OK", "start t6 with -bios -hda: %s" % t)
    time.sleep(0.5)
    k, t, d = c.cmd("log t6 100000")
    d = d.decode() if d else ""
    case('"-hda"' in d and '"-tpm"' not in d, "default TPM next to the disk: allowed, nothing added: %r" % d[-300:])
    c.cmd("kill t6")
    os.symlink(os.path.join(B, "outside", "secret.img"), os.path.join(B, "disks", "a.img.tpm"))
    k, t, _ = start("t6 latest -m 1 -bios images:boot.iso -hda disks:a.img")
    case(k == "OK", "start t6 whose default TPM would leave the folders: %s" % t)
    time.sleep(0.5)
    k, t, d = c.cmd("log t6 100000")
    d = d.decode() if d else ""
    case('"-tpm", "none"' in d, "default TPM outside the folders: -tpm none added: %r" % d[-300:])
    c.cmd("kill t6")
    os.remove(os.path.join(B, "disks", "a.img.tpm"))
    k, t, _ = start("t6 latest -m 1 -nested maybe")
    case(k == "ERR", "-nested with another word refused: %s" % t)
    for bad in ("-audio wav:../x.wav", "-audio alsa", "-host-key f12", "-monitors 5", "-monitors 0"):
        k, t, _ = start("t7 latest -m 1 " + bad)
        case(k == "ERR", "%s refused: %s" % (bad, t))
    k, t, _ = start("t6 latest -m 1 -hda disks:sh1/../sh3/c.img")
    case(k == "ERR" and "in use" in t, "t5's disk through another path refused: %s" % t)
    for n in ("t5", "t6"):
        c.cmd("kill " + n)
    env_cases(c, start, case, tok, addr)

    # the real vslop, if built: exits by itself here (no /dev/kvm)
    real = os.path.join(ROOT, "build", "vslop")
    if os.path.exists(real):
        sha_r, _ = vslop_mgrctl.upload(c, real)
        k, t, _ = start("real %s -fda disks:bootdemo.img -net user" % sha_r)
        case(k == "OK", "start real vslop: %s" % t)
        for _ in range(50):
            d = c.cmd("list")[2].decode()
            if "real build" in d and "exited" in d.split("real build")[1].split("\n")[0]:
                break
            time.sleep(0.1)
        line = d.split("real build")[1].split("\n")[0]
        case("exited" in line or os.path.exists("/dev/kvm"), "real vslop ended without /dev/kvm: %s" % line)
        k, t, d = c.cmd("log real")
        case(k == "DATA" and len(d) > 0, "real vslop's console.log: %r" % d[:200])
    k, t, _ = c.cmd("rmbuild " + sha)
    case(k == "OK", "rmbuild once stopped: %s %s" % (k, t))

    # --- garbage
    rnd = random.Random(1)
    c2 = ctl(addr, tok)
    for i in range(300):
        n = rnd.randrange(1, 200)
        line = bytes(rnd.randrange(1, 256) for _ in range(n)).replace(b"\n", b" ")
        if rnd.random() < 0.3:
            line = rnd.choice([b"start ", b"upload ", b"log ", b"stop ", b"rmbuild ", b"start t9 latest "]) + line
        c2.s.sendall(line + b"\n")
        raw = c2.f.readline()
        if raw.startswith(b"DATA "):
            c2.f.read(int(raw.split()[1]))
            raw = b"OK"
        if raw.startswith(b"OK send"):     # a random upload line that parsed: abort it
            break
        if not (raw.startswith(b"ERR") or raw.startswith(b"OK")):
            case(False, "garbage line %d got %r" % (i, raw))
            break
    case(True, "")
    k, t, _ = c.cmd("help")
    case(k == "DATA", "still answers after garbage")
    c3 = socket.create_connection(("127.0.0.1", port))
    c3.sendall(tok.encode() + b"\n" + b"x" * 10000)
    f3 = c3.makefile("rb")
    r1, r2 = f3.readline(), f3.readline()
    case(r1.startswith(b"OK") and r2.startswith(b"ERR line too long"), "long line: %r %r" % (r1, r2))
    case(f3.readline() == b"", "long line closes the connection")
    c4 = socket.create_connection(("127.0.0.1", port))
    c4.sendall(os.urandom(3000) + b"\n")
    case(c4.makefile("rb").readline().startswith(b"ERR wrong token"), "random login refused")
    k, t, d = c.cmd("list")
    case(k == "DATA", "manager alive after it all")
    for x in (c, c2):
        x.close()
    for x in (c3, c4):
        x.close()
    f3.close()


def env_cases(c, start, case, tok, addr):
    """start NAME BUILD VAR=VALUE ...: the allowlist, refusals, and what the
    child really gets (the fake prints its VSLOP_* environment)."""
    def env_of(name):
        time.sleep(0.5)
        k, t, d = c.cmd("log %s 100000" % name)
        d = d.decode() if d else ""
        line = [x for x in d.splitlines() if x.startswith("fake vslop env: ")]
        return json.loads(line[-1][16:]) if line else None, d
    bad = [
        ("VSLOP_DEBUG=", "empty VSLOP_DEBUG"),
        ("VSLOP_DEBUG=stat,", "empty debug word"),
        ("VSLOP_DEBUG=Stat", "upper case debug word"),
        ("VSLOP_DEBUG=stat;rm", "shell metacharacter in VSLOP_DEBUG"),
        ("'VSLOP_DEBUG=stat net'", "space in VSLOP_DEBUG"),
        ("VSLOP_DEBUG=stat=1", "'=' in VSLOP_DEBUG"),
        ("VSLOP_DEBUG=%s" % ("a" * 25), "debug word of 25"),
        ("VSLOP_DEBUG=%s" % ",".join(["ab"] * 17), "17 debug words"),
        ("VSLOP_DEBUG=%s" % ",".join(["a" * 24] * 9), "VSLOP_DEBUG over 200 characters"),
        ("VSLOP_DEBUG=sandbox", "denied: sandbox"),
        ("VSLOP_DEBUG=stat,escapetest", "denied: escapetest"),
        ("VSLOP_DEBUG=escapebind", "denied: escapebind"),
        ("VSLOP_DEBUG=xsandboxy", "denied word inside another (strstr)"),
        ("VSLOP_DEBUG=stat VSLOP_DEBUG=net", "VSLOP_DEBUG twice"),
        ("VSLOP_GPUP_BOGUS=1", "unknown VSLOP_GPUP_ name"),
        ("VSLOP_GPUP_ADAPTER=", "empty GPU-PV value"),
        ("VSLOP_GPUP_ADAPTER=0:1$(id)", "shell metacharacters in a GPU-PV value"),
        ("VSLOP_GPUP_ADAPTER=0:1=2", "'=' in a GPU-PV value"),
        ("VSLOP_GPUP_STOREPATH=..", "'..' in a GPU-PV value"),
        ("VSLOP_GPUP_STOREPATH=a/b", "'/' in a GPU-PV value"),
        ("VSLOP_GPUP_STOREPATH=a\\b", "backslash in a GPU-PV value"),
        ("VSLOP_GPUP_NAME=%s" % ("x" * 65), "GPU-PV value of 65"),
        ("VSLOP_GPUP_%s=1" % ("A" * 25), "GPU-PV name too long"),
        ("vslop_debug=stat", "lower-case name"),
        ("PATH=/tmp", "PATH"),
        ("LD_PRELOAD=/tmp/x.so", "LD_PRELOAD"),
        ("VSLOP_LOG=debug", "another VSLOP_ variable"),
        ("VSLOP_SANDBOX_LOG=x", "VSLOP_SANDBOX_LOG"),
        ("VSLOP_MGR_TEST_TIMEOUTS=1,1,1", "the manager's own test knob"),
        ("=x", "no name"),
        ("VSLOP_DEBUG", "no '='"),
        (" ".join("VSLOP_GPUP_COPY=%d" % i for i in range(21)), "21 variables"),
        ("VSLOP_DEBUG=stat whatever -m 1", "a word that is neither VAR=VALUE nor an option"),
        ("-m 1 VSLOP_DEBUG=stat", "VAR=VALUE after the options"),
        ("-- VSLOP_DEBUG=stat -m 1", "VAR=VALUE after --"),
    ]
    for line, what in bad:
        k, t, _ = start("t7 latest %s" % line)
        case(k == "ERR", "env refused (%s): %s %s" % (what, k, t))
    case(c.cmd("start t7 latest VSLOP_DEBUG=\x01 -m 1")[0] == "ERR", "control character in VSLOP_DEBUG refused")
    # a line break ends the command: the rest is a second (unknown) command
    c.s.sendall(b"start t7 latest VSLOP_DEBUG=stat\nVSLOP_GPUP_COPY=1 -m 1\n")
    r1, r2 = c.f.readline(), c.f.readline()
    case(r1.startswith(b"OK started t7") and r2.startswith(b"ERR unknown command"), "newline splits the command: %r %r" % (r1, r2))
    c.cmd("kill t7")

    k, t, _ = start("t7 latest VSLOP_DEBUG=gpup,hyperv,stat VSLOP_GPUP_ADAPTER=0:1a2b3c "
                    "VSLOP_GPUP_GLOBAL_INSTANCE={01234567-89ab-cdef-0123-456789abcdef} VSLOP_GPUP_COPY=0x1 "
                    "VSLOP_GPUP_STOREPATH=nv_dispsig.inf_amd64_0123456789abcdef -- -cdrom images:boot.iso")
    case(k == "OK", "start with environment variables: %s %s" % (k, t))
    env, d = env_of("t7")
    case(env is not None and env.get("VSLOP_DEBUG") == "gpup,hyperv,stat" and env.get("VSLOP_GPUP_ADAPTER") == "0:1a2b3c" and
         env.get("VSLOP_GPUP_GLOBAL_INSTANCE") == "{01234567-89ab-cdef-0123-456789abcdef}" and
         env.get("VSLOP_GPUP_COPY") == "0x1" and env.get("VSLOP_GPUP_STOREPATH") == "nv_dispsig.inf_amd64_0123456789abcdef",
         "the child sees the variables: %r" % env)
    case(env is not None and "VSLOP_MGR_TOKEN" not in env and tok not in json.dumps(env) and tok not in d,
         "the manager's token (VSLOP_MGR_TOKEN, a variable holding it) is not passed on: %r" % env)
    case('"-cdrom"' in d and "VSLOP_DEBUG" not in d.split("fake vslop args: ")[1].split("\n")[0],
         "the variables are not arguments: %r" % d[-300:])
    c.cmd("kill t7")
    k, t, _ = start("t7 latest -m 64")
    env, d = env_of("t7")
    case(k == "OK" and env == {"VSLOP_DEBUG": "stat"}, "without variables: the manager's own environment as before: %r" % env)
    c.cmd("kill t7")
    # vslop_mgrctl.py's start: VAR=VALUE words before "--"
    r = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "vslop_mgrctl.py"), addr, tok, "start", "t7",
                        "latest", "VSLOP_DEBUG=gpup", "VSLOP_GPUP_IOSPACE_MB=4096", "--", "-m", "64", "-audio", "-host-key", "win",
                        "-monitors", "2", "-boot", "dc"], capture_output=True)
    env, d = env_of("t7")
    case(r.returncode == 0 and env == {"VSLOP_DEBUG": "gpup", "VSLOP_GPUP_IOSPACE_MB": "4096"} and
         '"-audio", "-host-key", "win", "-monitors", "2", "-boot", "dc"' in d,
         "vslop_mgrctl.py start with variables, -audio alone, -host-key, -monitors: %r %r %r" % (r.stderr, env, d[-300:]))
    c.cmd("kill t7")
    c.cmd("rminst t7")
    # the owner's Windows 11 GPU-PV test VM (its vm.cfg as options; docs/USAGE.md)
    img, dsk = os.path.join(B, "images"), os.path.join(B, "disks")
    os.makedirs(os.path.join(dsk, "w11"))
    os.makedirs(os.path.join(dsk, "w11out", "share"))
    for f in ("OVMF.fd", "vslop-tools.iso"):
        write(os.path.join(img, f), b"x" * 64)
    for f in ("disk.vdi", "tpm.state", "OVMF_VARS.fd"):
        write(os.path.join(dsk, "w11", f), b"\0" * 4096)
    line = ("w11 latest VSLOP_DEBUG=gpup -- -m 4096 -smp 2 -bios images:OVMF.fd -bios-vars disks:w11/OVMF_VARS.fd "
            "-hda disks:w11/disk.vdi -hd-bus ahci -boot dc -tpm disks:w11/tpm.state -tpm-protect user "
            "-net user,model=e1000e -usb -kbd fi -rtc local -host-key win -audio "
            "-uuid 11166c15-0123-4567-89ab-0123456789ab -hyperv on -guest-tools images:vslop-tools.iso "
            "-share share=%s -display window -control auto" % os.path.join(dsk, "w11out", "share"))
    k, t, _ = start(line)
    case(k == "OK" and "control 127.0.0.1:" in t, "the Windows 11 GPU-PV VM's options: %s %s" % (k, t))
    env, d = env_of("w11")
    case(env is not None and env.get("VSLOP_DEBUG") == "gpup" and '"-hyperv", "on", "-guest-tools"' in d and
         '"-audio", "-uuid"' in d and '"user,nohost,model=e1000e"' in d and '"-tpm-protect", "user"' in d,
         "the Windows 11 VM got them: %r %r" % (env, d[-400:]))
    c.cmd("kill w11")
    c.cmd("rminst w11")


def pe_cases():
    """--exe vslop.exe: only 64-bit PE files are taken."""
    port, tok = free_port(), "pe-token-" + "y" * 20
    mgr = start_mgr(["--dir", os.path.join(B, "mgr-pe"), "--port", str(port), "--token", tok, "--exe", "vslop.exe"], port)
    try:
        c = ctl("127.0.0.1:%d" % port, tok)
        k, t, _ = c.cmd("upload %s 100" % ("1" * 64))
        c.s.sendall(b"\x7fELF" + b"\0" * 96)
        r = c.f.readline()
        CASES[0] += 1
        check(r.startswith(b"ERR hash") or r.startswith(b"ERR not a 64-bit"), "PE: non-PE refused: %r" % r)
        fake = os.path.join(ROOT, "tests", "mgr_fake_vslop.py")
        try:
            vslop_mgrctl.upload(c, fake)
            check(False, "PE: a script was taken")
        except CtlError as e:
            check("PE" in str(e), "PE: script refused: %s" % e)
        exe = os.path.join(ROOT, "build", "vslop.exe")
        if os.path.exists(exe) and os.path.getsize(exe) <= 64 << 20:
            sha, how = vslop_mgrctl.upload(c, exe)
            CASES[0] += 1
            check(how == "stored" and os.path.isfile(os.path.join(B, "mgr-pe", "builds", sha, "vslop.exe")), "PE: build/vslop.exe stored")
        c.close()
    finally:
        mgr.terminate()
        mgr.wait(10)


def script(size, tag):
    """An uploadable "build" (#! script) of exactly `size` bytes."""
    b = ("#!/bin/sh\n# %s\n" % tag).encode()
    return b + b"#" * (size - len(b) - 1) + b"\n"


def raw_conn(port, host="127.0.0.1"):
    s = socket.create_connection((host, port), timeout=10)
    return s


def recv_all(s, limit=10):
    """Everything until the manager closes (or `limit` seconds)."""
    s.settimeout(limit)
    out = b""
    try:
        while True:
            d = s.recv(65536)
            if not d:
                break
            out += d
    except OSError:
        pass
    return out


def limits_cases():
    """--allow, --max-clients, --max-input-kb, the login/idle/upload
    deadlines, --max-builds, --max-builds-mb, --min-free-mb and the
    uploads-at-once cap (each refused with the manager still serving)."""
    def case(ok, what):
        CASES[0] += 1
        check(ok, what)

    env = {"VSLOP_MGR_TEST_TIMEOUTS": "2,4,2"}     # login 2 s, idle 4 s, upload grace 2 s
    # --- --allow: a source not on the list is refused before anything is read
    port, tok = free_port(), "lim-token-" + "z" * 20
    d0 = os.path.join(B, "mgr-allow")
    mgr = start_mgr(["--dir", d0, "--port", str(port), "--token", tok, "--allow", "192.0.2.7,198.51.100.0/24"], port)
    try:
        s = raw_conn(port)
        s.sendall((tok + "\nlist\n").encode())
        r = recv_all(s)
        s.close()
        case(r.startswith(b"ERR not allowed") and b"OK" not in r, "--allow: loopback refused when not listed: %r" % r)
    finally:
        mgr.terminate()
        mgr.wait(10)
    log = read(os.path.join(d0, "audit.log"), "r")
    case("not allowed" in log and tok not in log and "(login)" not in log, "--allow: refusal logged, no token, no login: %r" % log[-300:])
    lan = lan_addr()
    if lan:     # listening on all addresses: by default only loopback may connect
        port = free_port()
        mgr = start_mgr(["--dir", d0, "--listen", "0.0.0.0:%d" % port, "--token", tok], port)
        try:
            s = raw_conn(port, lan)
            r = recv_all(s)
            s.close()
            case(r.startswith(b"ERR not allowed"), "default allow list: %s refused: %r" % (lan, r))
            c = ctl("127.0.0.1:%d" % port, tok)
            case(c.cmd("builds")[0] == "DATA", "default allow list: loopback served")
            c.close()
        finally:
            mgr.terminate()
            mgr.wait(10)
        port = free_port()
        mgr = start_mgr(["--dir", d0, "--listen", "0.0.0.0:%d" % port, "--token", tok, "--allow", lan], port)
        try:
            c = ctl("%s:%d" % (lan, port), tok)
            case(c.cmd("builds")[0] == "DATA", "--allow %s: served" % lan)
            c.close()
        finally:
            mgr.terminate()
            mgr.wait(10)

    # --- the rest on one manager with small limits
    port = free_port()
    d1 = os.path.join(B, "mgr-lim")
    mgr = start_mgr(["--dir", d1, "--port", str(port), "--token", tok, "--max-clients", "3", "--max-input-kb", "8",
                     "--max-upload-mb", "1", "--max-builds", "3", "--max-builds-mb", "1"], port, env)
    addr = "127.0.0.1:%d" % port
    try:
        # login must finish within LOGIN_TIMEOUT in all, however it drips
        s = raw_conn(port)
        t0 = time.monotonic()
        for ch in tok[:5]:
            s.sendall(ch.encode())
            time.sleep(0.5)
        r = recv_all(s, 10)
        s.close()
        case(r == b"ERR timed out; closing\n" and time.monotonic() - t0 < 5, "login deadline: a dripped token line is cut off (%r after %.1f s)" %
             (r, time.monotonic() - t0))
        # idle: logged in, nothing sent
        s = raw_conn(port)
        s.sendall((tok + "\n").encode())
        t0 = time.monotonic()
        r = recv_all(s, 15)
        s.close()
        case(r.startswith(b"OK vslop_mgr") and r.endswith(b"ERR timed out; closing\n") and 3 < time.monotonic() - t0 < 10, "idle deadline closes the connection (%r)" % r)
        # --max-input-kb: blank lines get no reply but count
        c = ctl(addr, tok)
        try:
            c.s.sendall(b"\n" * (9 << 10))
            r = c.f.readline()
        except OSError:
            r = b""
        case(r.startswith(b"ERR too much input"), "--max-input-kb: closed after 8 KB: %r" % r)
        c.s.close()
        # --max-clients 3
        cs = [ctl(addr, tok) for _ in range(3)]
        s = raw_conn(port)
        r = recv_all(s, 5)
        s.close()
        case(r.startswith(b"ERR busy"), "--max-clients: the fourth is refused: %r" % r)
        for c in cs:
            c.close()
        time.sleep(0.3)
        c = ctl(addr, tok)
        case(c.cmd("builds")[0] == "DATA", "served again once the others left")
        # uploads: per file (1 MB)
        big = script((1 << 20) + 1, "big")
        k, t, _ = c.cmd("upload %s %d" % (hashlib.sha256(big).hexdigest(), len(big)))
        case(k == "ERR" and "size" in t, "--max-upload-mb: %s %s" % (k, t))
        # at most 2 uploads at once (a third is refused, and freed when one ends)
        a1, a2 = ctl(addr, tok), ctl(addr, tok)
        p1, p2 = script(1000, "p1"), script(1000, "p2")
        case(a1.cmd("upload %s %d" % (hashlib.sha256(p1).hexdigest(), 1000))[1] == "send 1000" and
             a2.cmd("upload %s %d" % (hashlib.sha256(p2).hexdigest(), 1000))[1] == "send 1000", "two uploads started")
        p3 = script(1000, "p3")
        k, t, _ = c.cmd("upload %s 1000" % hashlib.sha256(p3).hexdigest())
        case(k == "ERR" and "busy" in t, "a third upload at once refused: %s %s" % (k, t))
        a1.s.sendall(p1)
        case(a1.f.readline().startswith(b"OK stored"), "first of two stored")
        # the other one stalls: cut off after the upload grace, its place freed
        a2.s.sendall(p2[:500])
        r = recv_all(a2.s, 10)
        case(r == b"ERR timed out; closing\n", "stalled upload cut off: %r" % r)
        a1.close(); a2.s.close()
        time.sleep(0.3)
        case(not [f for f in os.listdir(os.path.join(d1, "builds")) if f.startswith(".upload-")], "no partial upload left")
        c.s.close()
        c = ctl(addr, tok)      # (the first one went idle meanwhile)
        # --max-builds-mb 1: p1 (1000 bytes) stored; 600 KB fits, a second 600 KB does not
        q1, q2 = script(600 << 10, "q1"), script(600 << 10, "q2")
        path = os.path.join(B, "q1")
        write(path, q1)
        case(vslop_mgrctl.upload(c, path)[1] == "stored", "600 KB stored")
        k, t, _ = c.cmd("upload %s %d" % (hashlib.sha256(q2).hexdigest(), len(q2)))
        case(k == "ERR" and "--max-builds-mb" in t, "--max-builds-mb: %s %s" % (k, t))
        # --max-builds 3: p1, q1 and one more; the fourth refused
        path = os.path.join(B, "p3")
        write(path, p3)
        case(vslop_mgrctl.upload(c, path)[1] == "stored", "third build stored")
        p4 = script(1000, "p4")
        k, t, _ = c.cmd("upload %s 1000" % hashlib.sha256(p4).hexdigest())
        case(k == "ERR" and "--max-builds" in t, "--max-builds: %s %s" % (k, t))
        case(c.cmd("rmbuild %s" % hashlib.sha256(q1).hexdigest())[0] == "OK", "rmbuild")
        k, t, _ = c.cmd("upload %s 1000" % hashlib.sha256(p4).hexdigest())
        case(k == "OK" and t == "send 1000", "room again after rmbuild: %s %s" % (k, t))
        c.s.sendall(p4)
        case(c.f.readline().startswith(b"OK stored"), "p4 stored")
        c.close()
    finally:
        mgr.terminate()
        mgr.wait(10)
    log = read(os.path.join(d1, "audit.log"), "r")
    case("busy" in log and "timed out" in log and "too much input" in log and tok not in log,
         "limits logged, no token: %r" % log[-400:])

    # --- --min-free-mb: more than the drive has
    port = free_port()
    mgr = start_mgr(["--dir", os.path.join(B, "mgr-free"), "--port", str(port), "--token", tok,
                     "--min-free-mb", str(1 << 40)], port)
    try:
        c = ctl("127.0.0.1:%d" % port, tok)
        p = script(1000, "free")
        k, t, _ = c.cmd("upload %s 1000" % hashlib.sha256(p).hexdigest())
        case(k == "ERR" and "--min-free-mb" in t, "--min-free-mb: %s %s" % (k, t))
        c.close()
    finally:
        mgr.terminate()
        mgr.wait(10)
    # --- bad limits and --allow values refused at start
    for bad in (["--allow", "not-an-address"], ["--max-clients", "0"], ["--max-input-kb", "1"]):
        r = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "vslop_mgr.py"), "--dir", os.path.join(B, "mgr-bad"),
                            "--port", str(free_port())] + bad, capture_output=True, timeout=30)
        case(r.returncode == 2, "refused at start: %s (%d)" % (" ".join(bad), r.returncode))


def out_dir():
    return os.path.join(B, "outside")


def lan_addr():
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("192.0.2.1", 9))
        a = s.getsockname()[0]
        s.close()
        return None if a.startswith("127.") else a
    except OSError:
        return None


if __name__ == "__main__":
    sys.exit(main())
