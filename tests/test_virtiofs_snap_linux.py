# SPDX-License-Identifier: GPL-3.0-or-later
"""Live snapshots with a shared folder in use (tests/test_virtiofs_snap_linux.sh).

  test_virtiofs_snap_linux.py SERIAL_ADDR CONTROL_ADDR TOKEN

The guest mounts share "work", opens held.txt on descriptor 3 and reads
its first line, opens log.txt for appending on descriptor 4; pause,
snapshot save s1, resume; the guest closes both, appends a line through a
new descriptor, unmounts nothing; pause, snapshot load s1, resume. Pass:
with its page cache dropped, the restored guest reads line 300001 through
descriptor 3 (vslop reopened the handle by its path) and appends through
descriptor 4.
"""
import re
import socket
import sys
import time

sys.path.insert(0, __file__.rsplit("/", 2)[0] + "/tools")
import vslop_ctl  # noqa: E402

T0 = time.time()


def log(*a):
    print("[%6.1f]" % (time.time() - T0), *a, flush=True)


class Serial:
    def __init__(self, addr):
        host, _, port = addr.rpartition(":")
        for _ in range(100):
            try:
                self.s = socket.create_connection((host, int(port)), timeout=1)
                break
            except OSError:
                time.sleep(0.2)
        else:
            raise SystemExit("FAIL: no serial connection")
        self.buf = ""

    def pump(self, t=0.1):
        self.s.settimeout(t)
        try:
            d = self.s.recv(65536)
            if d:
                self.buf += d.decode("latin-1")
        except socket.timeout:
            pass

    def expect(self, rx, timeout, start=None):
        end = time.time() + timeout
        start = len(self.buf) if start is None else start
        while time.time() < end:
            m = re.search(rx, self.buf[start:])
            if m:
                return m
            self.pump()
        raise SystemExit("FAIL: %r not seen; last output:\n%s" % (rx, self.buf[-800:]))

    def send(self, text):
        self.s.sendall(text.encode())

    def run(self, cmd, tag, timeout=30):
        """Run cmd; return its output up to the end marker."""
        mark = len(self.buf)
        self.send("%s; echo end-%s-$((1+1))\r" % (cmd, tag))
        self.expect(r"end-%s-2" % tag, timeout)
        return self.buf[mark:]


def main():
    ser = Serial(sys.argv[1])
    ctl = vslop_ctl.Ctl(sys.argv[2], sys.argv[3])

    def c(line, want="OK"):
        kind, text, _ = ctl.cmd(line)
        log("ctl:", line, "->", kind, text)
        if want and kind != want:
            raise SystemExit("FAIL: %r answered %s %s" % (line, kind, text))
        return text

    end = time.time() + 90
    while not re.search(r"(~ #|/ #) ", ser.buf) and time.time() < end:
        ser.send("\r")
        for _ in range(20):
            ser.pump()
    ser.expect(r"(~ #|/ #) ", 5, start=0)
    out = ser.run("insmod /lib/fuse.ko; insmod /lib/virtiofs.ko; mkdir -p /mnt/s; "
                  "mount -t virtiofs work /mnt/s && echo mounted-$((2+3))", "m", 60)
    if "mounted-5" not in out:
        raise SystemExit("FAIL: the share did not mount:\n" + out[-600:])
    out = ser.run("exec 3< /mnt/s/held.txt; read -r L <&3; echo first=$L; "
                  "exec 4>> /mnt/s/log.txt; echo appended-before-load >&4", "o")
    if "first=line000001" not in out:
        raise SystemExit("FAIL: the first line:\n" + out[-400:])
    c("pause")
    text = c("snapshot save s1")
    if "running state" not in text:
        raise SystemExit("FAIL: s1 was not a live snapshot: %s" % text)
    c("resume")
    out = ser.run("exec 3<&- 4>&-; echo appended-in-between >> /mnt/s/log.txt; echo closed-$((2+3))", "c")
    if "closed-5" not in out:
        raise SystemExit("FAIL: closing:\n" + out[-400:])
    c("pause")
    t = time.time()
    c("snapshot load s1")
    log("load took %.2fs" % (time.time() - t))
    c("resume")
    # the restored guest: descriptors 3 and 4 open again (its RAM), and
    # vslop's handles reopened; the page cache dropped, so reads reach vslop
    out = ser.run("echo 3 > /proc/sys/vm/drop_caches; "
                  "echo far=$(dd bs=11 skip=299999 count=1 <&3 2>/dev/null); "
                  "echo appended-after-load >&4; echo ok-$((2+3))", "r", 60)
    if "far=line300001" not in out:   # after line 1, 299999 lines on
        raise SystemExit("FAIL: reading through the restored descriptor:\n" + out[-600:])
    if "ok-5" not in out:
        raise SystemExit("FAIL: appending through the restored descriptor:\n" + out[-600:])
    ser.run("exec 3<&- 4>&-; sync; umount /mnt/s", "u")
    ser.send("poweroff -f\r")
    time.sleep(1)
    print("PASS: virtio-fs snapshot: s1 saved with held.txt and log.txt open; after closing both and loading s1 the guest"
          " read line 300001 through its old descriptor (page cache dropped) and appended through the other")


main()
