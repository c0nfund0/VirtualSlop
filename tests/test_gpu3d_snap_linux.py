# SPDX-License-Identifier: GPL-3.0-or-later
"""Live snapshots with 3D state on a running Linux guest (tests/test_gpu3d_snap_linux.sh).

  test_gpu3d_snap_linux.py SERIAL_ADDR CONTROL_ADDR TOKEN WORKDIR MODULES

The guest loads virtio_gpu and runs tests/gpu3d_guest.c: a 3D render
target on the screen, redrawn every 100 ms with no state sent again.
Steps: picture A; the guest's clear colour switched (per frame, no
state): picture K, switched back; pause, snapshot s1, resume; the guest
changes its colour factor (state): picture B (not A); pause, load s1,
resume. Pass: the guest's frame counter runs on after the load, the
screen shows A again, and with the clear colour switched picture K: the
replayed state draws the saved picture (the saved contents alone would
stay A). Then a snapshot of the replayed state is taken and loaded. Exit 77: the
host has no 3D renderer (the guest saw no VIRGL).
"""
import os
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
            if "GPU3D-FAIL" in self.buf[self.mark:]:
                break
            self.pump()
        raise SystemExit("FAIL: waited for %r; last output:\n%s" % (rx, self.buf[-800:]))

    def send(self, text):
        for ch in text:
            self.s.sendall(ch.encode("latin-1"))
            time.sleep(0.003)

    def frames(self, since):
        return [int(x) for x in re.findall(r"frame (\d+)\r?\n", self.buf[since:])]


def main():
    ser = Serial(sys.argv[1])
    ctl = vslop_ctl.Ctl(sys.argv[2], sys.argv[3])
    work, mods = sys.argv[4], sys.argv[5]

    def c(line, want="OK"):
        kind, text, data = ctl.cmd(line)
        if kind != "DATA":
            log("ctl:", line, "->", kind, text)
        if want and kind != want:
            raise SystemExit("FAIL: %r answered %s %s" % (line, kind, text))
        return data if kind == "DATA" else text

    def screen(name):
        data = c("screen ppm", "DATA")
        fd = os.open("%s/%s.ppm" % (work, name), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        parts = data.split(b"\n", 3)
        w, h = map(int, parts[1].split())
        px = parts[3]
        log("screen %s: %dx%d, %d distinct bytes" % (name, w, h, len(set(px[:300000]))))
        return (w, h), px

    end = time.time() + 90
    while not re.search(r"(~ #|/ #) ", ser.buf) and time.time() < end:
        ser.send("\r")
        for _ in range(20):
            ser.pump()
    ser.expect(r"(~ #|/ #) ", 5)
    ser.send("for m in %s; do insmod /lib/modules/$m.ko || echo INSMOD-FA''IL; done; sleep 2; "
             "gpu3d_guest\r" % mods)
    m = ser.expect(r"GPU3D-READY (\d+)x(\d+) |GPU3D-FAIL[^\n]*\n|INSMOD-FAIL", 60)
    if "no 3D" in m.group(0):
        log("SKIP: the guest saw no 3D (this host has no OpenGL 3.3 renderer)")
        sys.exit(77)
    if not m.group(0).startswith("GPU3D-READY"):
        raise SystemExit("FAIL: the guest's 3D client: " + m.group(0))
    log("guest:", m.group(0).strip())
    ser.expect(r"frame 20\r?\n", 30)
    size, a = screen("a")
    if size != (int(m.group(1)), int(m.group(2))) or len(set(a)) < 8:
        raise SystemExit("FAIL: picture A is not the guest's 3D render target (%dx%d)" % size)
    def toggle(want):
        ser.send("b\r")
        ser.expect(r"GPU3D-BLUE %d" % want, 20)
        ser.expect(r"frame \d+\r?\n", 10)
        ser.expect(r"frame \d+\r?\n", 10)

    toggle(0)
    _, k = screen("k")
    if k == a:
        raise SystemExit("FAIL: picture K (another clear colour) is the same as A")
    toggle(1)
    _, a2 = screen("a2")
    if a2 != a:
        raise SystemExit("FAIL: back to the blue clear, the picture is not A again")
    c("snapshot check")
    c("pause")
    ser.pump(0.3)
    c("snapshot save s1")
    c("resume")
    mark = len(ser.buf)
    ser.send("c\r")
    ser.expect(r"GPU3D-CHANGED", 20)
    ser.expect(r"frame \d+\r?\n", 10)
    ser.expect(r"frame \d+\r?\n", 10)
    _, b = screen("b")
    if b == a:
        raise SystemExit("FAIL: picture B (another colour factor) is the same as A")
    ran_to = max(ser.frames(mark))
    c("pause")
    t = time.time()
    c("snapshot load s1")
    log("load took %.2fs" % (time.time() - t))
    c("resume")
    mark = len(ser.buf)
    ser.expect(r"frame \d+\r?\n", 20)
    ser.expect(r"frame \d+\r?\n", 20)
    after = ser.frames(mark)
    _, c1 = screen("c")
    if c1 != a:
        diff = sum(1 for i in range(0, min(len(a), len(c1)), 3) if a[i:i + 3] != c1[i:i + 3])
        raise SystemExit("FAIL: after the load the screen is not picture A (%d pixels differ; %s/a.ppm, c.ppm)" % (diff, work))
    if "GPU3D-FAIL" in ser.buf or "INSMOD-FAIL" in ser.buf:
        raise SystemExit("FAIL: the guest's 3D client failed:\n" + ser.buf[-600:])
    toggle(0)
    _, k2 = screen("k2")
    if k2 != k:
        raise SystemExit("FAIL: after the load, the same clear and draw do not draw picture K (the state was not replayed)")
    toggle(1)
    log("loaded: frames went back from %d to %s and run on; the screen is picture A again" % (ran_to, after[:3]))
    # once more from the loaded state: a second snapshot of the replayed state
    c("pause")
    c("snapshot save s2")
    c("snapshot load s2")
    c("resume")
    ser.expect(r"frame \d+\r?\n", 20)
    ser.expect(r"frame \d+\r?\n", 20)
    _, d = screen("d")
    if d != a:
        raise SystemExit("FAIL: after saving and loading the replayed state the screen is not picture A")
    ser.send("q\r")
    ser.expect(r"GPU3D-DONE", 20)
    ser.send("poweroff -f\r")
    time.sleep(1)
    print("PASS: 3D snapshots under Linux: virtio_gpu + a 3D client (%dx%d render target on screen): snapshot, "
          "another picture, load - the guest draws on (frames %d -> %d...) the screen is the saved picture, and the replayed state draws "
          "the same pictures; "
          "a snapshot of the replayed state loads too" % (size[0], size[1], ran_to, after[0]))


main()
