# SPDX-License-Identifier: GPL-3.0-or-later
"""The guest agent in a running Linux guest (tests/test_agent_linux.sh).

  test_agent_linux.py SERIAL_ADDR CONTROL_ADDR TOKEN WORKDIR

WORKDIR/xfer is vslop's -agent-dir and holds hostfile.bin. Exit 0 = pass.
"""
import hashlib
import os
import re
import socket
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tools"))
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



def main():
    ser = Serial(sys.argv[1])
    ctl = vslop_ctl.Ctl(sys.argv[2], sys.argv[3])
    xfer = os.path.join(sys.argv[4], "xfer")

    def c(line, want="OK"):
        kind, text, data = ctl.cmd(line)
        shown = text if kind != "DATA" else "%d bytes" % len(data or b"")
        log("ctl:", line[:60], "->", kind, shown)
        if want and kind != want:
            raise SystemExit("FAIL: %r answered %s %s" % (line, kind, text))
        return data if kind == "DATA" else text

    def until(what, fn, timeout):
        end = time.time() + timeout
        while time.time() < end:
            r = fn()
            if r:
                return r
            ser.pump(0.2)
        raise SystemExit("FAIL: waited %ds for %s" % (timeout, what))

    def sh(cmd, done, timeout=30):
        ser.send(cmd + "; echo " + done + "-$((1+1))\r")
        return ser.expect(done + r"-2\r?\n", timeout)

    end = time.time() + 90
    while not re.search(r"(~ #|/ #) ", ser.buf) and time.time() < end:
        ser.send("\r")
        for _ in range(20):
            ser.pump()
    ser.expect(r"(~ #|/ #) ", 5)
    log("shell up")
    st = c("agent", "DATA").decode()
    assert "not connected" in st, st
    sh("chmod +x /bin/vslop-agent; mkdir -p /tmp/in; printf guest-clip-1 > /tmp/clip; ls /sys/class/virtio-ports/; "
       "ip link set lo up; ip addr add 10.9.8.7/24 dev lo; ip -6 addr add fd00::7/64 dev lo", "prep")
    ser.send("vslop-agent --clip file:/tmp/clip --dir /tmp/in 2>/tmp/agent.log &\r")
    until("the agent to connect", lambda: c("agent", "DATA").decode().startswith("guest agent connected"), 20)

    # protocol 2: the guest's addresses (asked at hello), its clock
    ip = c("agent ip")
    if "lo - 10.9.8.7/24 fd00::7/64" not in ip or "127.0.0.1" in ip:
        raise SystemExit("FAIL: agent ip: %r" % ip)
    log("agent ip ok:", ip)

    def guest_clock():
        m = sh("echo clk-$(date +%s)-", "clock")
        got = re.findall(r"clk-(\d+)-", ser.buf[:m.end()])
        return int(got[-1])

    sh("date -s '2001-01-01 00:00:00' >/dev/null", "setold")
    if abs(guest_clock() - time.time()) < 3600:
        raise SystemExit("FAIL: the guest's clock did not move to 2001")
    c("agent time-sync")
    if abs(guest_clock() - time.time()) > 5:
        raise SystemExit("FAIL: agent time-sync: the guest's clock is not the host's")
    log("agent time-sync ok")

    # clipboard, guest -> host
    until("the guest's clipboard", lambda: ctl.cmd("clipboard")[2] == b"guest-clip-1", 10)
    log("guest -> host clipboard ok")
    # clipboard, host -> guest (UTF-8, two lines)
    c("clipboard set host-clip-\\xc3\\xa4\\nline2")
    time.sleep(1)
    want = hashlib.md5("host-clip-ä\nline2".encode()).hexdigest()
    m = sh("md5sum /tmp/clip", "clipsum")
    if want not in ser.buf[m.start() - 200:m.start()]:
        raise SystemExit("FAIL: host text not in the guest's clipboard:\n" + ser.buf[m.start() - 200:m.start()])
    m = sh("ls -l /tmp/clip", "clipmode")
    if "-rw-------" not in ser.buf[m.start() - 200:m.start()]:
        raise SystemExit("FAIL: the host's clipboard text is readable by other guest users (CQL-35):\n" + ser.buf[m.start() - 200:m.start()])
    log("host -> guest clipboard ok")
    time.sleep(1.5)   # the agent polls the file: the host's own text must not come back as the guest's
    if ctl.cmd("clipboard")[2] != b"guest-clip-1":
        raise SystemExit("FAIL: the host's text came back as the guest's clipboard")
    sh("printf 'second \\303\\244' > /tmp/clip", "clip2")
    until("the guest's second clipboard", lambda: ctl.cmd("clipboard")[2] == "second ä".encode(), 10)
    log("guest clipboard change seen")

    # a file, host -> guest
    want = hashlib.md5(open(os.path.join(xfer, "hostfile.bin"), "rb").read()).hexdigest()
    c("drop hostfile.bin")
    c("drop ../hostfile.bin", "ERR")
    c("drop nosuch.bin", "ERR")
    until("the file to reach the guest", lambda: 'sent "hostfile.bin"' in c("agent", "DATA").decode(), 30)
    m = sh("md5sum /tmp/in/hostfile.bin", "md5a")
    if want not in ser.buf[m.start() - 200:m.start()]:
        raise SystemExit("FAIL: hostfile.bin's MD5 differs in the guest (want %s)" % want)
    log("host -> guest file ok, md5", want)
    # protocol 3: the drop was a batch of one, announced and ended (the
    # agent shows its folder then, with xdg-open on a desktop: none here)
    def agent_log():
        m = sh("cat /tmp/agent.log", "agentlog")
        return ser.buf[max(0, m.start() - 6000):m.start()]
    until("the drop's end in the agent's log", lambda: "drop done: 1 of 1" in agent_log(), 10)
    if "receiving 1 file(s) from the host" not in agent_log():
        raise SystemExit("FAIL: no DROP_BEGIN seen by the agent")
    log("drop batch begin/end ok")
    # a name Explorer would parse lands defused on the host
    sh("printf x > /tmp/evil.url; vslop-agent send /tmp/evil.url", "sentu")
    until("evil.url_ on the host", lambda: os.path.exists(os.path.join(xfer, "evil.url_")), 30)
    if os.path.exists(os.path.join(xfer, "evil.url")):
        raise SystemExit("FAIL: evil.url kept its name on the host")

    # a file, guest -> host
    sh("dd if=/dev/urandom of=/tmp/g.bin bs=1024 count=2500 2>/dev/null; md5sum /tmp/g.bin", "md5b")
    gm = re.findall(r"([0-9a-f]{32})  /tmp/g.bin", ser.buf)
    if not gm:
        raise SystemExit("FAIL: no md5 of g.bin")
    sh("cp /tmp/g.bin '/tmp/a:b*c.bin'; vslop-agent send /tmp/g.bin '/tmp/a:b*c.bin'", "sent")
    until("g.bin on the host", lambda: os.path.exists(os.path.join(xfer, "a_b_c.bin")), 30)
    got = hashlib.md5(open(os.path.join(xfer, "g.bin"), "rb").read()).hexdigest()
    if got != gm[-1]:
        raise SystemExit("FAIL: g.bin's MD5 on the host %s, in the guest %s" % (got, gm[-1]))
    log("guest -> host file ok, md5", got)
    # --wait: back only once the host has it, with a usable exit status
    sh("cp /tmp/g.bin '/tmp/w %f.bin'; vslop-agent send --wait --uri 'file:///tmp/w%20%25f.bin' && vslop-agent send --wait /nosuch || echo waited=$?", "sentw", 60)
    if not os.path.exists(os.path.join(xfer, "w %f.bin")) or not re.search(r"\nwaited=1\r?\n", ser.buf):
        raise SystemExit("FAIL: send --wait returned before the file was on the host, or its exit status")
    # the same name again: never replaced
    sh("vslop-agent send /tmp/g.bin", "sent2")
    until("g (1).bin on the host", lambda: os.path.exists(os.path.join(xfer, "g (1).bin")), 30)
    left = [n for n in os.listdir(xfer) if n.startswith(".vslop-partial")]
    if left:
        raise SystemExit("FAIL: partial files left: %s" % left)

    # a snapshot is refused while a file is on its way
    with open(os.path.join(xfer, "big.bin"), "wb") as f:
        f.write(b"\0" * (40 << 20))
    c("drop big.bin")
    c("pause")
    r = ctl.cmd("snapshot save s1")
    c("resume")
    log("snapshot during transfer ->", r[0], r[1])
    if r[0] != "ERR" or "file transfer" not in r[1]:
        raise SystemExit("FAIL: a snapshot mid-transfer was not refused")
    until("big.bin to reach the guest", lambda: 'sent "big.bin"' in c("agent", "DATA").decode(), 60)
    os.unlink(os.path.join(xfer, "big.bin"))
    sh("rm /tmp/in/big.bin", "rmbig")

    # snapshot save and load while idle: the session goes on afterwards
    c("pause")
    c("snapshot save s2")
    c("resume")
    sh("printf before-load > /tmp/clip", "clip3")
    until("before-load", lambda: ctl.cmd("clipboard")[2] == b"before-load", 10)
    c("pause")
    c("snapshot load s2")
    c("resume")
    until("the agent to reconnect after the load", lambda: c("agent", "DATA").decode().startswith("guest agent connected"), 20)
    c("clipboard set after-load")
    time.sleep(1)
    want = hashlib.md5(b"after-load").hexdigest()
    m = sh("md5sum /tmp/clip", "clipsum2")
    if want not in ser.buf[m.start() - 200:m.start()]:
        raise SystemExit("FAIL: clipboard to the guest after a snapshot load")
    sh("printf guest-after-load > /tmp/clip", "clip4")
    until("the guest's clipboard after the load", lambda: ctl.cmd("clipboard")[2] == b"guest-after-load", 10)
    log("snapshot save/load: the agent's session goes on")
    os.unlink(os.path.join(sys.argv[4], "s2"))

    # a snapshot taken with the guest's clock in 2001 and loaded: the agent sets it to now
    sh("date -s '2001-01-01 00:00:00' >/dev/null", "setold2")
    c("pause")
    c("snapshot save s3")
    c("resume")
    time.sleep(1)
    c("pause")
    c("snapshot load s3")
    c("resume")
    until("the agent to reconnect after the second load", lambda: c("agent", "DATA").decode().startswith("guest agent connected"), 20)
    until("the guest's clock set after the load", lambda: abs(guest_clock() - time.time()) <= 5, 15)
    log("clock set by itself after a snapshot load")
    os.unlink(os.path.join(sys.argv[4], "s3"))
    sh("cat /tmp/agent.log", "alog")

    # shut down: through the agent (nothing in this guest answers the power button)
    # (poweroff -f is so quick that vslop may exit before its answer is out)
    try:
        r = c("shutdown 60")
        if "guest agent" not in r:
            raise SystemExit("FAIL: shutdown did not go through the agent: %r" % r)
    except vslop_ctl.CtlError:
        log("vslop exited before answering shutdown")
    ser.expect(r"fake systemctl: --no-ask-password poweroff", 15)
    print("PASS: guest agent with Linux's virtio_console: clipboard both ways (no echo), files both ways "
          "(MD5s match, names cleaned, never replaced), snapshot refused mid-transfer and the session going on after a load; "
          "agent ip, time-sync and the clock set after a load, shutdown through the agent")


if __name__ == "__main__":
    main()
