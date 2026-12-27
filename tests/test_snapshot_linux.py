# SPDX-License-Identifier: GPL-3.0-or-later
"""Snapshot save + load on a running Linux guest (tests/test_snapshot_linux.sh).

  test_snapshot_linux.py SERIAL_ADDR CONTROL_ADDR TOKEN

The guest (BusyBox shell on COM1 over -serial tcp:) runs a counter loop that
prints "tick N" five times a second. The test pauses it, saves a snapshot,
lets it run on and leaves a file behind, pauses again, loads the snapshot
and resumes. Pass: the ticks start again just after the saved one (the
counter went back), keep coming (timer, sleep and the serial port work),
the file made after the snapshot is gone (RAM went back), the shell still
answers typed commands, and both CPUs still take timer interrupts.
Also: load is refused while running, for a missing file, and for a name
that is a path; save never replaces a file, and with SNAP_LOCKED=NAME
(a file in the snapshot folder vslop cannot open) save says it "already
exists" rather than failing to write it. Exit 0 = pass.

SNAP_PREP (environment): a shell command typed once the shell is up,
before the counter starts (load drivers, bring cards up). SNAP_AFTER: a
command typed after the second load; its output must match the regular
expression SNAP_AFTER_RX (a device that still works after the load).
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
            if "\x1b[6n" in t:   # busybox asks where the cursor is: answer, or it waits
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
        tail = self.buf[-600:]
        raise SystemExit("FAIL: waited %ds for %r; last output:\n%s" % (timeout, rx, tail))

    def send(self, text):
        for ch in text:   # paced: the guest's 16-byte FIFO
            self.s.sendall(ch.encode("latin-1"))
            time.sleep(0.003)

    def ticks(self, since=0):
        return [int(x) for x in re.findall(r"tick (\d+)\r?\n", self.buf[since:])]


def irqs(ser):
    """Per-CPU local timer counts (LOC), the Hyper-V synthetic timers'
    (HVS: -hyperv, where Linux's clock events are stimer0's), or the PIC
    timer's (-noapic)."""
    start = ser.mark
    # irqs-$((5+6)): the typed command's echo, which a "tick" line may
    # split, never matches; only the shell's output does
    ser.send("grep -E '^ *(LOC|HVS|0):' /proc/interrupts; echo irqs-$((5+6))\r")
    m = ser.expect(r"irqs-11\r?\n", 10)
    text = ser.buf[start:m.start()]
    for name in ("LOC:", "HVS:", "0:"):
        for line in text.splitlines():
            if line.strip().startswith(name):
                nums = []
                for w in line.split()[1:]:
                    if not w.isdigit():
                        break
                    nums.append(int(w))
                if nums and any(nums):   # -noapic: LOC is there but all 0
                    return name, nums
    raise SystemExit("FAIL: no timer line in /proc/interrupts:\n" + text)


SER = None


