#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Read a pcap file as vslop's capture= writes it (src/net/net_pcap.c) and
check it: the classic header (magic a1b2c3d4 little-endian, version 2.4,
link type 1 = Ethernet), then records whose lengths add up to the file's
size exactly, time stamps that never go back, captured length <= original
length <= 262144.

    python3 tests/pcap_check.py FILE [--min-frames N] [--dhcp] [--max-bytes B] [--peers] [--ipv6]

Frames must go both ways (from the guest, and from the NAT, whose MAC is
52:55:0a:00:02:02; with --peers, an internal network's card: from at
least two source MACs, the guest's and another guest's). --dhcp: the guest's DHCP request (UDP to port 67) and
the NAT's answer (UDP to port 68) must be there. --ipv6: IPv6 frames both
ways, among them the NAT's Router Advertisement (ICMPv6 type 134). Prints a one-line
summary; exit 1 with the reason on failure.
Standard library only.
"""
import struct, sys

def fail(msg):
    print("pcap_check: " + msg)
    sys.exit(1)

def main():
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__)
    path, opts = args[0], args[1:]
    min_frames, dhcp, max_bytes, peers, ipv6 = 1, False, None, False, False
    while opts:
        o = opts.pop(0)
        if o == "--min-frames": min_frames = int(opts.pop(0))
        elif o == "--dhcp": dhcp = True
        elif o == "--max-bytes": max_bytes = int(opts.pop(0))
        elif o == "--peers": peers = True
        elif o == "--ipv6": ipv6 = True
        else: fail("unknown option " + o)
    b = open(path, "rb").read()
    if len(b) < 24: fail("shorter than the pcap header (%d bytes)" % len(b))
    magic, vmaj, vmin, zone, sig, snap, link = struct.unpack("<IHHiIII", b[:24])
    if magic != 0xA1B2C3D4 or (vmaj, vmin) != (2, 4) or link != 1 or snap != 262144:
        fail("header: magic %08x version %d.%d snaplen %d link %d" % (magic, vmaj, vmin, snap, link))
    off, n, last, ports, both, v6 = 24, 0, (0, 0), set(), set(), set()
    while off < len(b):
        if len(b) - off < 16: fail("a record header cut short at %d" % off)
        sec, usec, incl, orig = struct.unpack("<IIII", b[off:off + 16])
        if usec >= 1000000 or incl > orig or orig > 262144 or incl > len(b) - off - 16:
            fail("record %d at %d: usec %d incl %d orig %d" % (n, off, usec, incl, orig))
        if (sec, usec) < last: fail("record %d goes back in time" % n)
        last = (sec, usec)
        f = b[off + 16:off + 16 + incl]
        if len(f) >= 42 and f[12:14] == b"\x08\x00" and f[23] == 17:
            ihl = (f[14] & 15) * 4
            if len(f) >= 14 + ihl + 4:
                ports.add(struct.unpack(">H", f[14 + ihl + 2:14 + ihl + 4])[0])
        if len(f) >= 55 and f[12:14] == b"\x86\xdd":
            v6.add("from-guest" if f[6:12] != b"\x52\x55\x0a\x00\x02\x02" else "to-guest")
            if f[20] == 58 and f[54] == 134: v6.add("ra")
        if len(f) >= 14:
            both.add(bytes(f[6:12]) if peers else "from-guest" if f[6:12] != b"\x52\x55\x0a\x00\x02\x02" else "to-guest")
        off += 16 + incl
        n += 1
    if n < min_frames: fail("%d frames, want at least %d" % (n, min_frames))
    if max_bytes is not None and len(b) > max_bytes: fail("%d bytes, the cap was %d" % (len(b), max_bytes))
    if len(both) < 2: fail("frames one way only: %s" % sorted(str(x) for x in both))
    if dhcp and not {67, 68} <= ports: fail("no DHCP request and answer (UDP ports seen: %s)" % sorted(ports)[:20])
    if ipv6 and not {"from-guest", "to-guest", "ra"} <= v6: fail("IPv6: %s, want frames both ways and a Router Advertisement" % sorted(v6))
    print("%d frames, %d bytes, both directions%s%s" % (n, len(b), ", DHCP both ways" if dhcp else "", ", IPv6 both ways with an RA" if ipv6 else ""))

if __name__ == "__main__":
    main()
