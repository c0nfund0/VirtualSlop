#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""vslop_mgr.py - start and stop vslop instances on this host for a client in
a vslop guest (Python 3, standard library only; Windows, and Linux for tests).

The owner's development machine runs in one long-lived ("stable") vslop
instance with -net user: it reaches this host's 127.0.0.1 as 10.0.2.2, and so
this manager. Through it an agent in that guest uploads new vslop builds,
starts test instances with them (Windows, Ubuntu, ...), drives them through
their control ports (tools/vslop_ctl.py, 10.0.2.2:PORT) and stops them. The
stable instance itself is never touched: its disk is given with --protect.

  vslop_mgr.py --dir DIR [--port PORT | --listen ADDR:PORT]
               [--token SECRET | --token-file FILE]
               [--images DIR]... [--disks DIR]... [--protect PATH]...
               [--max-instances N] [--max-upload-mb N] [--max-builds N]
               [--max-builds-mb N] [--min-free-mb N] [--max-clients N]
               [--max-input-kb N] [--allow ADDR[,ADDR]...] [--exe NAME]

  --dir DIR         the manager's own folder: DIR/builds/<sha256>/vslop.exe,
                    DIR/instances/NAME/ (each instance's working folder and
                    console.log), DIR/audit.log
  --port PORT       listen on 127.0.0.1:PORT (default 5599)
  --listen A:P      listen on another address: anyone who can reach it and
                    knows the token can run programs on this host; warned
  --token / --token-file   the secret a client must send first; without
                    either a random one is made and printed
  --images DIR      a folder of images instances may READ (ISOs, firmware,
                    kernels); repeatable
  --disks DIR       a folder of images instances may WRITE (hard disks, TPM
                    state); repeatable. Each instance may also write in its
                    own folder DIR/instances/NAME
  --protect PATH    a file or folder no instance may use at all (the stable
                    instance's disk); repeatable
  --allow A[,A]     source addresses (or networks, 10.0.2.0/24) a client
                    may connect from; repeatable. Default: loopback
                    (127.0.0.0/8, ::1) and the address it listens on. Any
                    other is refused at once, before anything is read
  --max-clients N   connections at once (default 4); more get "ERR busy"
  --max-input-kb N  command bytes one connection may send in all (default
                    1024; uploads count separately); past it it is closed.
                    The token line must arrive within 10 s, every later
                    line within 600 s of the previous reply
  --max-upload-mb N one upload's size (default 64)
  --max-builds N    stored builds (default 32), uploads in progress counted
  --max-builds-mb N all of DIR/builds together, uploads in progress
                    counted (default 1024)
  --min-free-mb N   refuse an upload that would leave less than N MB free
                    on DIR's drive (default 1024). At most 2 uploads at
                    once; each must arrive at 1 MB/s or better (plus 60 s)
  --exe NAME        the program's name inside a build folder (default
                    vslop.exe on Windows, vslop elsewhere). A name ending in
                    .exe must be a 64-bit PE executable; others must start
                    with an ELF header or #! (for tests on Linux)

Protocol (as vslop's control port, tools/vslop_ctl.py): lines of text, at
most 4096 bytes; the first line is the token. Each command gets one reply:
  OK [text] | ERR text | DATA n [what] followed by exactly n bytes.
Commands:
  help                       this list
  upload SHA256 SIZE         -> "OK send SIZE", then the client sends SIZE
                             bytes, -> "OK stored SHA256"; or "OK exists
                             SHA256" at once (nothing to send)
  builds                     the stored builds (DATA)
  rmbuild SHA                remove a build no running instance uses
  start NAME BUILD [VAR=VALUE...] [--] ARG...
                             start a build (full SHA256, a unique prefix of
                             8+ digits, or "latest") with vslop's arguments,
                             quoted as a shell would ('...' or "...", no
                             backslash escapes); -> "OK started NAME pid N
                             [control 127.0.0.1:P token T] [serial
                             127.0.0.1:P]" (the serial line's token: see
                             "token"). The words between BUILD and the
                             first option (or "--") are environment
                             variables for this instance; only those under
                             "Environment" below
  stop NAME                  power off through its control port, else
                             terminate; then kill if it does not end
  kill NAME                  end it at once
  list                       instances (DATA): name, build, pid, state,
                             uptime, control port, "token *" (never the
                             token itself), serial port
  token NAME                 -> "OK control T serial T": the instance's
                             control and serial tokens ("-" for none)
  log NAME [BYTES]           the end of its console.log (DATA)
  files                      images in the allowed folders (DATA)
  rminst NAME                delete a stopped instance's folder
  quit                       close the connection

Environment (start NAME BUILD VAR=VALUE ...; at most 20, each name once):
  VSLOP_DEBUG=WORD[,WORD]... vslop's debug traces: 1 to 16 words of
                             [a-z0-9_]{1,24}, 200 characters at most. vslop
                             matches a trace name anywhere in the string
                             (strstr), so these are refused wherever they
                             appear, also inside another word: sandbox (a
                             SANDBOX_DEBUG build's seccomp log mode: blocked
                             calls allowed), escapetest and escapebind (the
                             sandbox self-test: open host files, start a
                             program, take a port). The other traces only
                             log, slow vslop down or switch an emulation
                             path (nofast, dboff, noromd, gpup...); none
                             gives the guest more of this host
  VSLOP_GPUP_*=VALUE         GPU-PV experiment settings, the names
                             dev_gpupv.c / vslop.c read (GPUP_ENV_NAMES
                             below); VALUE 1 to 64 of A-Z a-z 0-9 : . _ { }
                             - (hex, LUID HI:LO, GUID, decimal), not ".."
  Nothing else (no PATH, no other VSLOP_*). The instance gets the
  manager's own environment with these set over it; variables whose value
  is the manager's token, and VSLOP_MGR*, are removed. Each start's
  variables go into the audit log.

A Windows 11 GPU-PV test instance, for example (all of it allowed):
  start w11 latest VSLOP_DEBUG=gpup,hyperv VSLOP_GPUP_ADAPTER=0:1a2b3c \
    -bios images:OVMF.fd -bios-vars disks:w11.vars -hda disks:w11.vdi \
    -hd-bus nvme -tpm disks:w11.tpm -tpm-protect user -m 8192 -smp 4 \
    -usb -rtc local -vga virtio -net user,model=e1000e -hyperv on \
    -control auto -serial tcp:auto -share drv=images:gpup-drv,ro \
    -display window
  (-monitors N too, for builds that have it). There is no -config/vm.cfg
  here (nor -drive/-nic): write a VM's settings as these options. Most of
  vm.cfg's keys are an option's name without the '-' (docs/VM_FORMAT.md);
  its first "disk = X,bus=B" line is -hda X -hd-bus B, its first CD -cdrom.

Rules start enforces (each instance is a vslop the guest may not escape):
  - only options vslop knows; every file argument resolves (symlinks and
    junctions followed) inside an allowed folder: read-only use in --images,
    --disks or the instance's folder; writing (-hda, -fda, -tpm, -bios-vars, -create,
    -screenshot) in --disks or the instance's folder. -bios + -hda without
    -tpm: vslop's default TPM file (DISK.tpm) is checked the same way, and
    -tpm none is passed where it would not be allowed. A path is absolute, or
    relative to the instance's folder, or images:REL / disks:REL
  - -share TAG=DIR[,ro][,reserve=MB][,uid=N][,gid=N]: DIR a folder below --disks (not --disks itself) or
    in the instance's folder; with ,ro below --images too; never holding or
    held by --protect, nor holding another running instance's files
  - nothing under --protect; no disk another running instance uses
  - -net user becomes -net user,nohost (,model= and ,restrict=internet stay; ,host is
    refused): a test instance cannot reach this host (this manager, control
    ports, other services on 127.0.0.1)
  - -control and -serial tcp: listen on 127.0.0.1 only; PORT may be
    "auto"; -control gets a random token if none is given, and so does
    -serial (tcp:PORT[,token=T]) when the build knows serial tokens (vslop
    from 2026-12-19; older builds get none). Not pipe: (a guest could not
    reach it)
  - -usbdev BUSID or usbip:127.0.0.1[:PORT],busid=BUSID: this host's USB/IP
    server only (a device its owner shared with usbipd bind), at most 4
