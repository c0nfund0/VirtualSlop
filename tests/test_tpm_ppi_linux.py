#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The TPM's physical presence interface end to end on KVM (run by
tests/test_tpm_ppi_linux.sh): OVMF + -tpm + a Linux kernel with tpm_crb and
tpm_ppi (Ubuntu's generic kernel). Linux asks for a TPM Clear through
/sys/class/tpm/tpm0/ppi/request (the _DSM), reboots; OVMF shows its
confirmation prompt; F12 on the PS/2 keyboard (control port) accepts it;
after the reboot Linux reports "5 0: Success".

usage: test_tpm_ppi_linux.py VSLOP OVMF KERNEL INITRD TPMFILE PORT LOGDIR
"""
import re
import socket
import subprocess
import sys
import time

vslop, ovmf, kernel, initrd, tpmfile, port, logdir = sys.argv[1:8]
port = int(port)
TOKEN = "ppitest0123456789"
p = subprocess.Popen([vslop, "-bios", ovmf, "-m", "1024", "-tpm", tpmfile, "-kernel", kernel, "-initrd", initrd,
                      "-append", "console=ttyS0", "-serial", "tcp:127.0.0.1:%d" % port,
                      "-control", "127.0.0.1:%d,token=%s" % (port + 1, TOKEN),
                      "-timeout", "300", "-expect", "never-printed-by-the-guest"],
                     stdin=subprocess.DEVNULL, stdout=open(logdir + "/ppi-vslop.log", "wb"), stderr=subprocess.STDOUT)
s = None
for _ in range(100):
    try:
        s = socket.create_connection(("127.0.0.1", port))
        break
    except OSError:
        time.sleep(0.1)
if not s:
    sys.exit("cannot reach vslop's serial port")
s.settimeout(0.5)
buf = b""
log = open(logdir + "/ppi-serial.log", "wb")


def wait(rx, t):
    global buf
    end = time.time() + t
    while time.time() < end:
        m = re.search(rx, buf)
        if m:
            buf = buf[m.end():]
            return m
        try:
            d = s.recv(65536)
            if not d:
                return None
            log.write(d)
            log.flush()
            buf += d
        except socket.timeout:
            pass
    return None


def shell(t):
    """Wait for the initrd's banner, then for the shell itself to run a
    command. Not its prompt: BusyBox's ash shows the working folder there,
    "/ # " in 1.30 (Ubuntu 22.04) but "~ # " in 1.36 (Ubuntu 24.04, CI),
    since HOME is / too."""
    end = time.time() + t
    if not wait(rb"vslop: Linux userspace is up", t):
        return None
    n = 0
    while time.time() < end:
        n += 1
        s.sendall(b"echo shell-%d-$((6*7))\r" % n)
        if wait(rb"shell-%d-42" % n, 3):
            return True
    return None


def step(ok, what):
    if not ok:
        p.kill()
        sys.exit("FAIL: " + what)


step(shell(120), "no shell after the first boot")
s.sendall(b"mount -t sysfs s /sys 2>/dev/null; P=/sys/class/tpm/tpm0/ppi; cat $P/version; echo 5 > $P/request; "
          b"echo req-$(cat $P/request)-$((6*7))\r")
step(wait(rb"req-5-42", 20), "Linux could not request a TPM Clear through the PPI _DSM")
s.sendall(b"reboot -f\r")
step(wait(rb"Press F12 to clear the TPM", 120), "OVMF did not ask to confirm the Clear")
time.sleep(1)
subprocess.run([sys.executable, "tools/vslop_ctl.py", "127.0.0.1:%d" % (port + 1), TOKEN, "key", "f12"],
               check=True, stdout=subprocess.DEVNULL)
step(shell(120), "no shell after the Clear")
# resp-42-: computed by the shell, so the echo of the typed line cannot match
s.sendall(b"mount -t sysfs s /sys 2>/dev/null; echo resp-$((6*7))-$(cat /sys/class/tpm/tpm0/ppi/response)-end\r")
m = wait(rb"resp-42-([^\r\n]*)-end", 20)
step(m, "cannot read the PPI response")
s.sendall(b"poweroff -f\r")
time.sleep(1)
p.kill()
r = m.group(1).decode(errors="replace")
step(r == "5 0: Success", "PPI response %r, not '5 0: Success'" % r)
print("ok: Clear requested through _DSM, confirmed at OVMF's prompt with F12, response '%s'" % r)
