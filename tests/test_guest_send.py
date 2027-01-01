# SPDX-License-Identifier: GPL-3.0-or-later
"""tests/test_guest_send.sh's driver: a fake vslop host on a pty, the real
Linux guest agent on its other end, and the file managers' entries run with
their own way of passing file names. Arguments: the work folder (holds the
built vslop-agent), the folder with the entries."""
import atexit
import configparser
import os
import shlex
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import tty
import urllib.parse

try:
    import gi
    gi.require_version("Gio", "2.0")
    from gi.repository import Gio, GLib
except (ImportError, ValueError):
    Gio = None

B, ENTRIES = sys.argv[1], sys.argv[2]
HOME, STUB, FILES = (os.path.join(B, d) for d in ("home", "stub", "files"))
RUN = tempfile.mkdtemp(prefix="vslop-send-", dir="/tmp" if len(tempfile.gettempdir()) > 60 else None)     # short: a socket's path has 107 bytes at most; mode 0700
LOG = os.path.join(B, "notify.log")
SYS_AGENT = "/usr/local/libexec/vslop-agent/vslop-agent"
AGENT = os.path.join(HOME, ".local/bin/vslop-agent")
MAGIC, HELLO, START, DATA, END, DONE = 0x5356, 1, 3, 4, 5, 6
checks = 0
agents = []
# what the launched entries print goes to a file, the verdict to our output
real_out = os.fdopen(os.dup(1), "w")
os.dup2(os.open(os.path.join(B, "entries.log"), os.O_WRONLY | os.O_CREAT, 0o644), 1)


def check(ok, what):
    global checks
    checks += 1
    if not ok:
        print("FAIL: sending from a Linux guest: " + what, file=real_out, flush=True)
        sys.exit(1)


@atexit.register
def stop_agents():
    for a in agents:
        if a.poll() is None:
            a.kill()
    shutil.rmtree(RUN, ignore_errors=True)


class Host(threading.Thread):
    """vslop's side: caps says whether files are taken; a file whose name
    holds "refuse" is refused as too big; hang: FILE_DONE never comes."""

    def __init__(self):
        super().__init__(daemon=True)
        self.m, self.s = os.openpty()
        tty.setraw(self.s)
        self.path = os.ttyname(self.s)
        self.caps, self.hang, self.got, self.cur = 15, False, [], None
        self.ended = False
        self.start()

    def put(self, typ, body):
        os.write(self.m, struct.pack("<HHI", MAGIC, typ, len(body)) + body)

    def hello(self):
        self.put(HELLO, struct.pack("<HHI", 3, 0, self.caps) + b"fake")

    def run(self):
        buf = b""
        while True:
            try:
                buf += os.read(self.m, 65536)
            except OSError:
                return
            while len(buf) >= 8:
                magic, typ, n = struct.unpack("<HHI", buf[:8])
                assert magic == MAGIC
                if len(buf) < 8 + n:
                    break
                self.msg(typ, buf[8:8 + n])
                buf = buf[8 + n:]

    def msg(self, typ, b):
        if typ == HELLO:
            self.hello()
        elif typ == START:
            fid, _, size = struct.unpack("<IIQ", b[:16])
            self.cur = [b[16:].decode(), b"", size]
            if "refuse" in self.cur[0]:
                self.cur = None
                self.put(DONE, struct.pack("<II", fid, 3))
        elif typ == DATA and self.cur:
            self.cur[1] += b[4:]
        elif typ == END and self.cur:
            self.ended = True
            if not self.hang:
                assert len(self.cur[1]) == self.cur[2]
                self.got.append((self.cur[0], self.cur[1]))
                self.put(DONE, struct.pack("<II", struct.unpack("<I", b[:4])[0], 0))


for d in (STUB, FILES, os.path.dirname(AGENT)):
    os.makedirs(d)
os.link(os.path.join(B, "vslop-agent"), AGENT)
ENV = {k: v for k, v in os.environ.items() if k in ("ASAN_OPTIONS", "LANG", "LC_ALL")}
ENV.update(PATH=STUB + ":/usr/bin:/bin", HOME=HOME, XDG_RUNTIME_DIR=RUN)
os.environ.clear()
os.environ.update(ENV)          # GLib's launcher hands on this process's environment