Instances keep running if the manager ends; a new manager does not know them.
"""
import argparse
import datetime
import hashlib
import hmac
import ipaddress
import os
import re
import secrets
import shlex
import shutil
import socket
import subprocess
import sys
import threading
import time

WINDOWS = os.name == "nt"
LINE_MAX = 4096
LOGIN_TIMEOUT = 10          # seconds for the whole token line
IDLE_TIMEOUT = 600          # seconds for each later line
UPLOADS_AT_ONCE = 2
UPLOAD_GRACE = 60           # an upload of N MB gets UPLOAD_GRACE + N seconds
if os.environ.get("VSLOP_MGR_TEST_TIMEOUTS"):   # tests/test_mgr.py only: "LOGIN,IDLE,GRACE" seconds
    LOGIN_TIMEOUT, IDLE_TIMEOUT, UPLOAD_GRACE = (float(x) for x in os.environ["VSLOP_MGR_TEST_TIMEOUTS"].split(","))
REFUSED_LOG_EVERY = 60      # seconds between audit lines for one refused source
NAME_RE = re.compile(r"^[a-z0-9-]{1,32}$")
SHA_RE = re.compile(r"^[0-9a-f]{64}$")
TOKEN_RE = re.compile(r"^[A-Za-z0-9._~+/=-]{8,128}$")
WIN_DEVICES = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$", "CLOCK$"} | \
    {"COM%d" % i for i in range(10)} | {"LPT%d" % i for i in range(10)}

# vslop's options (src/vslop.c and src/vslop_kvm.c usage). Kind of value:
#   None  a flag;  "opt-onoff" a flag that may be followed by on or off
#   (-nested: off by default, -agent: on by default);  "opt-hyperv" a flag
#   that may be followed by on, off or a feature list (vslop checks the
#   names);  "opt-audio" a flag that may be followed by its sink;  "ro"/"rw" a file
#   read / written;  "tpm" a file written, or none;  "out" a file vslop
#   creates;  other strings: checked by check_value()
OPTIONS = {
    "-m": "uint", "-smp": "smp", "-boot": "boot", "-append": "text",
    "-kernel": "ro", "-initrd": "ro", "-bios": "ro", "-cdrom": "ro", "-guest-tools": "ro",
    "-hda": "rw", "-fda": "rw", "-tpm": "tpm", "-tpm-protect": "tpmprotect", "-bios-vars": "rw", "-bios-vars-from": "ro", "-screenshot": "out",
    "-create": "create",           # -create PATH MB: two values
    "-net": "net", "-control": "control", "-serial": "serial", "-accel": "accel",
    "-nofast": None, "-noapic": None, "-ahci": None, "-ide": None, "-usb": None,
    "-nested": "opt-onoff", "-gditext": None, "-kbd": "kbd", "-rtc": "rtc", "-vga": "vga", "-gpu3d": "opt-onoff", "-share": "share", "-uuid": "uuid",
    "-display": "display", "-attach": "attach", "-werror": "werror", "-disk-reserve": "uint", "-close": "close",
    "-on-crash": "oncrash",
    "-hd-bus": "hdbus", "-virtio-blk-empty": None,
    "-agent": "opt-onoff", "-rng": "opt-onoff", "-noagent": None, "-agent-dir": "agentdir", "-agent-clip": "agentmode", "-agent-files": "agentmode",
    "-virtio-input": None, "-profile": "profile", "-audio": "opt-audio", "-host-key": "hostkey",
    "-mem-pages": "mempages", "-hyperv": "opt-hyperv", "-monitors": "monitors",
    "-usbdev": "usbdev",           # a host USB device from the USB/IP server on this host only
    # Linux build only (scripted runs)
    "-keys": "text", "-expect": "text", "-waitfor": "text", "-failon": "text",
    "-timeout": "uint", "-settle": "uint", "-batch": None, "-trace": None, "-iotrace": None,
}


class Refused(Exception):
    pass


# Environment variables a client may give an instance (start NAME BUILD
# VAR=VALUE ...; the docstring's "Environment"). Nothing else is passed.
#
# GPU-PV settings: the names src/dev/dev_gpupv.c (gpupv_env() and the
# global channel's set-up) and src/vslop.c (whp_gpup_host()) read with
# getenv(), on feature/gpup-vmbus as of 2026-12-29. Update this list when
# those files read a new VSLOP_GPUP_* name (grep -o 'VSLOP_GPUP_[A-Z0-9_]*').
GPUP_ENV_NAMES = frozenset((
    "VSLOP_GPUP_ADAPTER", "VSLOP_GPUP_COPY", "VSLOP_GPUP_DDI", "VSLOP_GPUP_FLAGS",
    "VSLOP_GPUP_GIAI_PAD", "VSLOP_GPUP_GLOBAL_FLAGS", "VSLOP_GPUP_GLOBAL_INSTANCE",
    "VSLOP_GPUP_HOSTCAPS", "VSLOP_GPUP_IFVER", "VSLOP_GPUP_INSTANCE", "VSLOP_GPUP_IOSPACE_MB",
    "VSLOP_GPUP_KMTTYPE", "VSLOP_GPUP_NAME", "VSLOP_GPUP_STOREPATH", "VSLOP_GPUP_TYPES",
    "VSLOP_GPUP_VGPU_LUID", "VSLOP_GPUP_DELAY_OFFER", "VSLOP_GPUP_QAI48", "VSLOP_GPUP_REFUSE_LEN",
))
GPUP_NAME_RE = re.compile(r"VSLOP_GPUP_[A-Z0-9_]{1,24}")   # fullmatch() (no "$": it lets a final \n through)
GPUP_VALUE_RE = re.compile(r"[A-Za-z0-9:._{}-]{1,64}")
# VSLOP_DEBUG trace names that weaken or probe the process sandbox
# (src/host/sandbox_posix.c, sandbox_win.c, src/core/sandbox.c): "sandbox"
# puts a SANDBOX_DEBUG build's seccomp filter in log mode (blocked calls
# allowed); "escapetest"/"escapebind" make vslop open host files, start a
# program and bind a port to show the sandbox stops them. vslop's
# debug_on() matches with strstr(), so each is refused anywhere in the value.
DEBUG_DENIED = ("sandbox", "escapetest", "escapebind")
DEBUG_WORD_RE = re.compile(r"[a-z0-9_]{1,24}")
ENV_MAX = 20


def check_env(words):
    """VAR=VALUE words from start -> {VAR: VALUE}; Refused for anything
    not on the allowlist above."""
    env = {}
    if len(words) > ENV_MAX:
        raise Refused("at most %d environment variables" % ENV_MAX)
    for w in words:
        name, eq, val = w.partition("=")
        if not eq or not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]{0,63}", name):
            raise Refused("expected VAR=VALUE or an option before the first option, got %r" % w[:60])
        if name in env:
            raise Refused("%s given twice" % name)
        if name == "VSLOP_DEBUG":
            ws = val.split(",")
            if not val or len(val) > 200 or len(ws) > 16 or not all(DEBUG_WORD_RE.fullmatch(x) for x in ws):
                raise Refused("VSLOP_DEBUG: 1 to 16 comma-separated words of a-z 0-9 _ (1-24 each), 200 characters at most")
            bad = [d for d in DEBUG_DENIED if d in val]
            if bad:
                raise Refused("VSLOP_DEBUG: %s not allowed here (it weakens or probes the sandbox)" % ",".join(bad))
        elif GPUP_NAME_RE.fullmatch(name):
            if name not in GPUP_ENV_NAMES:
                raise Refused("%s: not a GPU-PV setting vslop reads" % name)
            if not GPUP_VALUE_RE.fullmatch(val) or ".." in val:
                raise Refused("%s: VALUE is 1 to 64 of A-Z a-z 0-9 : . _ { } - (no \"..\")" % name)
        else:
            raise Refused("environment variable %s not allowed (only VSLOP_DEBUG and VSLOP_GPUP_*)" % name[:64])
        env[name] = val
    return env


def norm(p):
    return os.path.normcase(os.path.realpath(p))


def inside(path, root):
    """path and root normalised (norm()); 1 if path is root or under it."""
    try:
        return os.path.commonpath([path, root]) == root
    except ValueError:      # other drive
        return False


def file_key(p):
    """What makes two names the same file: (device, inode) if it exists
    (hard links too), else the normalised path."""
    try:
        st = os.stat(p)
        if st.st_ino:
            return ("id", st.st_dev, st.st_ino)
    except OSError:
        pass
    return ("path", norm(p))


def tcp_free_port():
    s = socket.socket()
    try:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]
    finally:
        s.close()


def is_executable(head, exe_name):
    """head: the file's first 4 KB at least, or all of it."""
    if exe_name.lower().endswith(".exe"):
        if len(head) < 0x40 or head[:2] != b"MZ":
            return False
        pe = int.from_bytes(head[0x3C:0x40], "little")
        if pe + 6 > len(head) or head[pe:pe + 4] != b"PE\0\0":
            return False
        return int.from_bytes(head[pe + 4:pe + 6], "little") == 0x8664   # AMD64
    return head[:4] == b"\x7fELF" or head[:2] == b"#!"


