# SPDX-License-Identifier: GPL-3.0-or-later
"""Live snapshots on a running Linux guest (tests/test_live_snap_linux.sh).

  test_live_snap_linux.py SERIAL_ADDR CONTROL_ADDR TOKEN

The VM runs from its folder (-config) with disk.img on virtio-blk. The
guest writes A-marker at the start of the disk and runs a counter loop;
the test pauses, saves snapshot s1 (disk and state), resumes; the guest
writes B-marker and a file in RAM; pause, load s1, resume. Pass: the
counter went back, the file is gone, and the disk - read past the page
cache - holds A-marker again. Then refusals (not paused, a missing name)
change nothing; the guest writes C-marker; s2 is saved; poweroff.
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
        self.mark = 0

    def pump(self, t=0.1):
        self.s.settimeout(t)
        try:
            d = self.s.recv(65536)
            if not d:
                raise SystemExit("FAIL: serial closed")
            t = d.decode("latin-1")
            if "\x1b[6n" in t:
                self.s.sendall(b"\x1b[24;1R")
                t = t.replace("\x1b[6n", "")
            self.buf += t
        except socket.timeout:
            pass

    def expect(self, rx, timeout):
        end = time.time() + timeout
        r = re.compile(rx)
        while time.time() < end:
            m = r.search(self.buf, self.mark)
            if m:
                self.mark = m.end()
                return m
            self.pump()
        raise SystemExit("FAIL: waited %ds for %r; last output:\n%s" % (timeout, rx, self.buf[-600:]))

    def send(self, text):
        for ch in text:
            self.s.sendall(ch.encode("latin-1"))
            time.sleep(0.003)

    def run(self, cmd, tag, timeout=30):
        """cmd's output up to the marker"""
        start = self.mark
        self.send("%s; echo %s-$((40+2))\r" % (cmd, tag))
        m = self.expect(r"(?<!echo )%s-42\r?\n" % tag, timeout)
        return self.buf[start:m.start()]

    def ticks(self, since=0):
        return [int(x) for x in re.findall(r"tick (\d+)\r?\n", self.buf[since:])]


PUT = "printf %s-marker > /tmp/m; dd if=/tmp/m of=/dev/vda bs=512 conv=sync,fsync 2>/dev/null"
READ = "echo 3 > /proc/sys/vm/drop_caches; echo seen=$(dd if=/dev/vda bs=8 count=1 2>/dev/null)"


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
    ser.expect(r"(~ #|/ #) ", 5)
    ser.run("insmod /lib/virtio_blk.ko; sleep 2; " + PUT % "A", "prep", 60)
    if "seen=A-marker" not in ser.run(READ, "r0"):
        raise SystemExit("FAIL: the guest could not write the disk")
    c("snapshot save s1", "ERR")                       # not paused
    ser.send("i=0; while true; do i=$((i+1)); echo \"tick $i\"; sleep 0.2; done &\r")
    ser.expect(r"tick 10\r?\n", 30)
    c("pause")
    ser.pump(0.5)
    saved = max(ser.ticks())
    text = c("snapshot save s1")
    if "disks and running state" not in text:
        raise SystemExit("FAIL: s1 was not a live snapshot: %s" % text)
    c("snapshot save s1", "ERR")                       # a name taken
    c("resume")
    mark = len(ser.buf)
    out = ser.run(PUT % "B" + "; echo after > /tmp/after; " + READ, "r1")
    if "seen=B-marker" not in out:
        raise SystemExit("FAIL: B not written")
    ser.expect(r"tick %d\r?\n" % (saved + 15), 30)
    c("pause")
    ser.pump(0.5)
    ran_to = max(ser.ticks(mark))
    c("snapshot load nosuch", "ERR")
    t = time.time()
    text = c("snapshot load s1")
    log("load took %.2fs" % (time.time() - t))
    c("resume")
    mark = len(ser.buf)
    ser.expect(r"tick %d\r?\n" % (saved + 8), 30)
    after = ser.ticks(mark)
    if not after or after[0] > saved + 3 or after[0] >= ran_to:
        raise SystemExit("FAIL: the counter did not go back (saved %d, ran to %d, then %s)" % (saved, ran_to, after[:5]))
    out = ser.run("cat /tmp/after; " + READ, "r2")
    if "after\r\n" in out.replace("/tmp/after", ""):
        raise SystemExit("FAIL: /tmp/after (made after the snapshot) is still there")
    if "seen=A-marker" not in out:
        raise SystemExit("FAIL: after the load the disk does not hold A again:\n" + out[-400:])
    log("loaded: counter back from %d to %d, /tmp/after gone, the disk holds A" % (ran_to, after[0]))
    out = ser.run(PUT % "C" + "; " + READ, "r3")
    if "seen=C-marker" not in out:
        raise SystemExit("FAIL: C not written after the load")
    c("pause")
    c("snapshot save s2")
    c("resume")
    # take/restore (vmlib's and the manager's way): no pause needed, runs on
    out = ser.run(PUT % "D" + "; " + READ, "r4")
    if "seen=D-marker" not in out:
        raise SystemExit("FAIL: D not written")
    text = c("snapshot restore s2 kept%20D")
    if 'kept as "kept D"' not in text:
        raise SystemExit("FAIL: restore with keep: %s" % text)
    out = ser.run(READ, "r5")
    if "seen=C-marker" not in out:
        raise SystemExit("FAIL: after restore s2 (running) the disk does not hold C:\n" + out[-400:])
    log("restore s2 while running: the disk holds C, D kept as a snapshot")
    ser.run("sync", "r6")
    ser.send("kill %1; poweroff -f\r")
    time.sleep(1)
    print("PASS: live snapshot s1 at tick %d, ran on to %d writing B, load went back to %d with the disk at A; C written, s2 saved;"
          " D written, restore s2 (running, D kept) back to C"
          % (saved, ran_to, after[0]))


main()