def main():
    global SER
    ser = SER = Serial(sys.argv[1])
    ctl = vslop_ctl.Ctl(sys.argv[2], sys.argv[3])

    def c(line, want="OK"):
        kind, text, _ = ctl.cmd(line)
        log("ctl:", line, "->", kind, text)
        if want and kind != want:
            raise SystemExit("FAIL: %r answered %s %s" % (line, kind, text))
        return text

    end = time.time() + 90   # the guest may be up already (a manager instance): poke it
    while not re.search(r"(~ #|/ #) ", ser.buf) and time.time() < end:
        ser.send("\r")
        for _ in range(20):
            ser.pump()
    ser.expect(r"(~ #|/ #) ", 5)
    ser.send("\r")
    ser.expect(r"(~ #|/ #) ", 10)
    log("shell up")
    if os.environ.get("SNAP_PREP"):
        ser.send(os.environ["SNAP_PREP"] + "; echo prep-$((20+3))\r")
        ser.expect(r"prep-23\r?\n", 120)
        log("prepared")
    c("snapshot load s1", "ERR")                      # not paused
    ser.send("i=0; while true; do i=$((i+1)); echo \"tick $i\"; sleep 0.2; done &\r")
    ser.expect(r"tick 15\r?\n", 30)
    c("pause")
    ser.pump(0.5)
    before = ser.ticks()
    saved = max(before)
    c("snapshot load nosuch", "ERR")
    c("snapshot save ../x", "ERR")
    c("snapshot save s1")
    c("snapshot save s1", "ERR")                      # never replaced
    locked = os.environ.get("SNAP_LOCKED")
    if locked:   # present but not openable: still "already exists"
        text = c("snapshot save " + locked, "ERR")
        if "already exists" not in text:
            raise SystemExit("FAIL: a file vslop cannot open was not seen: %r" % text)
    log("saved at tick", saved)
    mark = len(ser.buf)
    c("resume")
    ser.send("echo after > /tmp/after; echo made-$((40+2))\r")
    ser.expect(r"made-42", 20)
    ser.expect(r"tick %d\r?\n" % (saved + 20), 30)
    loc1 = irqs(ser)
    c("pause")
    ser.pump(0.5)
    ran_to = max(ser.ticks(mark))
    log("ran on to tick", ran_to)
    mark = len(ser.buf)
    t = time.time()
    c("snapshot load s1")
    log("load took %.2fs" % (time.time() - t))
    c("resume")
    ser.expect(r"tick %d\r?\n" % (saved + 12), 30)
    after = ser.ticks(mark)
    log("ticks after load:", after[:6], "...", after[-3:])
    if not after or after[0] > saved + 3 or after[0] >= ran_to:
        raise SystemExit("FAIL: the counter did not go back to the snapshot (saved %d, ran to %d, then %s)"
                         % (saved, ran_to, after[:5]))
    if after != list(range(after[0], after[0] + len(after))):
        raise SystemExit("FAIL: ticks after load are not consecutive: %s" % after)
    ser.send("cat /tmp/after; echo back-$((2+3))\r")
    m = ser.expect(r"back-5", 20)
    if "after\r\n" in ser.buf[mark:m.start()].replace("/tmp/after", ""):
        raise SystemExit("FAIL: /tmp/after (made after the snapshot) is still there")
    a = irqs(ser)
    time.sleep(2)
    b = irqs(ser)
    if a[0] != b[0] or not all(y > x for x, y in zip(a[1], b[1])) or (a[0] == "0:" and sum(b[1]) <= sum(a[1])):
        raise SystemExit("FAIL: a CPU's timer stopped after load: %s -> %s" % (a, b))
    log("timer %s before the run-on %s, after load %s -> %s" % (a[0], loc1[1], a[1], b[1]))
    # a second load of the same file, from a different point
    c("pause")
    c("snapshot load s1")
    c("resume")
    mark2 = len(ser.buf)
    ser.expect(r"tick %d\r?\n" % (saved + 5), 30)
    if min(ser.ticks(mark2)) > saved + 3:
        raise SystemExit("FAIL: the second load did not go back")
    ser.send("echo second-$((3+4))\r")
    ser.expect(r"second-7", 20)
    if os.environ.get("SNAP_AFTER"):
        start = ser.mark
        ser.send(os.environ["SNAP_AFTER"] + "; echo after-$((30+4))\r")
        m = ser.expect(r"after-34\r?\n", 60)
        out = ser.buf[start:m.start()]
        if not re.search(os.environ.get("SNAP_AFTER_RX", ""), out, re.S):
            raise SystemExit("FAIL: after the load, %r printed:\n%s" % (os.environ["SNAP_AFTER"], out[-800:]))
        log("after the load:", os.environ.get("SNAP_AFTER_RX"))
    ser.send("kill %1; poweroff -f\r")
    print("PASS: snapshot save at tick %d, ran on to %d, load went back to %d and ran on; "
          "a file made after the save is gone; shell, timer (every CPU) and serial work; loaded twice"
          % (saved, ran_to, after[0]))


if __name__ == "__main__":   # tests/test_hyperv_snap_linux.py imports Serial
    try:
        main()
    finally:
        if SER and len(sys.argv) > 4:
            with open(sys.argv[4], "w") as f:
                f.write(SER.buf)