def stub(name):
    p = os.path.join(STUB, name)
    with open(p, "w") as f:
        f.write("#!/bin/sh\n{ printf '%%s\\0' %s \"$@\"; printf '\\001'; } > '%s.tmp' && mv '%s.tmp' '%s'\n" % (name, LOG, LOG, LOG))
    os.chmod(p, 0o755)


def agent(port):
    p = subprocess.Popen([AGENT, "--clip", "none", "--port", port, "--no-open", "--no-power", "--no-time"],
                         stdout=open(os.path.join(B, "agent.log"), "ab"), stderr=subprocess.STDOUT)
    agents.append(p)
    return p


def status(want):
    for _ in range(100):
        r = subprocess.run([AGENT, "status"], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        if r.returncode == want:
            return True
        time.sleep(0.05)
    return False


def send(*a, cwd=None):
    r = subprocess.run([AGENT, "send"] + list(a), stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=cwd, timeout=60)
    return r.returncode, r.stdout.decode(errors="replace"), r.stderr.decode(errors="replace")


def notified():
    """The notification's arguments, once it is there."""
    for _ in range(400):
        if os.path.exists(LOG):
            with open(LOG, "rb") as f:
                d = f.read()
            os.remove(LOG)
            return d[:-2].decode().split("\0")
        time.sleep(0.05)
    check(False, "no notification")


def make(name, content):
    p = os.path.join(FILES, name)
    with open(p, "wb") as f:
        f.write(content)
    return p


# ------------------------------------------------ the file managers' ways
def uri(p):
    return Gio.File.new_for_path(p).get_uri() if Gio else "file://" + urllib.parse.quote(p)


def entry(name):
    c = configparser.ConfigParser(interpolation=None, delimiters=("=",))
    c.optionxform = str
    with open(os.path.join(ENTRIES, name), encoding="utf-8") as f:
        c.read_file(f)
    return c


def spawn(argv):
    check(argv[0] == SYS_AGENT, "the entry runs " + argv[0])
    subprocess.Popen([AGENT] + argv[1:], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd="/").wait()


def by_script(paths, env):
    """Nautilus and Caja: the selection in the environment and, relative to
    the folder, as arguments of g_app_info_create_from_commandline()."""
    script = os.path.join(B, "Send to VirtualSlop host")
    with open(os.path.join(ENTRIES, "vslop-send-script.sh"), "rb") as f, open(script, "wb") as o:
        o.write(f.read())
    os.chmod(script, 0o755)
    os.environ[env] = "".join(uri(p) + "\n" for p in paths)
    rel = [os.path.basename(p) for p in paths]
    old = os.getcwd()
    os.chdir(FILES)
    if Gio:
        cmd = " ".join(GLib.shell_quote(x) for x in [script] + rel)
        Gio.AppInfo.create_from_commandline(cmd, None, Gio.AppInfoCreateFlags.NONE).launch([], None)
    else:
        subprocess.run([script] + rel, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.chdir(old)
    del os.environ[env]


def by_nemo(paths):
    """nemo-action.c: %U becomes the quoted URIs, then
    g_spawn_command_line_async(), which splits with g_shell_parse_argv()."""
    c = entry("vslop-send.nemo_action")["Nemo Action"]
    check(c["Selection"] == "notnone" and c["Extensions"] == "nodirs;" and c["Quote"] == "double", "the Nemo action's keys")
    cmd = c["Exec"].replace("%U", " ".join('"' + uri(p) + '"' for p in paths))
    spawn(GLib.shell_parse_argv(cmd)[1] if Gio else shlex.split(cmd))


def by_dolphin(paths):
    """KIO's DesktopExecParser: each path quoted for a POSIX shell, split
    again, run without one."""
    c = entry("vslop-send-dolphin.desktop")
    main = c["Desktop Entry"]
    check(main["Type"] == "Service" and main["MimeType"] == "application/octet-stream;", "the service menu's keys")
    act = c["Desktop Action " + main["Actions"].rstrip(";")]
    check(act["Name"] == "Send to VirtualSlop host", "the service menu's name")
    spawn(shlex.split(act["Exec"].replace("%F", " ".join(shlex.quote(p) for p in paths))))


def by_thunar(paths):
    """thunar-sendto-model.c: g_desktop_app_info_new_from_keyfile() and
    g_app_info_launch()."""
    with open(os.path.join(ENTRIES, "vslop-send-thunar.desktop"), encoding="utf-8") as f:
        text = f.read()
    check(text.count(SYS_AGENT) == 1, "the Thunar entry's program")
    if not Gio:
        ex = entry("vslop-send-thunar.desktop")["Desktop Entry"]["Exec"]
        return spawn(shlex.split(ex.replace("%F", " ".join(map(shlex.quote, paths)))))
    k = GLib.KeyFile()
    text = text.replace(SYS_AGENT, AGENT)
    k.load_from_data(text, len(text.encode()), GLib.KeyFileFlags.NONE)
    a = Gio.DesktopAppInfo.new_from_keyfile(k)
    check(a is not None and a.get_name() == "VirtualSlop host", "GLib takes the Thunar entry")
    a.launch([Gio.File.new_for_path(p) for p in paths], None)


WAYS = [("Nautilus", lambda p: by_script(p, "NAUTILUS_SCRIPT_SELECTED_URIS")),
        ("Caja", lambda p: by_script(p, "CAJA_SCRIPT_SELECTED_URIS")),
        ("Nemo", by_nemo), ("Dolphin", by_dolphin), ("Thunar", by_thunar)]

NAMES = ["plain.txt", "with space  two.txt", "it's \"quoted\".txt", "$(touch PWNED) `touch PWNED`;touch PWNED&.txt",
         "line\nend.txt", "-n", "--uri", "--help", "100%f %U %F %%.txt", "back\\slash.txt", "*", "~", "#hash",
         "<b>R&D<b>.txt", "gr\u00fc\u00dfe \u65e5\u672c\u8a9e.txt", "$HOME", "tab\there", "'"]

stub("notify-send")
host = Host()
first = agent(host.path)
check(status(0), "the agent did not connect")
paths = [make(n, b"content of %d" % i) for i, n in enumerate(NAMES)]
for who, way in WAYS:
    host.got = []
    way(paths)
    n = notified()
    check(n[:3] == ["notify-send", "-a", "VirtualSlop"] and n[5:] == ["Sent to the VirtualSlop host: %d files" % len(NAMES), ""],
          "%s: notification %r" % (who, n))
    check(sorted(g[1] for g in host.got) == sorted(b"content of %d" % i for i in range(len(NAMES))), "%s: files %r" % (who, host.got))
    way(paths[:1])
    n = notified()
    check(n[5:] == ["Sent to the VirtualSlop host: plain.txt", ""] and host.got[-1] == ("plain.txt", b"content of 0"), "%s: one file: %r" % (who, n))
for d, _, fs in os.walk(B):
    check("PWNED" not in fs, "a file name was run by a shell in " + d)

# relative names in the folder; more files than one group
host.got = []
many = [make("m%03d" % i, os.urandom(3) * 30000 + b"%d" % i) for i in range(40)]
rc, out, err = send("--wait", "--", *[os.path.basename(p) for p in many], cwd=FILES)
check(rc == 0 and out.count("sent ") == 40 and not err, "40 files: %r" % ((rc, out, err),))
check([g[1] for g in host.got] == [open(p, "rb").read() for p in many], "40 files: contents")

# not sent, and why
make("refuse me", b"x")
os.makedirs(os.path.join(FILES, "folder"))
rc, out, err = send("--notify", paths[0], os.path.join(FILES, "refuse me"), os.path.join(FILES, "folder"), os.path.join(FILES, "gone"))
n = notified()
check(rc == 1 and out == "sent %s\n" % paths[0] and "refuse me: too big" in err and "folder: a folder" in err and "gone: No such file" in err,
      "a mix: %r" % ((rc, out, err),))
check(n[4:] == ["dialog-warning", "Sent to the VirtualSlop host: 1 of 4 files", "Not sent: refuse me and 2 more: too big"], "a mix: %r" % n)
rc, out, err = send("--notify", "--uri", "sftp://h/x", "file://h/x", "file:///%zz", "file:///a%00b", "file:///%")
check(rc == 1 and err.count("not a file on this computer") == 5 and not out, "bad URIs: %r" % err)
notified()
check(send("--notify")[0] == 1 and notified()[5:] == ["Nothing sent to the VirtualSlop host", "No file was chosen."], "no file")
check(send()[0] == 1, "send with no file")

# without --wait: queued, as before
host.got = []
rc, out, err = send(paths[0])
check(rc == 0 and out == "queued\n", "plain send: %r" % out)
for _ in range(100):
    if host.got:
        break
    time.sleep(0.05)
check(host.got == [("plain.txt", b"content of 0")], "plain send arrives")
check(send(os.path.join(FILES, "gone"))[0] == 1, "plain send of a missing file")

# KDE without notify-send (this machine's own must not be found)
os.remove(os.path.join(STUB, "notify-send"))
stub("kdialog")
tools = os.path.join(B, "tools")
os.makedirs(tools)
for t in ("sh", "mv"):
    os.symlink("/bin/" + t, os.path.join(tools, t))
os.environ["PATH"] = STUB + ":" + tools
check(send("--notify", paths[0])[0] == 0, "kdialog: send")
n = notified()
check(n == ["kdialog", "--title", "VirtualSlop", "--passivepopup", "Sent to the VirtualSlop host: plain.txt", "10"], "kdialog: %r" % n)
os.environ["PATH"] = ENV["PATH"]
stub("notify-send")

# file transfer off for the VM (the default)
host.caps, host.got = 7, []
host.hello()
time.sleep(0.3)
rc, out, err = send("--notify", paths[0])
n = notified()
check(rc == 1 and not out and n[5] == "Not sent to the VirtualSlop host: plain.txt" and n[6].startswith("file transfer to the host is off for this VM") and
      "Drag and drop" in n[6], "file transfer off: %r %r" % (rc, n))
check(send(paths[0])[0] == 1 and not host.got, "file transfer off: plain send")

# the connection ends while a file is under way
host.caps, host.hang, host.ended = 15, True, False
host.hello()
time.sleep(0.3)
p = subprocess.Popen([AGENT, "send", "--wait", paths[0], paths[1]], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
for _ in range(100):
    if host.ended:
        break
    time.sleep(0.05)
time.sleep(0.2)
check(host.ended and p.poll() is None, "--wait did not wait for the host's answer")
first.terminate()               # the agent's own way out closes the port first
out, err = p.communicate(timeout=30)
check(p.returncode == 1 and err.decode().count("the connection to the host ended") == 2, "the connection ended: %r" % err)
check(first.wait(10) == 0, "the agent's exit status")
check(send("--notify", paths[0])[0] == 1 and notified()[6].startswith("the guest agent is not running for this user"), "no agent")

# the agent runs, but there is no port: nothing stays queued behind the user's back
second = agent(os.path.join(B, "no-port"))
check(status(3), "the agent should run unconnected")
check(send("--notify", paths[0])[0] == 1, "not connected: exit status")
n = notified()
check(n[6].startswith("no connection to vslop on the host ("), "not connected: %r" % n)
second.terminate()
check(second.wait(10) == 0, "the second agent's exit status")

# an agent from before "wait" answers only that it queued them
ls = socket.socket(socket.AF_UNIX)
ls.bind(os.path.join(RUN, "vslop-agent.sock"))
ls.listen(1)
took = []


def old_agent():
    c = ls.accept()[0]
    d = b""
    while True:
        k = c.recv(65536)
        if not k:
            break
        d += k
    took.extend(x for x in d.split(b"\0") if x.startswith(b"/"))
    c.sendall(b"queued\n")
    c.close()


t = threading.Thread(target=old_agent, daemon=True)
t.start()
rc, out, err = send("--notify", paths[0])
t.join(10)
check(rc == 0 and took == [paths[0].encode()] and notified()[5] == "Queued for the VirtualSlop host: plain.txt", "an older agent: %r" % ((rc, out, err),))

with open(os.path.join(B, "agent.log"), errors="replace") as f:
    t = f.read()
check("Sanitizer" not in t and "runtime error" not in t, "sanitizer report in agent.log")
print("PASS: sending from a Linux guest: %d checks; %s" % (checks, "GLib's launcher" if Gio else "no python3-gi: GLib's launcher not used"), file=real_out, flush=True)