class Instance:
    def __init__(self, name, build, folder):
        self.name, self.build, self.folder = name, build, folder
        self.proc = None
        self.t0 = time.time()
        self.ctl_port = self.ctl_token = self.serial_port = self.serial_token = None
        self.ro, self.rw = set(), set()     # file_key()s
        self.rop, self.rwp = set(), set()   # the same files' norm()ed paths
        self.dirs = []                      # -share folders: (norm()ed path, read-only)
        self.env = {}                       # the client's environment variables (check_env())
        self.log = None
        self.how = ""

    def running(self):
        return self.proc is not None and self.proc.poll() is None


class Manager:
    def __init__(self, a):
        self.dir = os.path.realpath(a.dir)
        self.builds_dir = os.path.join(self.dir, "builds")
        self.inst_dir = os.path.join(self.dir, "instances")
        for d in (self.dir, self.builds_dir, self.inst_dir):
            os.makedirs(d, exist_ok=True)
        self.images = [self._root(d, "--images") for d in a.images]
        self.disks = [self._root(d, "--disks") for d in a.disks]
        self.protect = []
        for p in a.protect:
            if not os.path.exists(p):
                raise SystemExit("vslop_mgr: --protect %s: no such file or folder" % p)
            self.protect.append((norm(p), file_key(p), os.path.isdir(p)))
        self.exe = a.exe
        self.max_inst = a.max_instances
        self.max_upload = a.max_upload_mb << 20
        self.max_builds = a.max_builds
        self.max_builds_bytes = a.max_builds_mb << 20
        self.min_free = a.min_free_mb << 20
        self.max_clients = a.max_clients
        self.max_input = a.max_input_kb << 10
        self.allow = a.allow_nets
        self.token = a.token
        self.lock = threading.Lock()          # the state below
        self.inst = {}
        self.clients = 0
        self.uploads = {}                     # in progress: id -> bytes reserved
        self.refused_at = {}                  # source -> [last audit line time, refusals since]
        for f in os.listdir(self.builds_dir):     # left by a manager that ended mid-upload
            if f.startswith(".upload-"):
                try:
                    os.unlink(os.path.join(self.builds_dir, f))
                except OSError:
                    pass
        self.audit_lock = threading.Lock()
        self.audit_f = open(os.path.join(self.dir, "audit.log"), "a", encoding="utf-8")

    def _root(self, d, opt):
        if not os.path.isdir(d):
            raise SystemExit("vslop_mgr: %s %s: no such folder" % (opt, d))
        r = norm(d)
        me = os.path.normcase(self.dir)
        if inside(r, me) or inside(me, r):
            raise SystemExit("vslop_mgr: %s %s overlaps the manager's own folder %s" % (opt, d, self.dir))
        return r

    # ------------------------------------------------------------ audit log
    def audit(self, peer, cmd, result):
        cmd = re.sub(r"token=\S+", "token=*", cmd)[:300]
        result = re.sub(r"token \S+", "token *", result.split("\n", 1)[0])[:300]
        line = "%s %s %r -> %s\n" % (datetime.datetime.now().isoformat(timespec="seconds"), peer, cmd, result)
        with self.audit_lock:
            self.audit_f.write(line)
            self.audit_f.flush()

    # --------------------------------------------------------------- builds
    def build_path(self, sha):
        return os.path.join(self.builds_dir, sha, self.exe)

    SERIAL_TOKEN_MARK = b"pipe:NAME[,token=SECRET]"   # in vslop's -serial message since serial tokens

    def knows_serial_token(self, sha):
        """Does this build take -serial tcp:PORT,token=T? (Older builds
        refuse the option and would not start.)"""
        if not hasattr(self, "_serial_tok"):
            self._serial_tok = {}
        if sha not in self._serial_tok:
            try:
                with open(self.build_path(sha), "rb") as f:
                    self._serial_tok[sha] = self.SERIAL_TOKEN_MARK in f.read()
            except OSError:
                self._serial_tok[sha] = False
        return self._serial_tok[sha]

    def list_builds(self):
        out = []
        for sha in os.listdir(self.builds_dir):
            p = self.build_path(sha)
            if SHA_RE.match(sha) and os.path.isfile(p):
                out.append((os.path.getmtime(p), sha, os.path.getsize(p)))
        return sorted(out)

    def find_build(self, b):
        bl = self.list_builds()
        if b == "latest":
            if not bl:
                raise Refused("no builds; upload one")
            return bl[-1][1]
        if not re.match(r"^[0-9a-f]{8,64}$", b or ""):
            raise Refused("BUILD: a SHA256, a prefix of 8 or more hex digits, or latest")
        m = [sha for _, sha, _ in bl if sha.startswith(b)]
        if len(m) != 1:
            raise Refused("no such build" if not m else "ambiguous build prefix")
        return m[0]

    def builds_bytes(self):
        n = 0
        for top, _, files in os.walk(self.builds_dir):
            for f in files:
                try:
                    n += os.lstat(os.path.join(top, f)).st_size
                except OSError:
                    pass
        return n

    def allowed(self, ip):
        try:
            a = ipaddress.ip_address(ip.split("%", 1)[0])
        except ValueError:
            return False
        if a.version == 6 and a.ipv4_mapped:
            a = a.ipv4_mapped
        return any(a in n for n in self.allow)

    def in_use(self, sha):
        return [i.name for i in self.inst.values() if i.build == sha and i.running()]

    # ----------------------------------------------------------- arguments
    def resolve(self, value, inst, mode):
        """mode "ro", "rw" or "out" (created by vslop, must not be a
        directory; "create": must not exist). Returns the real path."""
        if not value or len(value) > 1024 or any(ord(c) < 32 for c in value):
            raise Refused("bad file name %r" % value[:80])
        ro_roots = self.images + self.disks + [norm(inst.folder)]
        rw_roots = self.disks + [norm(inst.folder)]
        roots = ro_roots if mode == "ro" else rw_roots
        if value.startswith("images:") or value.startswith("disks:"):
            kind, rel = value.split(":", 1)
            base = self.images if kind == "images" else self.disks
            if not base:
                raise Refused("no --%s folder given to the manager" % kind)
            cands = [os.path.join(b, rel) for b in base]
            p = next((c for c in cands if os.path.exists(c)), cands[0])
        elif os.path.isabs(value) or (WINDOWS and re.match(r"^[A-Za-z]:", value)):
            p = value
        else:
            p = os.path.join(inst.folder, value)
        # Windows: no streams (a:b), devices (NUL, COM1), \\?\ or UNC forms,
        # no names Windows would quietly change (trailing dot or space)
        drive, rest = os.path.splitdrive(p)
        if WINDOWS and (not re.match(r"^[A-Za-z]:$", drive) or p.startswith("\\\\")):
            raise Refused("%s: only paths on a drive letter" % value)
        if ":" in rest:
            raise Refused("%s: ':' is not allowed in a path" % value)
        for comp in re.split(r"[\\/]", rest):
            if comp.split(".")[0].upper().rstrip(" ") in WIN_DEVICES or (comp not in ("", ".", "..") and comp[-1] in ". "):
                raise Refused("%s: device names and names ending in '.' or ' ' are not allowed" % value)
        real = norm(p)
        if not any(inside(real, r) for r in roots):
            raise Refused("%s: outside the folders an instance may %s" % (value, "read" if mode == "ro" else "write"))
        if mode == "ro" and not os.path.isfile(real):
            raise Refused("%s: no such file" % value)
        if os.path.isdir(real):
            raise Refused("%s: is a folder" % value)
        if mode == "create" and os.path.lexists(real):
            raise Refused("%s: exists already" % value)
        if mode != "ro" and not os.path.isdir(os.path.dirname(real)):
            raise Refused("%s: no such folder" % value)
        k = file_key(real)
        for pn, pk, pdir in self.protect:
            if k == pk or real == pn or (pdir and inside(real, pn)):
                raise Refused("%s: protected" % value)
        (inst.ro if mode == "ro" else inst.rw).add(k)
        (inst.rop if mode == "ro" else inst.rwp).add(real)
        return real   # AUD-19: the checked resolution, not a second realpath() (TOCTOU)

    def resolve_dir(self, value, inst, ro):
        """-share's folder: below (not equal to) a --disks folder or in the
        instance's folder; with ,ro below an --images folder too. Never a
        protected path, nor one holding or held by a protected path."""
        if not value or len(value) > 1024 or any(ord(c) < 32 for c in value):
            raise Refused("bad folder name %r" % value[:80])
        if value.startswith("images:") or value.startswith("disks:"):
            kind, rel = value.split(":", 1)
            base = self.images if kind == "images" else self.disks
            if not base:
                raise Refused("no --%s folder given to the manager" % kind)
            p = os.path.join(base[0], rel)
        elif os.path.isabs(value) or (WINDOWS and re.match(r"^[A-Za-z]:", value)):
            p = value
        else:
            p = os.path.join(inst.folder, value)
        drive, rest = os.path.splitdrive(p)
        if WINDOWS and (not re.match(r"^[A-Za-z]:$", drive) or p.startswith("\\\\")):
            raise Refused("%s: only paths on a drive letter" % value)
        if ":" in rest:
            raise Refused("%s: ':' is not allowed in a path" % value)
        for comp in re.split(r"[\\/]", rest):
            if comp.split(".")[0].upper().rstrip(" ") in WIN_DEVICES or (comp not in ("", ".", "..") and comp[-1] in ". "):
                raise Refused("%s: device names and names ending in '.' or ' ' are not allowed" % value)
        real = norm(p)
        if not os.path.isdir(real) or os.path.islink(p):
            raise Refused("%s: no such folder" % value)
        below = lambda r: inside(real, r) and real != r
        ok = any(below(r) for r in self.disks) or inside(real, norm(inst.folder))
        if ro:
            ok = ok or any(below(r) for r in self.images)
        if not ok:
            raise Refused("%s: a share must be a folder below --disks%s or in the instance's folder"
                          % (value, " or --images" if ro else ""))
        for pn, pk, pdir in self.protect:
            if inside(real, pn) or inside(pn, real):
                raise Refused("%s: protected" % value)
        inst.dirs.append((real, ro))
        return os.path.realpath(p)

    @staticmethod
    def share_conflict(a, b):
        """1 if a -share folder of one instance holds a file the other uses
        in a way that clashes (a written file, or any file in a writable share)."""
        for d, ro in a.dirs:
            for f in b.rwp | (set() if ro else b.rop):
                if inside(f, d):
                    return 1
            for d2, ro2 in b.dirs:
                if not (ro and ro2) and (inside(d, d2) or inside(d2, d)):
                    return 1
        return 0

    def check_value(self, kind, opt, v, inst):
        if kind == "uint":
            if not re.match(r"^[0-9]{1,7}$", v):
                raise Refused("%s wants a number" % opt)
        elif kind == "smp":
            if not re.match(r"^[0-9]{1,2}$", v) or not 1 <= int(v) <= 64:
                raise Refused("-smp wants 1 to 64")
        elif kind == "boot":
            if not re.match(r"^[acdn]{1,4}$", v):
                raise Refused("-boot wants letters a c d")
        elif kind == "text":
            if len(v) > 1024 or "\n" in v or "\r" in v or "\0" in v:
                raise Refused("%s: text too long or with line breaks" % opt)
        elif kind == "kbd":
            if v not in ("us", "fi"):
                raise Refused("-kbd: us or fi")
        elif kind == "rtc":
            if v not in ("utc", "local"):
                raise Refused("-rtc: utc or local")
        elif kind == "tpmprotect":
            if v not in ("user", "none"):
                raise Refused("-tpm-protect: user or none")
        elif kind == "mempages":
            if v not in ("small", "large", "auto"):
                raise Refused("-mem-pages: small, large or auto")
        elif kind == "hostkey":    # src/ui_vmwin.h ui_hostkey_defs
            if v not in ("rctrl", "win", "ralt+rshift", "ralt", "menu", "scrolllock", "rshift", "lctrl", "lalt"):
                raise Refused("-host-key: rctrl, win, ralt+rshift, ralt, menu, scrolllock, rshift, lctrl or lalt")
        elif kind == "monitors":
            if v not in ("1", "2", "3", "4"):
                raise Refused("-monitors: 1 to 4")
        elif kind == "vga":
            if v not in ("std", "virtio"):
                raise Refused("-vga: std or virtio")
        elif kind == "audio":      # -audio's optional value: on, host, none, off or wav:FILE (a file vslop writes)
            if v in ("on", "host", "none", "off"):
                return v
            if not v.startswith("wav:") or len(v) < 5:
                raise Refused("-audio: host, none or wav:FILE")
            return "wav:" + self.resolve(v[4:], inst, "out")
        elif kind == "profile":
            if v != "secure":
                raise Refused("-profile: secure")
        elif kind == "werror":
            if v not in ("stop", "report"):
                raise Refused("-werror: stop or report")
        elif kind == "oncrash":
            if v not in ("stop", "exit"):
                raise Refused("-on-crash: stop or exit")
        elif kind == "hdbus":
            if v not in ("ide", "ahci", "sata", "virtio", "nvme"):
                raise Refused("-hd-bus: ide, ahci, virtio or nvme")
        elif kind == "display":
            if v not in ("window", "none", "sdl", "term"):
                raise Refused("-display: window or none (Linux: sdl, term)")
        elif kind == "close":
            if v not in ("ask", "background", "shutdown", "poweroff"):
                raise Refused("-close: ask, background, shutdown or poweroff")
        elif kind == "attach":
            if not re.match(r"^[A-Za-z0-9_-][A-Za-z0-9._-]{0,47}$", v):
                raise Refused("-attach NAME: 1-48 of letters, digits, - _ . (not starting with .)")
        elif kind == "uuid":
            if not re.match(r"^\{?[0-9A-Fa-f]{8}(-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}\}?$", v):
                raise Refused("-uuid: xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx")
        elif kind == "share":
            tag, eq, d = v.partition("=")
            if not eq or not re.match(r"^[A-Za-z0-9_.-]{1,36}$", tag):
                raise Refused("-share TAG=DIR[,ro][,reserve=MB][,uid=N][,gid=N]: TAG is 1-36 of letters, digits, _ . -")
            ro, reserve, ids = False, None, {}
            while True:    # options at the end, in any order, each once (as vslop reads them)
                m = re.search(r",(ro|reserve=([^,]*)|([ug]id)=([^,]*))$", d)
                if not m:
                    break
                if m.group(1) == "ro":
                    if ro:
                        raise Refused("-share: ,ro given twice")
                    ro = True
                elif m.group(3):
                    if m.group(3) in ids:
                        raise Refused("-share: ,%s= given twice" % m.group(3))
                    if not re.match(r"^[0-9]{1,9}$", m.group(4)):
                        raise Refused("-share: %s=N takes a whole number (0-999999999)" % m.group(3))
                    ids[m.group(3)] = int(m.group(4))
                else:
                    if reserve is not None:
                        raise Refused("-share: ,reserve= given twice")
                    if not re.match(r"^[0-9]{1,7}$", m.group(2)):
                        raise Refused("-share: reserve=MB takes a whole number of MB (0-9999999)")
                    reserve = int(m.group(2))
                d = d[:m.start()]
            if "," in d:
                raise Refused("-share: ',' is not allowed in the folder name")
            return "%s=%s%s%s%s" % (tag, self.resolve_dir(d, inst, ro), ",ro" if ro else "",
                                    ",reserve=%d" % reserve if reserve is not None else "",
                                    "".join(",%s=%d" % (k, ids[k]) for k in ("uid", "gid") if k in ids))
        elif kind == "agentmode":
            if v not in ("both", "to-guest", "from-guest", "off"):
                raise Refused("%s: both, to-guest, from-guest or off" % opt)
        elif kind == "agentdir":
            return self.resolve_dir(v, inst, False)
        elif kind == "usbdev":
            # The server on this host only (vslop connects to it, not the
            # guest): ID, or usbip:127.0.0.1[:PORT],busid=ID. Another host
            # would let an instance reach this host's network; a device is
            # shared only once its owner bound it (usbipd bind).
            busid = r"[0-9]{1,3}-[0-9]{1,3}(\.[0-9]{1,3}){0,5}"
            if re.match(r"^%s$" % busid, v):
                return v
            m = re.match(r"^usbip:127\.0\.0\.1(:([0-9]{1,5}))?,busid=(%s)$" % busid, v)
            if not m or (m.group(2) and not 1 <= int(m.group(2)) <= 65535):
                raise Refused("-usbdev: BUSID or usbip:127.0.0.1[:PORT],busid=BUSID (this host's USB/IP server only)")
            return "usbip:127.0.0.1:%s,busid=%s" % (m.group(2) or "3240", m.group(3))
        elif kind == "accel":
            if v not in ("whp", "hyperv", "kvm", "auto"):
                raise Refused("-accel: whp, kvm or auto")
        elif kind == "net":
            if v == "none":
                return v
            parts = v.split(",")
            opts = parts[1:]
            if "host" in opts:
                raise Refused("-net: ,host refused: test instances may not reach this host")
            models = [o for o in opts if o.startswith("model=")]
            allowed = ("nohost", "restrict=internet", "model=e1000e", "model=virtio")
            if (parts[0] != "user" or any(o not in allowed for o in opts)
                    or len(models) > 1 or any(opts.count(o) > 1 for o in opts)):
                raise Refused("-net: user[,restrict=internet][,model=e1000e|virtio] (made user,nohost) or none; "
                              "test instances may not reach this host")
            # ,nohost spelled out: the default since 2026-12-18, and what older
            # vslop builds (uploaded test builds) need to be told
            return ",".join(["user", "nohost"] + [o for o in opts if o != "nohost"])
        elif kind == "control":
            addr, _, tok = v.partition(",")
            if tok and not tok.startswith("token="):
                raise Refused("-control: [127.0.0.1:]PORT[,token=SECRET]")
            tok = tok[6:] if tok else secrets.token_hex(16)
            if not TOKEN_RE.match(tok):
                raise Refused("-control: the token must be 8 to 128 of A-Z a-z 0-9 . _ ~ + / = -")
            inst.ctl_port = self._port(addr, "-control")
            inst.ctl_token = tok
            return "127.0.0.1:%d,token=%s" % (inst.ctl_port, tok)
        elif kind == "serial":
            addr, _, tok = v.partition(",")
            if not addr.startswith("tcp:") or (tok and not tok.startswith("token=")):
                raise Refused("-serial: tcp:[127.0.0.1:]PORT[,token=SECRET] only")
            tok = tok[6:]
            if tok and not TOKEN_RE.match(tok):
                raise Refused("-serial: the token must be 8 to 128 of A-Z a-z 0-9 . _ ~ + / = -")
            inst.serial_port = self._port(addr[4:], "-serial")
            if self.knows_serial_token(inst.build):
                inst.serial_token = tok or secrets.token_hex(16)
                return "tcp:127.0.0.1:%d,token=%s" % (inst.serial_port, inst.serial_token)
            if tok:
                raise Refused("-serial: this build does not know ,token= (an older vslop)")
            return "tcp:127.0.0.1:%d" % inst.serial_port
        else:
            raise Refused("internal: unknown kind %s" % kind)
        return v

    def _port(self, addr, opt):
        host, _, port = addr.rpartition(":")
        if host not in ("", "127.0.0.1"):
            raise Refused("%s: listens on 127.0.0.1 only" % opt)
        if port in ("auto", "0"):
            return tcp_free_port()
        if not re.match(r"^[0-9]{1,5}$", port) or not 1 <= int(port) <= 65535:
            raise Refused("%s: PORT 1-65535 or auto" % opt)
        return int(port)

    def check_args(self, args, inst):
        out, i = [], 0
        while i < len(args):
            opt = args[i]
            if opt == "-sandbox":   # gone (2026-12-19): the process sandbox is always on
                raise Refused("-sandbox: the sandbox is always on; the option is gone")
            if opt not in OPTIONS:
                raise Refused("unknown or not allowed: %r" % opt[:60])
            kind = OPTIONS[opt]
            if kind is None:
                out.append(opt); i += 1; continue
            if kind == "opt-onoff":
                out.append(opt); i += 1
                if i < len(args) and args[i] in ("on", "off"):
                    out.append(args[i]); i += 1
                continue
            if kind == "opt-hyperv":   # as vslop's hv_is_value(): lower-case names, '-' and ','
                out.append(opt); i += 1
                if i < len(args) and re.match(r"^[a-z,][a-z,-]{0,199}$", args[i]):
                    out.append(args[i]); i += 1
                continue
            if kind == "opt-audio":    # as vslop's hda_option(): the next word unless it is an option
                out.append(opt); i += 1
                if i < len(args) and not args[i].startswith("-"):
                    out.append(self.check_value("audio", opt, args[i], inst)); i += 1
                continue
            need = 2 if kind == "create" else 1
            if i + need >= len(args):
                raise Refused("%s needs %d value%s" % (opt, need, "s" if need > 1 else ""))
            if kind == "create":
                path = self.resolve(args[i + 1], inst, "create")
                self.check_value("uint", opt, args[i + 2], inst)
                out += [opt, path, args[i + 2]]
            elif kind == "tpm":
                v = args[i + 1]
                out += [opt, v if v == "none" else self.resolve(v, inst, "rw")]
            elif kind in ("ro", "rw", "out"):
                out += [opt, self.resolve(args[i + 1], inst, kind)]
            else:
                out += [opt, self.check_value(kind, opt, args[i + 1], inst)]
            i += 1 + need
        if out.count("-usbdev") > 4:
            raise Refused("-usbdev: at most 4 devices")
        self.default_tpm(out, inst)
        return out

    TPM_DEFAULT_MARK = b"-tpm none: no TPM"   # in vslop's help since the default TPM (2026-12-19)

    def knows_default_tpm(self, sha):
        """Does this build give -bios + -hda a TPM by default (DISK.tpm)?"""
        if not hasattr(self, "_tpm_def"):
            self._tpm_def = {}
        if sha not in self._tpm_def:
            try:
                with open(self.build_path(sha), "rb") as f:
                    self._tpm_def[sha] = self.TPM_DEFAULT_MARK in f.read()
            except OSError:
                self._tpm_def[sha] = False
        return self._tpm_def[sha]

    def default_tpm(self, out, inst):
        """vslop puts the TPM's state next to the disk (-hda's name + .tpm)
        when -bios and -hda are given without -tpm: the same path rules as
        an explicit -tpm (written, in --disks or the instance's folder, not
        protected), and it counts as one of the instance's written files.
        Refused there: -tpm none."""
        if "-tpm" in out or "-bios" not in out or "-hda" not in out:
            return
        if "-profile" in out and out[out.index("-profile") + 1] == "secure":   # no default TPM there
            return
        if not self.knows_default_tpm(inst.build):
            return
        hda = out[out.index("-hda") + 1]
        try:
            self.resolve(hda + ".tpm", inst, "rw")
        except Refused:
            out += ["-tpm", "none"]

    # ------------------------------------------------------------ commands
    def cmd_start(self, words):
        if len(words) < 2:
            raise Refused("start NAME BUILD [VAR=VALUE...] [--] ARG...")
        name, build = words[0], words[1]
        if not NAME_RE.match(name):
            raise Refused("NAME: 1 to 32 of a-z 0-9 -")
        sha = self.find_build(build)
        old = self.inst.get(name)
        if old and old.running():
            raise Refused("%s is running" % name)
        if sum(1 for i in self.inst.values() if i.running()) >= self.max_inst:
            raise Refused("already %d instances running (--max-instances)" % self.max_inst)
        folder = os.path.join(self.inst_dir, name)
        os.makedirs(folder, exist_ok=True)
        if os.path.islink(folder) or not inside(norm(folder), norm(self.inst_dir)):
            raise Refused("instance folder is not a plain folder")
        inst = Instance(name, sha, os.path.realpath(folder))
        rest = words[2:]
        n = 0     # VAR=VALUE words: up to the first option or "--"
        while n < len(rest) and rest[n] != "--" and not rest[n].startswith("-"):
            n += 1
        inst.env = check_env(rest[:n])
        if n < len(rest) and rest[n] == "--":
            n += 1
        args = self.check_args(rest[n:], inst)
        if len(args) > 64:
            raise Refused("too many arguments")
        for o in self.inst.values():
            if o.running() and (inst.rw & (o.rw | o.ro) or inst.ro & o.rw
                                or self.share_conflict(inst, o) or self.share_conflict(o, inst)):
                raise Refused("a file is in use by running instance %s" % o.name)
        logp = os.path.join(folder, "console.log")
        if os.path.exists(logp):
            os.replace(logp, logp + ".1")
        inst.log = open(logp, "wb")
        kw = {}
        if WINDOWS:
            kw["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.CREATE_NO_WINDOW
        else:
            kw["start_new_session"] = True
        try:
            inst.proc = subprocess.Popen([self.build_path(sha)] + args, cwd=folder, stdin=subprocess.DEVNULL, env=self.child_env(inst.env),
                                         stdout=inst.log, stderr=subprocess.STDOUT, close_fds=True, shell=False, **kw)
        except OSError as e:
            raise Refused("cannot start: %s" % e)
        finally:
            inst.log.close()     # the child has its own handle
            inst.log = None
        inst.t0 = time.time()
        self.inst[name] = inst
        r = "started %s pid %d" % (name, inst.proc.pid)
        if inst.ctl_port:
            r += " control 127.0.0.1:%d token %s" % (inst.ctl_port, inst.ctl_token)
        if inst.serial_port:
            r += " serial 127.0.0.1:%d" % inst.serial_port
        return r

    def child_env(self, extra):
        """The manager's environment, without its test knobs (VSLOP_MGR*) or
        anything holding its token, with the client's checked variables over it."""
        env = {k: v for k, v in os.environ.items()
               if not k.upper().startswith("VSLOP_MGR") and self.token not in v}
        env.update(extra)
        return env

    def _get(self, words, usage):
        if len(words) != 1 or not NAME_RE.match(words[0]):
            raise Refused(usage)
        i = self.inst.get(words[0])
        if not i:
            raise Refused("no instance %s" % words[0])
        return i

    def _finish(self, i, how):
        i.how = how

    def cmd_stop(self, i, grace=15):
        """Called without self.lock (it waits)."""
        if not i.running():
            return "%s was not running (exit %s)" % (i.name, i.proc.returncode)
        how = "terminated"
        if i.ctl_port:
            try:
                with socket.create_connection(("127.0.0.1", i.ctl_port), timeout=5) as s:
                    f = s.makefile("rb")
                    s.sendall(i.ctl_token.encode() + b"\n")
                    if f.readline().startswith(b"OK"):
                        s.sendall(b"poweroff\n")
                        if f.readline().startswith(b"OK"):
                            how = "powered off"
            except OSError:
                pass
        if how == "powered off":
            try:
                i.proc.wait(grace)
            except subprocess.TimeoutExpired:
                how = "terminated"
        if how == "terminated":
            i.proc.terminate()
            try:
                i.proc.wait(5)
            except subprocess.TimeoutExpired:
                i.proc.kill()
                i.proc.wait(5)
                how = "killed"
        self._finish(i, how)
        return "stopped %s exit %s (%s)" % (i.name, i.proc.returncode, how)

    def cmd_kill(self, i):
        if not i.running():
            return "%s was not running (exit %s)" % (i.name, i.proc.returncode)
        i.proc.kill()
        i.proc.wait(10)
        self._finish(i, "killed")
        return "killed %s exit %s" % (i.name, i.proc.returncode)

    def cmd_list(self):
        rows = []
        now = time.time()
        for n in sorted(self.inst):
            i = self.inst[n]
            run = i.running()
            state = "running" if run else "exited %s%s" % (i.proc.returncode, " (%s)" % i.how if i.how else "")
            # "token *": the column stays (older clients count columns),
            # the token does not - "token NAME" gives it to whoever asks
            rows.append("%s build %s pid %d %s up %ds control %s token %s serial %s" % (
                n, i.build[:12], i.proc.pid, state.replace(" ", "_"), int(now - i.t0),
                "127.0.0.1:%d" % i.ctl_port if i.ctl_port else "-", "*" if i.ctl_token else "-",
                "127.0.0.1:%d" % i.serial_port if i.serial_port else "-"))
        return "".join(r + "\n" for r in rows)

    def cmd_token(self, words):
        if len(words) != 1 or not NAME_RE.match(words[0]):
            raise Refused("token NAME")
        i = self.inst.get(words[0])
        if not i:
            raise Refused("no instance %s" % words[0])
        return "control %s serial %s" % (i.ctl_token or "-", i.serial_token or "-")

    def cmd_log(self, words):
        if not 1 <= len(words) <= 2 or not NAME_RE.match(words[0]):
            raise Refused("log NAME [BYTES]")
        n = 8192
        if len(words) == 2:
            if not re.match(r"^[0-9]{1,8}$", words[1]):
                raise Refused("BYTES: a number")
            n = min(int(words[1]), 1 << 20)
        p = os.path.join(self.inst_dir, words[0], "console.log")
        if not os.path.isfile(p):
            raise Refused("no log for %s" % words[0])
        with open(p, "rb") as f:
            f.seek(0, 2)
            size = f.tell()
            f.seek(max(0, size - n))
            return f.read(n)

    def cmd_files(self):
        out, count = [], 0
        for kind, roots in (("images", self.images), ("disks", self.disks)):
            for r in roots:
                for top, dirs, files in os.walk(r):
                    depth = os.path.relpath(top, r).count(os.sep)
                    if depth >= 3:
                        dirs[:] = []
                    for fn in sorted(files):
                        p = os.path.join(top, fn)
                        if os.path.islink(p) or not os.path.isfile(p):
                            continue
                        count += 1
                        if count > 2000:
                            out.append("... more not shown\n")
                            return "".join(out)
                        rel = os.path.relpath(p, r).replace(os.sep, "/")
                        out.append("%s:%s %d %s\n" % (kind, rel, os.path.getsize(p), p))
        return "".join(out)

    def cmd_rminst(self, words):
        if len(words) != 1 or not NAME_RE.match(words[0]):
            raise Refused("rminst NAME")
        i = self.inst.get(words[0])
        if i and i.running():
            raise Refused("%s is running" % words[0])
        folder = os.path.join(self.inst_dir, words[0])
        if not os.path.isdir(folder) or os.path.islink(folder):
            raise Refused("no folder for %s" % words[0])
        shutil.rmtree(folder)
        self.inst.pop(words[0], None)
        return "removed %s" % words[0]


# ------------------------------------------------------------- connection
class Conn:
    def __init__(self, m, s, peer):
        self.m, self.s, self.peer = m, s, "%s:%d" % peer[:2]
        self.buf = b""
        self.nread = 0          # command bytes read so far (uploads not counted)

    def recv_until(self, deadline, n):
        """recv() of up to n bytes, raising socket.timeout at deadline."""
        left = deadline - time.monotonic()
        if left <= 0:
            raise socket.timeout("timed out")
        self.s.settimeout(left)
        return self.s.recv(n)

    def line(self, timeout=IDLE_TIMEOUT):
        """The next line, or None at the end. Refused if too long, if the
        connection has sent more than --max-input-kb in all, or (timeout)
        if the line is not complete within `timeout` seconds."""
        deadline = time.monotonic() + timeout
        while b"\n" not in self.buf:
            if len(self.buf) > LINE_MAX:
                raise Refused("line too long")
            room = self.m.max_input - self.nread
            if room <= 0:
                raise Refused("too much input on one connection (--max-input-kb)")
            d = self.recv_until(deadline, min(65536, room))
            if not d:
                return None
            self.nread += len(d)
            self.buf += d
        ln, self.buf = self.buf.split(b"\n", 1)
        if len(ln) > LINE_MAX:
            raise Refused("line too long")
        return ln.rstrip(b"\r").decode("latin-1")

    def send(self, text):
        self.s.sendall(text.encode("utf-8", "replace") + b"\n")

    def data(self, what, b):
        if isinstance(b, str):
            b = b.encode("utf-8", "replace")
        self.s.sendall(("DATA %d %s\n" % (len(b), what)).encode() + b)

    def run(self):
        m = self.m
        try:
            tok = self.line(LOGIN_TIMEOUT)
            if tok is None:
                return
            # constant time, and the same time whatever the length sent
            if not hmac.compare_digest(hashlib.sha256(tok.encode("latin-1")).digest(),
                                       hashlib.sha256(m.token.encode("latin-1")).digest()):
                m.audit(self.peer, "(login)", "ERR wrong token")
                self.send("ERR wrong token")
                return
            m.audit(self.peer, "(login)", "OK")
            self.send("OK vslop_mgr")
            while True:
                ln = self.line()
                if ln is None:
                    return
                if not ln.strip():
                    continue
                try:
                    kind, text = self.command(ln)
                except Refused as e:
                    kind, text = "ERR", str(e)
                    self.send("ERR " + text)
                except socket.timeout:
                    raise       # (an upload cut off: what follows is not a command)
                except (OSError, ValueError, subprocess.SubprocessError) as e:
                    kind, text = "ERR", "%s: %s" % (type(e).__name__, e)
                    self.send("ERR " + text)
                m.audit(self.peer, ln, "%s %s" % (kind, text if kind != "DATA" else ""))
                if kind == "QUIT":
                    self.send("OK bye")
                    return
        except Refused as e:
            m.audit(self.peer, "(input)", "ERR %s; closed" % e)
            try:
                self.send("ERR %s; closing" % e)
            except OSError:
                pass
        except socket.timeout:
            m.audit(self.peer, "(input)", "ERR timed out; closed")
            try:
                self.send("ERR timed out; closing")
            except OSError:
                pass
        except OSError:
            pass
        finally:
            self.s.close()
            with m.lock:
                m.clients -= 1

    def command(self, ln):
        """Runs one command, sends the reply; returns (kind, text) for the log."""
        m = self.m
        words = ln.split()
        cmd, rest = words[0], words[1:]
        if cmd == "help" and not rest:
            self.data("text", __doc__[__doc__.index("Commands:"):__doc__.index("Rules start")])
            return "DATA", ""
        if cmd == "quit" and not rest:
            return "QUIT", ""
        if cmd == "upload":
            return self.upload(rest)
        if cmd == "start":
            lx = shlex.shlex(ln[len("start"):], posix=True)
            lx.whitespace_split, lx.escape, lx.commenters = True, "", ""
            try:
                args = list(lx)
            except ValueError as e:
                raise Refused("quoting: %s" % e)
            with m.lock:
                r = m.cmd_start(args)
                env = m.inst[args[0]].env
            self.send("OK " + r)
            # values are not secret, but checked: no spaces, no "token=";
            # a line each (the audit log cuts a line at 300 characters)
            for kv in sorted(env.items()) or [("(none)", "")]:
                m.audit(self.peer, "(start %s env)" % args[0], "%s=%s" % kv if kv[1] else kv[0])
            return "OK", r
        if cmd == "token":
            with m.lock:
                r = m.cmd_token(rest)
            self.send("OK " + r)
            return "OK", "tokens of %s" % rest[0]      # the audit log keeps no tokens
        if cmd in ("stop", "kill"):
            with m.lock:
                i = m._get(rest, "%s NAME" % cmd)
                if cmd == "kill":
                    r = m.cmd_kill(i)
            if cmd == "stop":
                r = m.cmd_stop(i)
            self.send("OK " + r)
            return "OK", r
        if cmd in ("list", "builds", "files", "log") or cmd in ("rmbuild", "rminst"):
            with m.lock:
                if cmd == "list" and not rest:
                    b = m.cmd_list()
                elif cmd == "builds" and not rest:
                    b = "".join("%s %d %s inuse %s\n" % (sha, size, time.strftime("%Y-%m-%dT%H:%M:%S", time.localtime(t)),
                                                       ",".join(m.in_use(sha)) or "-")
                                for t, sha, size in m.list_builds())
                elif cmd == "files" and not rest:
                    b = m.cmd_files()
                elif cmd == "log":
                    b = m.cmd_log(rest)
                elif cmd == "rmbuild" and len(rest) == 1:
                    sha = m.find_build(rest[0])
                    if m.in_use(sha):
                        raise Refused("in use by %s" % ",".join(m.in_use(sha)))
                    shutil.rmtree(os.path.join(m.builds_dir, sha))
                    self.send("OK removed %s" % sha)
                    return "OK", "removed %s" % sha
                elif cmd == "rminst":
                    r = m.cmd_rminst(rest)
                    self.send("OK " + r)
                    return "OK", r
                else:
                    raise Refused("%s: wrong arguments (try help)" % cmd)
            self.data("log" if cmd == "log" else "text", b)
            return "DATA", ""
        raise Refused("unknown command (try help)")

    def upload(self, rest):
        m = self.m
        if len(rest) != 2 or not SHA_RE.match(rest[0].lower()) or not re.match(r"^[0-9]{1,10}$", rest[1]):
            raise Refused("upload SHA256 SIZE")
        sha, size = rest[0].lower(), int(rest[1])
        if size < 64 or size > m.max_upload:
            raise Refused("size must be 64 bytes to %d MB" % (m.max_upload >> 20))
        key = secrets.token_hex(8)
        with m.lock:
            if os.path.exists(os.path.join(m.builds_dir, sha)):
                self.send("OK exists %s" % sha)
                return "OK", "exists"
            if len(m.uploads) >= UPLOADS_AT_ONCE:
                raise Refused("busy: %d uploads in progress; try again" % len(m.uploads))
            if len(m.list_builds()) + len(m.uploads) >= m.max_builds:
                raise Refused("already %d builds (--max-builds); rmbuild one" % m.max_builds)
            used = m.builds_bytes() + sum(m.uploads.values())
            if used + size > m.max_builds_bytes:
                raise Refused("the builds folder would hold %d MB, over its %d MB (--max-builds-mb); rmbuild one" %
                              ((used + size) >> 20, m.max_builds_bytes >> 20))
            free = shutil.disk_usage(m.builds_dir).free - sum(m.uploads.values())
            if free - size < m.min_free:
                raise Refused("the manager's drive would have less than %d MB free (--min-free-mb)" % (m.min_free >> 20))
            m.uploads[key] = size
        tmp = os.path.join(m.builds_dir, ".upload-%s" % key)
        h = hashlib.sha256()
        head = b""
        try:
            self.send("OK send %d" % size)
            with open(tmp, "wb") as f:
                left = size
                if self.buf:
                    d, self.buf = self.buf[:left], self.buf[left:]
                    f.write(d); h.update(d); head += d[:4096]; left -= len(d)
                deadline = time.monotonic() + UPLOAD_GRACE + (size >> 20)
                while left:
                    d = self.recv_until(deadline, min(left, 1 << 20))
                    if not d:
                        raise OSError("connection closed during upload")
                    f.write(d); h.update(d)
                    if len(head) < 4096:
                        head += d[:4096 - len(head)]
                    left -= len(d)
            if h.hexdigest() != sha:
                raise Refused("hash mismatch: got %s" % h.hexdigest())
            if not is_executable(head, m.exe):
                raise Refused("not %s" % ("a 64-bit Windows executable (PE, AMD64)" if m.exe.lower().endswith(".exe")
                                          else "an executable (ELF or #!)"))
            with m.lock:
                d = os.path.join(m.builds_dir, sha)
                if os.path.exists(d):
                    self.send("OK exists %s" % sha)
                    return "OK", "exists"
                os.mkdir(d)
                if not WINDOWS:
                    os.chmod(tmp, 0o755)
                os.replace(tmp, os.path.join(d, m.exe))
            self.send("OK stored %s" % sha)
            return "OK", "stored %s" % sha
        finally:
            if os.path.exists(tmp):
                os.unlink(tmp)
            with m.lock:
                m.uploads.pop(key, None)


def refuse(m, s, peer, why):
    """Close a connection nothing has been read from; one audit line per
    source a minute (a flood cannot fill the log)."""
    try:
        s.sendall(("ERR %s\n" % why).encode())
    except OSError:
        pass
    s.close()
    now = time.monotonic()
    with m.lock:
        r = m.refused_at.get(peer[0])
        if r and now - r[0] < REFUSED_LOG_EVERY:
            r[1] += 1
            return
        n = r[1] if r else 0
        if len(m.refused_at) > 1024:
            m.refused_at.clear()
        m.refused_at[peer[0]] = [now, 0]
    m.audit("%s:%d" % peer[:2], "(connect)", "ERR %s%s" % (why, "; %d more refused since" % n if n else ""))


def serve(m, ls):
    while True:
        s, peer = ls.accept()
        if not m.allowed(peer[0]):
            refuse(m, s, peer, "not allowed from this address (--allow)")
            continue
        with m.lock:
            busy = m.clients >= m.max_clients
            if not busy:
                m.clients += 1
        if busy:
            refuse(m, s, peer, "busy: too many clients")
            continue
        threading.Thread(target=Conn(m, s, peer).run, daemon=True).start()


def main(argv=None):
    if sys.version_info < (3, 8):
        raise SystemExit("vslop_mgr: needs Python 3.8 or later (os.path.realpath must follow links)")
    ap = argparse.ArgumentParser(description="vslop instance manager (see the top of this file)")
    ap.add_argument("--dir", required=True)
    ap.add_argument("--port", type=int, default=5599)
    ap.add_argument("--listen", help="ADDR:PORT, other than 127.0.0.1 (warned)")
    ap.add_argument("--token")
    ap.add_argument("--token-file")
    ap.add_argument("--images", action="append", default=[])
    ap.add_argument("--disks", action="append", default=[])
    ap.add_argument("--protect", action="append", default=[])
    ap.add_argument("--max-instances", type=int, default=4)
    ap.add_argument("--max-upload-mb", type=int, default=64)
    ap.add_argument("--max-builds", type=int, default=32)
    ap.add_argument("--max-builds-mb", type=int, default=1024)
    ap.add_argument("--min-free-mb", type=int, default=1024)
    ap.add_argument("--max-clients", type=int, default=4)
    ap.add_argument("--max-input-kb", type=int, default=1024)
    ap.add_argument("--allow", action="append", default=[])
    ap.add_argument("--exe", default="vslop.exe" if WINDOWS else "vslop")
    a = ap.parse_args(argv)
    if not re.match(r"^[A-Za-z0-9._-]{1,64}$", a.exe) or a.exe in (".", ".."):
        ap.error("--exe: a plain file name")
    host, port = "127.0.0.1", a.port
    if a.listen:
        host, _, p = a.listen.rpartition(":")
        if not host or not p.isdigit():
            ap.error("--listen ADDR:PORT")
        port = int(p)
        if host.startswith("[") and host.endswith("]"):
            host = host[1:-1]
        if host != "127.0.0.1":
            print("vslop_mgr: WARNING: listening on %s: anyone who reaches it and has the token can run "
                  "programs on this host" % host, file=sys.stderr, flush=True)
    if a.token and a.token_file:
        ap.error("--token or --token-file, not both")
    if a.token_file:
        with open(a.token_file, encoding="utf-8") as f:
            a.token = f.readline().strip()
    made = not a.token
    if made:
        a.token = secrets.token_hex(16)
    if not TOKEN_RE.match(a.token) or len(a.token) < 16:
        ap.error("the token must be 16 to 128 of A-Z a-z 0-9 . _ ~ + / = -")
    for v, lo in ((a.max_upload_mb, 1), (a.max_builds, 1), (a.max_builds_mb, 1), (a.min_free_mb, 0),
                  (a.max_clients, 1), (a.max_input_kb, 8), (a.max_instances, 1)):
        if v < lo:
            ap.error("the --max-*/--min-* limits must be %d or more" % lo)
    a.allow_nets = []
    try:
        for v in a.allow:
            for x in v.split(","):
                if x.strip():
                    a.allow_nets.append(ipaddress.ip_network(x.strip(), strict=False))
    except ValueError as e:
        ap.error("--allow: %s" % e)
    if not a.allow:
        a.allow_nets = [ipaddress.ip_network("127.0.0.0/8"), ipaddress.ip_network("::1/128")]
        try:
            h = ipaddress.ip_address(host)
            if not h.is_unspecified:
                a.allow_nets.append(ipaddress.ip_network(h))
            elif host != "127.0.0.1":
                print("vslop_mgr: listening on all addresses, but only loopback may connect without --allow",
                      file=sys.stderr, flush=True)
        except ValueError:
            pass    # a host name: loopback only unless --allow says more
    m = Manager(a)
    ls = socket.socket(socket.AF_INET6 if ":" in host else socket.AF_INET)
    if not WINDOWS:
        ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    else:   # no other program may take the port over
        ls.setsockopt(socket.SOL_SOCKET, getattr(socket, "SO_EXCLUSIVEADDRUSE", -5), 1)
    try:
        ls.bind((host, port))
    except OSError as e:
        raise SystemExit("vslop_mgr: cannot listen on %s:%d: %s" % (host, port, e))
    ls.listen(8)
    m.audit("-", "(start)", "listening on %s:%d" % (host, ls.getsockname()[1]))
    print("vslop_mgr: listening on %s:%d%s, folder %s, clients from %s" % (host, ls.getsockname()[1],
          ", token " + a.token if made else "", m.dir, ",".join(str(n) for n in a.allow_nets)), flush=True)
    try:
        serve(m, ls)
    except KeyboardInterrupt:
        with m.lock:
            n = [i.name for i in m.inst.values() if i.running()]
        print("vslop_mgr: ended; still running: %s" % (", ".join(n) or "none"), flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
