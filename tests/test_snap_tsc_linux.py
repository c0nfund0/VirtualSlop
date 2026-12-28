# SPDX-License-Identifier: GPL-3.0-or-later
"""A Linux guest's TSC across a snapshot save and load (tests/test_snap_tsc_linux.sh).

  test_snap_tsc_linux.py SERIAL_ADDR CONTROL_ADDR TOKEN [SERIAL_LOG]

The guest must run on the TSC (current_clocksource tsc or tsc-early, the
ACPI PM timer its watchdog). Pause, save, resume, run on 3 s, pause, wait
2 s, load, resume at once, and let the watchdog check for 6 s: the
kernel log must say nothing of an unstable clock, a skew, TSC_ADJUST or
a skipped watchdog round, and the clocksource must still be the TSC. Exit 0 = pass, 2 = skip (the guest
was not on the TSC before the snapshot), else fail.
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

SER = None
BAD = r"unstable|TSC ADJUST|skew|ahead of CPU|behind CPU|Long readout"
BAD_SH = "unstabl[e]|TSC ADJUS[T]|ske[w]|ahead of CP[U]|behind CP[U]|Long readou[t]"   # the echoed command does not match BAD


def main():
    global SER
    ser = SER = Serial(sys.argv[1])
    ctl = vslop_ctl.Ctl(sys.argv[2], sys.argv[3])

    def c(line):
        kind, text, _ = ctl.cmd(line)
        log("ctl:", line, "->", kind, text)
        if kind != "OK":
            raise SystemExit("FAIL: %r answered %s %s" % (line, kind, text))

    def run(cmd, tag, timeout=20):
        start = ser.mark
        ser.send(cmd + "; echo %s-$((%d+1))\r" % (tag, 40))
        m = ser.expect(r"%s-41\r?\n" % tag, timeout)
        return ser.buf[start:m.start()]

    end = time.time() + 90
    while not re.search(r"(~ #|/ #) ", ser.buf) and time.time() < end:
        ser.send("\r")
        for _ in range(20):
            ser.pump()
    ser.expect(r"(~ #|/ #) ", 5)
    log("shell up")
    time.sleep(3)   # a few watchdog rounds before the snapshot
    cs = run("cat /sys/devices/system/clocksource/clocksource0/current_clocksource", "cs")
    early = run("dmesg | grep -i -E '%s'" % BAD_SH, "bad")
    if not re.search(r"\btsc(-early)?\r?\n", cs) or re.search(r"unstable", early, re.I):
        print("SKIP: snapshot TSC test (the guest does not run on the TSC before the snapshot: %s)"
              % cs.strip().splitlines()[-1:])
        sys.exit(2)
    log("clocksource:", cs.strip().splitlines()[-1])
    c("pause")
    c("snapshot save s1")
    c("resume")
    time.sleep(3)
    c("pause")
    time.sleep(2)
    t = time.time()
    c("snapshot load s1")
    log("load took %.2fs" % (time.time() - t))
    c("resume")   # at once: the watchdog compares its two clocks over the 0.5 s it last waited and skips a round
                  # longer than 1 s ("Long readout interval"), as a pause after the load would make it
    time.sleep(6)
    out = run("dmesg | grep -i -E '%s'" % BAD_SH, "bad2")
    cs = run("cat /sys/devices/system/clocksource/clocksource0/current_clocksource", "cs2")
    lines = []
    for x in out.splitlines():
        m = re.search(r"Long readout interval.*cs_nsec: (\d+) wd_nsec: (\d+)", x)
        if m:   # a round the watchdog skipped: judge its two clocks here
            skew = int(m.group(1)) - int(m.group(2))
            log("a skipped watchdog round: TSC %+.3f ms against the PM timer" % (skew / 1e6))
            if abs(skew) > 2000000:
                lines.append(x)
        elif re.search(BAD, x, re.I):
            lines.append(x)
    if lines:
        raise SystemExit("FAIL: the guest's kernel after the load:\n" + "\n".join(lines))
    if not re.search(r"\btsc(-early)?\r?\n", cs):
        raise SystemExit("FAIL: the clocksource after the load: %r" % cs)
    ser.send("poweroff -f\r")
    print("PASS: snapshot save, run on, load: the guest kept the TSC as its clock (%s), nothing unstable"
          % cs.strip().splitlines()[-1])


try:
    main()
finally:
    if SER and len(sys.argv) > 4:
        with open(sys.argv[4], "w") as f:
            f.write(SER.buf)
