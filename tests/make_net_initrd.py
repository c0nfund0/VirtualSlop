#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build a Linux initramfs for the network test: BusyBox plus kernel modules
(the e1000e driver, and af_packet for the DHCP client), with a DHCP client
script.

    python3 tests/make_net_initrd.py out.gz busybox module.ko...

Boots to a shell on the serial console, like make_initrd.py's; `netup` loads
the modules in the order given, waits for the link and runs DHCP.
"""
import gzip, os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from make_initrd import entry, INIT

DHCP = b"""#!/bin/sh
case "$1" in
bound|renew)
    ifconfig $interface $ip netmask ${subnet:-255.255.255.0}
    route add default gw $router
    echo "nameserver $dns" > /etc/resolv.conf
    echo "dhcp: $interface $ip router $router dns $dns" ;;
esac
"""
NETUP = b"""#!/bin/sh
for m in %s; do insmod /lib/$m || exit 1; done
ifconfig eth0 up
i=0
while [ "$(cat /sys/class/net/eth0/carrier 2>/dev/null)" != 1 ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i+1)); done
udhcpc -i eth0 -s /bin/dhcp.script -q -n -t 5
"""

def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    bb = open(sys.argv[2], "rb").read()
    mods = sys.argv[3:]
    a = b""
    for d in ("bin", "dev", "proc", "sys", "tmp", "etc", "lib"):
        a += entry(d, 0o040755)
    a += entry("dev/console", 0o020600, rdev=(5, 1))
    a += entry("bin/busybox", 0o100755, bb)
    a += entry("bin/sh", 0o120777, b"busybox")
    a += entry("bin/dhcp.script", 0o100755, DHCP)
    names = [os.path.basename(m) for m in mods]
    a += entry("bin/netup", 0o100755, NETUP % " ".join(names).encode())
    for m, n in zip(mods, names):
        a += entry("lib/" + n, 0o100644, open(m, "rb").read())
    a += entry("init", 0o100755, INIT)
    a += entry("TRAILER!!!", 0)
    a += b"\0" * (-len(a) % 512)
    with gzip.open(sys.argv[1], "wb", 6) as f:
        f.write(a)
    print("wrote %s (%d bytes)" % (sys.argv[1], os.path.getsize(sys.argv[1])))

if __name__ == "__main__":
    main()
