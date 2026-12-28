# SPDX-License-Identifier: GPL-3.0-or-later
"""A -hyperv snapshot across a cold start (tests/test_hyperv_linux.sh).

  test_hyperv_snap_linux.py save SERIAL_ADDR CONTROL_ADDR TOKEN STATEFILE
  test_hyperv_snap_linux.py load SERIAL_ADDR CONTROL_ADDR TOKEN STATEFILE

save: the guest (Linux on Hyper-V's clock: hyperv_clocksource_tsc_page,
stimer0's clock events) prints "u N UPTIME" five times a second; the test
pauses it, saves snapshot s1 and writes the last N and UPTIME to STATEFILE.
load: another vslop, started afresh (its kvmclock near 0), is paused, loads
s1 and resumes. Pass: the lines go on from N, one after another, at the
sleep's pace (the synthetic timers fire), and the guest's uptime (its
Hyper-V reference clock) goes on from the saved one - neither back to the
new process's start nor forward by the time the file sat on disk - and
every CPU's synthetic timer interrupts keep counting. Exit 0 = pass.
"""
import re
import sys
import time

sys.path.insert(0, __file__.rsplit("/", 1)[0])
sys.path.insert(0, __file__.rsplit("/", 2)[0] + "/tools")
import vslop_ctl  # noqa: E402
from test_snapshot_linux import Serial, log  # noqa: E402

LINE = re.compile(r"u (\d+) (\d+\.\d+)\r?\n")


def lines(ser, since):
    return [(int(a), float(b)) for a, b in LINE.findall(ser.buf[since:])]


def hvs(ser):
    """Per-CPU Hyper-V synthetic timer interrupt counts (HVS)."""
    start = ser.mark
    ser.send("grep -E '^ *HVS:' /proc/interrupts; echo hvs-$((5+6))\r")
    m = ser.expect(r"hvs-11\r?\n", 10)
    for line in ser.buf[start:m.start()].splitlines():
        if line.strip().startswith("HVS:"):
            nums = []
            for w in line.split()[1:]:
                if not w.isdigit():
                    break
                nums.append(int(w))
            return nums
    raise SystemExit("FAIL: no HVS line in /proc/interrupts (no synthetic timers in the guest)")


def main():
    phase, saddr, caddr, tok, state = sys.argv[1:6]
    ser = Serial(saddr)
    ctl = vslop_ctl.Ctl(caddr, tok)

    def c(line, want="OK"):
        kind, text, _ = ctl.cmd(line)
        log("ctl:", line, "->", kind, text)
        if want and kind != want:
            raise SystemExit("FAIL: %r answered %s %s" % (line, kind, text))
        return text

    if phase == "save":
        end = time.time() + 90
        while not re.search(r"(~ #|/ #) ", ser.buf) and time.time() < end:
            ser.send("\r")
            for _ in range(20):
                ser.pump()
        ser.expect(r"(~ #|/ #) ", 5)
        ser.send("cat /sys/devices/system/clocksource/clocksource0/current_clocksource\r")
        ser.expect(r"hyperv_clocksource_tsc_page", 10)
        ser.send("i=0; while true; do i=$((i+1)); echo \"u $i $(cut -d' ' -f1 /proc/uptime)\"; sleep 0.2; done &\r")
        ser.expect(r"u 40 ", 40)   # some seconds of guest time: a clock that restarts at 0 stalls it as long
        c("pause")
        ser.pump(0.5)
        n, up = lines(ser, 0)[-1]
        c("snapshot save s1")
        with open(state, "w") as f:
            f.write("%d %s\n" % (n, up))
        log("saved at line %d, guest uptime %.2f" % (n, up))
        c("poweroff", None)
        return
    n0, up0 = open(state).read().split()
    n0, up0 = int(n0), float(up0)
    for _ in range(100):   # the fresh vslop's control port
        try:
            c("pause")
            break
        except (OSError, vslop_ctl.CtlError):
            time.sleep(0.1)
    ser.pump(0.3)
    mark = len(ser.buf)
    t = time.time()
    c("snapshot load s1")
    c("resume")
    ser.expect(r"u %d " % (n0 + 15), 30)
    took = time.time() - t
    got = lines(ser, mark)
    log("after the load:", got[:3], "...", got[-2:], "in %.1fs" % took)
    if not got or got[0][0] > n0 + 2:
        raise SystemExit("FAIL: the lines did not go on from the saved one (%d): %s" % (n0, got[:4]))
    if [g[0] for g in got] != list(range(got[0][0], got[0][0] + len(got))):
        raise SystemExit("FAIL: lines after the load are not consecutive: %s" % got)
    ups = [g[1] for g in got]
    if ups != sorted(ups) or ups[0] < up0 or ups[0] > up0 + 2.0:
        raise SystemExit("FAIL: the guest's Hyper-V clock did not go on from %.2f: %s" % (up0, ups[:5]))
    # without the saved reference time the guest's clock source reads less
    # than before the save, and Linux holds its time still until it catches up
    if took > (len(got) - 1) * 0.2 * 1.5 + 1.5:
        raise SystemExit("FAIL: %d sleeps of 0.2 s took %.1f s (the guest's clock stood still)" % (len(got) - 1, took))
    span = ups[-1] - ups[0]
    if not 1.5 < span < 3 * (len(got) - 1) * 0.2 + 1:
        raise SystemExit("FAIL: %d sleeps of 0.2 s took %.2f s of guest time" % (len(got) - 1, span))
    a = hvs(ser)
    time.sleep(2)
    b = hvs(ser)
    if len(a) < 2 or not all(y > x for x, y in zip(a, b)):
        raise SystemExit("FAIL: a CPU's synthetic timer stopped after the load: %s -> %s" % (a, b))
    ser.send("kill %1; poweroff -f\r")
    print("PASS: -hyperv snapshot loaded in a fresh vslop: lines on from %d, guest clock on from %.2f s "
          "(%.2f s for %d sleeps), synthetic timers fire on every CPU (%s -> %s)" % (n0, up0, span, len(got) - 1, a, b))


if __name__ == "__main__":
    main()
