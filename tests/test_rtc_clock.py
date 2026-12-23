#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The Linux clock service (vslop-agent --clock-service) in a guest on KVM,
for tests/test_rtc_linux.sh: over COM1 and the control port.

1. clock-ask from an unprivileged user (uid 65534): the host's time is
   taken (the guest's clock was in 2001), a time an hour off the RTC is
   refused, the service gone: "not allowed".
2. The guest stands still: a snapshot saved, loaded STILL_S seconds later
   (KVM restores the guest's clock as it was), and the service moves the
   system clock on within its check interval (10 s).

    test_rtc_clock.py SERIAL_HOST:PORT CONTROL_HOST:PORT TOKEN
"""
import re, socket, sys, time
sys.path.insert(0, "tools")
import vslop_ctl

STILL_S = 20
sp, cp, tok = sys.argv[1:4]
h, _, p = sp.rpartition(":")
for _ in range(100):
    try:
        s = socket.create_connection((h, int(p)), timeout=1); break
    except OSError:
        time.sleep(0.2)
else:
    raise SystemExit("FAIL: no serial")
buf = ""
def pump(t=0.2):
    global buf
    s.settimeout(t)
    try:
        d = s.recv(65536).decode("latin-1")
        if "\x1b[6n" in d: s.sendall(b"\x1b[24;1R")
        buf += d
    except socket.timeout:
        pass
def send(t):
    for ch in t: s.sendall(ch.encode()); time.sleep(0.003)
def expect(rx, t):
    end = time.time() + t
    while time.time() < end:
        m = re.search(rx, buf)
        if m: return m
        pump()
    raise SystemExit("FAIL: no %r in %r" % (rx, buf[-600:]))
n = [0]
def sh(cmd, t=30):
    n[0] += 1
    tag = "done%d" % n[0]
    send(cmd + "; echo " + tag + "-$((1+1))\r")
    return expect(tag + r"-2\r?\n", t)
def guest_clock():
    global buf
    buf = ""
    m = sh("echo clk-$(date +%s)-")
    return int(re.findall(r"clk-(\d+)-", buf[:m.end()])[-1])
ctl = vslop_ctl.Ctl(cp, tok)
def c(line):
    kind, text, data = ctl.cmd(line)
    if kind not in ("OK", "DATA"):
        raise SystemExit("FAIL: %r answered %s %s" % (line, kind, text))
    return text

end = time.time() + 90
while not re.search(r"(~ #|/ #) ", buf) and time.time() < end:
    send("\r"); pump(0.5)
expect(r"(~ #|/ #) ", 5)
sh("mkdir -p /run/vslop-agent; vslop-agent --clock-service --clock-user 65534 2>/tmp/cs.log & echo $! >/tmp/cs.pid; sleep 3")
sh("date -s '2001-01-01 00:00:00' >/dev/null")
if abs(guest_clock() - time.time()) < 3600:
    raise SystemExit("FAIL: the guest's clock did not move to 2001")
global_buf = ""
buf = ""
sh("rtc_probe as 65534 /bin/vslop-agent clock-ask %d 500000000 >/tmp/a1; echo a1=$(cat /tmp/a1)" % int(time.time()))
a1 = re.findall(r"a1=([^\r\n]*)", buf)
d = guest_clock() - time.time()
if not a1 or "done" not in a1[-1] or abs(d) > 3:
    raise SystemExit("FAIL: clock-ask as uid 65534: %r, the guest's clock %+.1f s from the host's" % (a1, d))
buf = ""
sh("rtc_probe as 65534 /bin/vslop-agent clock-ask %d >/tmp/a2; echo a2=$(cat /tmp/a2)" % (int(time.time()) + 3600))
a2 = re.findall(r"a2=([^\r\n]*)", buf)
d2 = guest_clock() - time.time()
if not a2 or "not allowed" not in a2[-1] or abs(d2) > 3:
    raise SystemExit("FAIL: an hour off the RTC: %r, the guest's clock %+.1f s" % (a2, d2))

# 2. standing still
c("pause"); c("snapshot save still"); c("resume")
time.sleep(STILL_S)
c("pause"); c("snapshot load still"); c("resume")
t_load = time.time()
lag = guest_clock() - time.time()
fixed = None
while time.time() - t_load < 25:
    d3 = guest_clock() - time.time()
    if abs(d3) <= 2:
        fixed = time.time() - t_load; break
    time.sleep(1)
buf = ""
sh("cat /tmp/cs.log")
log = [l for l in buf.splitlines() if "vslop-agent:" in l]
if fixed is None:
    raise SystemExit("FAIL: the guest stood still %d s (behind %+.1f s after the load): not fixed in 25 s; log %r" % (STILL_S, lag, log))
buf = ""
sh("kill $(cat /tmp/cs.pid); sleep 1; rtc_probe as 65534 /bin/vslop-agent clock-ask %d >/tmp/a3; echo a3=$(cat /tmp/a3)" % int(time.time()))
a3 = re.findall(r"a3=([^\r\n]*)", buf)
if not a3 or "not allowed" not in a3[-1]:
    raise SystemExit("FAIL: no service: %r" % a3)
print("PASS-CLOCK: clock-ask from uid 65534 set the host's time, one an hour off refused, none without the service; "
      "after %d s standing still (%+.0f s behind) the clock was right %.0f s after the load" % (STILL_S, lag, fixed))
