#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Write the seed corpora for the fuzz targets (tests/fuzz/corpus/<target>/).

Each seed is a short, *valid* guest program in fuzz_vslop.c's input format,
doing what a driver does (set up a command list and ring a doorbell, send a
frame, ...), so the fuzzer starts from inputs that reach deep into each
device and mutates from there. None of them is a known crash.

Input format (little-endian):
  header: u8 flags (bit 0: -hda is a VDI image; bit 1: RAM tile from 1 MB up),
          u16 tile length T (0-1024), T bytes tiled over guest RAM
  ops:    0 OUT   u8 port-range, u8 offset, u8 size code, u32 value
          1 IN    u8 port-range, u8 offset, u8 size code
          2 MMIOW u8 region, u32 offset, u8 size code, u64 value
          3 MMIOR u8 region, u32 offset, u8 size code
          4 RAMW  u32 address, u8 n, n bytes
          5 TICK  u32 microseconds
          6 POLL  (machine_poll + inject)
          7 EXTRA u8 sub, ... (target specific, see fz_extra())
          8 PCIW  u8 function, u8 offset, u8 size code, u32 value
          9 PCIR  u8 function, u8 offset, u8 size code
  size code: 0 = 1 byte, 1 = 2, 2 = 4, 3 = 8.
"""
import os
import struct
import sys

SZ = {1: 0, 2: 1, 4: 2, 8: 3}


class P:
    def __init__(self, flags=0, tile=b""):
        self.b = bytearray([flags]) + struct.pack("<H", len(tile)) + tile

    def out(self, rng, off, size, val):
        self.b += bytes([0, rng, off, SZ[size]]) + struct.pack("<I", val & 0xFFFFFFFF); return self

    def inp(self, rng, off, size, times=1):
        for _ in range(times):
            self.b += bytes([1, rng, off, SZ[size]])
        return self

    def mw(self, reg, off, size, val):
        self.b += bytes([2, reg]) + struct.pack("<I", off) + bytes([SZ[size]]) + struct.pack("<Q", val & (2**64 - 1)); return self

    def mr(self, reg, off, size):
        self.b += bytes([3, reg]) + struct.pack("<I", off) + bytes([SZ[size]]); return self

    def ram(self, addr, data):
        data = bytes(data)
        for i in range(0, len(data), 255):
            chunk = data[i:i + 255]
            self.b += bytes([4]) + struct.pack("<I", addr + i) + bytes([len(chunk)]) + chunk
        return self

    def tick(self, us):
        self.b += bytes([5]) + struct.pack("<I", us); return self

    def poll(self):
        self.b += bytes([6]); return self

    def extra(self, sub, data=b""):
        self.b += bytes([7, sub]) + bytes(data); return self

    def pciw(self, fn, off, size, val):
        self.b += bytes([8, fn, off, SZ[size]]) + struct.pack("<I", val); return self

    def pcir(self, fn, off, size):
        self.b += bytes([9, fn, off, SZ[size]]); return self


def le32(*v): return b"".join(struct.pack("<I", x & 0xFFFFFFFF) for x in v)
def le64(*v): return b"".join(struct.pack("<Q", x) for x in v)
def be16(v): return struct.pack(">H", v)
def be32(v): return struct.pack(">I", v)


def csum(b):
    if len(b) % 2:
        b = b + b"\0"
    s = sum(struct.unpack("!%dH" % (len(b) // 2), b))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return (~s) & 0xFFFF


GUEST_MAC = bytes([0x52, 0x54, 0, 0x12, 0x34, 0x56])
GW_MAC = bytes([0x52, 0x55, 0x0A, 0, 2, 2])
GUEST, GW, DNS = 0x0A00020F, 0x0A000202, 0x0A000203


def ip4(proto, src, dst, payload, ident=1):
    h = bytearray(struct.pack("!BBHHHBBHII", 0x45, 0, 20 + len(payload), ident, 0x4000, 64, proto, 0, src, dst))
    h[10:12] = struct.pack("!H", csum(bytes(h)))
    return bytes(h) + payload


def eth(dst, typ, payload):
    return dst + GUEST_MAC + struct.pack("!H", typ) + payload


def udp(src, dst, sport, dport, data):
    u = struct.pack("!HHHH", sport, dport, 8 + len(data), 0) + data
    return ip4(17, src, dst, u)


def tcp(src, dst, sport, dport, seq, ack, flags, data=b"", opts=b""):
    hl = 20 + len(opts)
    t = struct.pack("!HHIIBBHHH", sport, dport, seq, ack, (hl // 4) << 4, flags, 65535, 0, 0) + opts + data
    ph = struct.pack("!IIBBH", src, dst, 0, 6, len(t))
    t = t[:16] + struct.pack("!H", csum(ph + t)) + t[18:]
    return ip4(6, src, dst, t)


def frames():
    arp = eth(b"\xff" * 6, 0x0806, struct.pack("!HHBBH", 1, 0x0800, 6, 4, 1) + GUEST_MAC + be32(GUEST) + b"\0" * 6 + be32(GW))
    dhcp = bytearray(240)
    dhcp[0:4] = bytes([1, 1, 6, 0]); dhcp[4:8] = b"\x12\x34\x56\x78"; dhcp[28:34] = GUEST_MAC
    dhcp[236:240] = be32(0x63825363)
    disc = bytes(dhcp) + bytes([53, 1, 1, 255])
    req = bytes(dhcp) + bytes([53, 1, 3, 50, 4]) + be32(GUEST) + bytes([255])
    dhcp_d = eth(b"\xff" * 6, 0x0800, udp(0, 0xFFFFFFFF, 68, 67, disc))
    dhcp_r = eth(b"\xff" * 6, 0x0800, udp(0, 0xFFFFFFFF, 68, 67, req))
    icmp = bytes([8, 0, 0, 0, 0, 1, 0, 1]) + b"pingdata" * 4
    icmp = icmp[:2] + struct.pack("!H", csum(icmp)) + icmp[4:]
    ping_gw = eth(GW_MAC, 0x0800, ip4(1, GUEST, GW, icmp))
    ping_out = eth(GW_MAC, 0x0800, ip4(1, GUEST, 0x08080808, icmp))
    dns = eth(GW_MAC, 0x0800, udp(GUEST, DNS, 40000, 53, b"\x12\x34\x01\x00\x00\x01\0\0\0\0\0\0\x07example\x03com\0\0\x01\0\x01"))
    udp_out = eth(GW_MAC, 0x0800, udp(GUEST, 0x01020304, 40001, 9999, b"hello"))
    syn = eth(GW_MAC, 0x0800, tcp(GUEST, GW, 40002, 80, 1000, 0, 0x02, opts=bytes([2, 4, 5, 0xB4, 1, 1, 4, 2])))
    return dict(arp=arp, dhcp_d=dhcp_d, dhcp_r=dhcp_r, ping_gw=ping_gw, ping_out=ping_out, dns=dns, udp_out=udp_out, syn=syn)


# IPv6 (src/net/net_ip6.c): card 0's prefix fd56:736c:6f70:2::/64
G6 = bytes.fromhex("fd56736c6f7000025054fffe123456aa")
LL6 = bytes.fromhex("fe80000000000000505400fffe123456")
GW6 = bytes.fromhex("fd56736c6f7000020000000000000002")
DNS6 = bytes.fromhex("fd56736c6f7000020000000000000003")
R6 = bytes.fromhex("fe800000000000000000000000000002")
FAR6 = bytes.fromhex("0064ff9b0000000000000000c0000207")   # NAT64 of 192.0.2.7


def ip6(nh, src, dst, payload, hlim=64, ext=b""):
    return struct.pack("!IHBB", 0x60000000, len(ext) + len(payload), nh, hlim) + src + dst + ext + payload


def csum6(src, dst, nh, data):
    return csum(src + dst + struct.pack("!IxxxB", len(data), nh) + data)


def icmp6(src, dst, msg, hlim=64):
    msg = msg[:2] + b"\0\0" + msg[4:]
    msg = msg[:2] + struct.pack("!H", csum6(src, dst, 58, msg)) + msg[4:]
    return eth(GW_MAC, 0x86DD, ip6(58, src, dst, msg, hlim))


def frames6():
    rs = icmp6(LL6, bytes.fromhex("ff020000000000000000000000000002"), bytes([133, 0, 0, 0, 0, 0, 0, 0]), 255)
    ns = icmp6(G6, bytes.fromhex("ff0200000000000000000001ff000002"), bytes([135, 0, 0, 0, 0, 0, 0, 0]) + GW6, 255)
    echo = icmp6(G6, GW6, bytes([128, 0, 0, 0, 0, 1, 0, 1]) + b"ping6" * 8)
    t = struct.pack("!HHIIBBHHH", 40010, 80, 1000, 0, 6 << 4, 0x02, 65535, 0, 0) + bytes([2, 4, 5, 0xA0])
    syn6 = eth(GW_MAC, 0x86DD, ip6(6, G6, FAR6, t))
    syn6_gw = eth(GW_MAC, 0x86DD, ip6(6, G6, GW6, t))
    u = struct.pack("!HHHH", 40011, 443, 8 + 5, 0) + b"hello"
    udp6_out = eth(GW_MAC, 0x86DD, ip6(17, G6, FAR6, u))
    q = b"\x12\x34\x01\x00\x00\x01\0\0\0\0\0\0\x07example\x03com\0\0\x1c\0\x01"
    dns6 = eth(GW_MAC, 0x86DD, ip6(17, G6, DNS6, struct.pack("!HHHH", 40012, 53, 8 + len(q), 0) + q))
    # hop-by-hop + destination options in front of UDP; a fragment header
    ext = bytes([60, 0, 1, 4, 0, 0, 0, 0]) + bytes([17, 0, 1, 4, 0, 0, 0, 0])
    udp6_ext = eth(GW_MAC, 0x86DD, ip6(0, G6, FAR6, u, ext=ext))
    frag = eth(GW_MAC, 0x86DD, ip6(44, G6, FAR6, u, ext=bytes([17, 0, 0, 1, 0, 0, 0, 7])))
    return dict(rs6=rs, ns6=ns, echo6=echo, syn6=syn6, syn6_gw=syn6_gw, udp6_out=udp6_out, dns6=dns6, udp6_ext=udp6_ext, frag6=frag)


def iss_after(now_ns):
    return (1 * 1103515245 + 12345 + now_ns) & 0xFFFFFFFF


def seeds_net():
    f = frames()
    out = {}
    for k, v in f.items():
        out[k] = P().extra(0, struct.pack("<H", len(v)) + v).tick(1000).poll()
    # a TCP connection: SYN, the host's connect() completes, ACK, data both ways, FIN
    now = 1_000_000_000
    iss = iss_after(now)
    p = P().extra(0, struct.pack("<H", len(f["syn"])) + f["syn"]).extra(2, [3]).tick(1000).poll()
    ack = eth(GW_MAC, 0x0800, tcp(GUEST, GW, 40002, 80, 1001, iss + 1, 0x10))
    data = eth(GW_MAC, 0x0800, tcp(GUEST, GW, 40002, 80, 1001, iss + 1, 0x18, b"GET / HTTP/1.0\r\n\r\n"))
    p.extra(0, struct.pack("<H", len(ack)) + ack)
    p.extra(0, struct.pack("<H", len(data)) + data)
    p.extra(1, bytes([0]) + struct.pack("<H", 40) + b"HTTP/1.0 200 OK\r\nContent-Length: 4\r\n\r\nok\r\n")
    p.tick(1000).poll()
    fin = eth(GW_MAC, 0x0800, tcp(GUEST, GW, 40002, 80, 1019, iss + 41, 0x11))
    p.extra(0, struct.pack("<H", len(fin)) + fin).extra(1, bytes([1, 0, 0])).tick(1000).poll().tick(400000).poll()
    out["tcp"] = p
    # the same, with the sender thread's steps in between (fuzz_vslop.c plays
    # the thread for this target): it takes the queued data, the guest sends
    # more and its FIN while the send is "in progress", then the send takes
    # part; next job, a reset from the guest while it is held, then the end
    p = P().extra(0, struct.pack("<H", len(f["syn"])) + f["syn"]).extra(2, [3]).tick(1000).poll()
    p.extra(0, struct.pack("<H", len(ack)) + ack)
    p.extra(0, struct.pack("<H", len(data)) + data).poll()
    p.extra(5)
    more = eth(GW_MAC, 0x0800, tcp(GUEST, GW, 40002, 80, 1019, iss + 1, 0x18, bytes(range(256)) * 5))
    fin2 = eth(GW_MAC, 0x0800, tcp(GUEST, GW, 40002, 80, 1019 + 1280, iss + 1, 0x11))
    p.extra(0, struct.pack("<H", len(more)) + more).poll()
    p.extra(0, struct.pack("<H", len(fin2)) + fin2).poll()
    p.extra(6, bytes([1]) + struct.pack("<H", 7))
    p.extra(5)
    rst = eth(GW_MAC, 0x0800, tcp(GUEST, GW, 40002, 80, 1019 + 1281, iss + 1, 0x14))
    p.extra(0, struct.pack("<H", len(rst)) + rst).poll()
    p.extra(6, bytes([0, 0, 0])).tick(1000).poll()
    out["tcp_sender"] = p
    # bulk: window scaling, then 4 KB segments repeated (extra 7) while the
    # sender holds a job, so the rx ring grows under it; then the job ends
    syn_ws = eth(GW_MAC, 0x0800, tcp(GUEST, GW, 40003, 80, 5000, 0, 0x02, opts=bytes([2, 4, 5, 0xB4, 1, 3, 3, 7])))
    p = P().extra(0, struct.pack("<H", len(syn_ws)) + syn_ws).extra(2, [3]).tick(1000).poll()
    ack3 = eth(GW_MAC, 0x0800, tcp(GUEST, GW, 40003, 80, 5001, iss + 1, 0x10))
    seg = eth(GW_MAC, 0x0800, tcp(GUEST, GW, 40003, 80, 5001, iss + 1, 0x18, bytes(range(256)) * 16))
    p.extra(0, struct.pack("<H", len(ack3)) + ack3)
    p.extra(0, struct.pack("<H", len(seg)) + seg).poll().extra(5)
    seg2 = eth(GW_MAC, 0x0800, tcp(GUEST, GW, 40003, 80, 5001 + 4096, iss + 1, 0x18, bytes(range(256)) * 16))
    p.extra(0, struct.pack("<H", len(seg2)) + seg2).extra(7, [40]).poll()
    p.extra(6, bytes([1]) + struct.pack("<H", 1000)).extra(5).extra(7, [20]).poll().extra(6, bytes([2, 0, 0]))
    p.tick(1000).poll().extra(5).extra(6, bytes([0, 0, 0])).tick(1000).poll()
    out["tcp_bulk"] = p
    # IPv6: each frame alone, then a connection through NAT64's prefix
    # (,host and every mode by extra 2's byte), a datagram answered
    for k, v in frames6().items():
        out[k] = P().extra(0, struct.pack("<H", len(f["arp"])) + f["arp"]).extra(0, struct.pack("<H", len(v)) + v).tick(1000).poll()
    f6 = frames6()
    p = P().extra(2, [0x0B]).extra(0, struct.pack("<H", len(f6["rs6"])) + f6["rs6"])
    p.extra(0, struct.pack("<H", len(f6["syn6"])) + f6["syn6"]).tick(1000).poll()
    t = struct.pack("!HHIIBBHHH", 40010, 80, 1001, iss + 1, 5 << 4, 0x18, 65535, 0, 0) + b"GET / HTTP/1.0\r\n\r\n"
    d6 = eth(GW_MAC, 0x86DD, ip6(6, G6, FAR6, t))
    p.extra(0, struct.pack("<H", len(d6)) + d6)
    p.extra(1, bytes([0]) + struct.pack("<H", 8) + b"HTTP/1.0").tick(1000).poll()
    p.extra(0, struct.pack("<H", len(f6["udp6_out"])) + f6["udp6_out"]).extra(3, le32(0xC0000207) + struct.pack("<H", 443))
    p.extra(1, bytes([0]) + struct.pack("<H", 5) + b"reply").tick(1000).poll()
    p.extra(2, [0x2B | 0x40]).extra(0, struct.pack("<H", len(f6["syn6_gw"])) + f6["syn6_gw"]).tick(1000).poll()
    p.extra(2, [0x83]).extra(0, struct.pack("<H", len(f6["syn6"])) + f6["syn6"]).tick(1000).poll()
    out["v6_session"] = p
    # a DNS answer coming back
    out["dns_reply"] = P().extra(0, struct.pack("<H", len(f["dns"])) + f["dns"]).extra(3, le32(0x08080808) + struct.pack("<H", 53)) \
        .extra(1, bytes([0]) + struct.pack("<H", 12) + b"\x12\x34\x81\x80\0\x01\0\x01\0\0\0\0").tick(1000).poll()
    return out


def e1k_setup(p):
    R = 0
    p.mw(R, 0x2800, 4, 0x50000).mw(R, 0x2804, 4, 0).mw(R, 0x2808, 4, 0x1000).mw(R, 0x2810, 4, 0).mw(R, 0x2818, 4, 0xF0)
    p.mw(R, 0x0100, 4, 0x04008002)    # RCTL: EN, broadcast accept, strip CRC
    p.mw(R, 0x3800, 4, 0x60000).mw(R, 0x3804, 4, 0).mw(R, 0x3808, 4, 0x1000).mw(R, 0x3810, 4, 0).mw(R, 0x3818, 4, 0)
    p.mw(R, 0x0400, 4, 0x0103F0FA)    # TCTL: EN, PSP
    p.mw(R, 0x00D0, 4, 0x1F6DF)       # IMS
    # receive descriptors: buffers at 0x70000 + 2 KB * i
    rx = b"".join(le64(0x70000 + 0x800 * i, 0) for i in range(32))
    p.ram(0x50000, rx)
    return p


def seeds_e1000e():
    out = {}
    f = frames()
    for name in ("arp", "dhcp_d", "ping_gw", "dns", "syn"):
        fr = f[name]
        p = e1k_setup(P())
        p.ram(0x61000, fr)
        # legacy descriptor: address, length, CSO, CMD = EOP | IFCS | RS
        p.ram(0x60000, le64(0x61000) + struct.pack("<HBBBBH", len(fr), 0, 0x0B, 0, 0, 0))
        p.mw(0, 0x3818, 4, 1).tick(1000).poll().mr(0, 0x00C0, 4)
        out["tx_" + name] = p
    # extended: context descriptor (TSO, IPv4 TCP) + one data descriptor
    big = tcp(GUEST, GW, 40002, 80, 1000, 1, 0x18, b"A" * 3000)
    fr = GW_MAC + GUEST_MAC + b"\x08\x00" + big
    p = e1k_setup(P())
    p.ram(0x62000, fr)
    ctx = bytes([14, 24]) + struct.pack("<H", 14 + 19) + bytes([34, 50]) + struct.pack("<H", 0)
    ctx += struct.pack("<I", (len(fr) - 54) | (0x20 | 0x04 | 0x02 | 0x01) << 24 | 0 << 20)
    ctx += struct.pack("<I", 54 << 8 | 1460 << 16)
    data = le64(0x62000) + struct.pack("<I", len(fr) | 1 << 20 | (0x20 | 0x04 | 0x01 | 0x08) << 24) + struct.pack("<I", 0x0300)
    p.ram(0x60000, ctx + data).mw(0, 0x3818, 4, 2).tick(1000).poll()
    out["tx_tso"] = p
    # receive: a frame from the NAT (ARP reply) lands in the guest's ring
    p = e1k_setup(P()).extra(4, struct.pack("<H", 60) + bytes(range(60))).mr(0, 0x2810, 4).mr(0, 0x00C0, 4)
    out["rx"] = p
    # the NAT's TCP sessions (fz_extra is shared): with no sender thread here
    n = seeds_net()
    for k in ("tcp", "tcp_sender", "tcp_bulk"):
        out["nat_" + k] = n[k]
    # registers through the I/O BAR, EEPROM and PHY
    p = P().out(1, 0, 4, 0x14).out(1, 4, 4, 0x1).inp(1, 4, 4).out(1, 0, 4, 0x20).out(1, 4, 4, 0x08220000).inp(1, 4, 4)
    p.mw(0, 0x20, 4, 0x0C3F0000 | 1 << 21).mr(0, 0x20, 4).mw(0, 0, 4, 0x04000000)
    out["io_eeprom_phy"] = p
    return out


def seeds_ahci():
    out = {}
    def port(p, n, clb, fb):
        base = 0x100 + 0x80 * n
        p.mw(0, 0x04, 4, 0x80000002)            # GHC: AE, IE
        p.mw(0, base + 0x00, 4, clb).mw(0, base + 0x04, 4, 0).mw(0, base + 0x08, 4, fb).mw(0, base + 0x0C, 4, 0)
        p.mw(0, base + 0x14, 4, 0xFDC000FF)       # IE
        p.mw(0, base + 0x18, 4, 0x11)             # FRE | ST
        return base
    def cmd(p, clb, ctba, fis, prdt, acmd=b"", flags=5, slot=0):
        prdtl = len(prdt)
        p.ram(clb + 32 * slot, le32(flags | prdtl << 16, 0, ctba, 0) + b"\0" * 16)
        tbl = bytearray(0x80 + 16 * prdtl)
        tbl[:len(fis)] = fis
        tbl[0x40:0x40 + len(acmd)] = acmd
        for i, (a, n) in enumerate(prdt):
            tbl[0x80 + 16 * i:0x90 + 16 * i] = le32(a, 0, 0, (n - 1) | 1 << 31)
        p.ram(ctba, bytes(tbl))
    def h2d(c, lba=0, count=1, feat=0, dev=0x40):
        return bytes([0x27, 0x80, c, feat & 0xFF, lba & 0xFF, lba >> 8 & 0xFF, lba >> 16 & 0xFF, dev,
                      lba >> 24 & 0xFF, 0, 0, feat >> 8, count & 0xFF, count >> 8, 0, 0, 0, 0, 0, 0])
    for name, fis, prdt, extra_flags in (("identify", h2d(0xEC, count=0), [(0x20000, 512)], 0),
                                         ("read_dma_ext", h2d(0x25, 4, 2), [(0x20000, 512), (0x21000, 512)], 0),
                                         ("write_dma_ext", h2d(0x35, 8, 1), [(0x20000, 512)], 0x40),
                                         ("read_pio", h2d(0x24, 0, 3), [(0x20000, 1536)], 0),
                                         ("ncq_read", bytes([0x27, 0x80, 0x60, 2, 1, 0, 0, 0x40, 0, 0, 0, 0, 3 << 3, 0, 0, 0, 0, 0, 0, 0]), [(0x20000, 1024)], 0)):
        p = P()
        port(p, 0, 0x10000, 0x11000)
        cmd(p, 0x10000, 0x12000, fis, prdt, flags=5 | extra_flags)
        if name == "ncq_read":
            p.mw(0, 0x134, 4, 1 << 3)
        p.mw(0, 0x138, 4, 1).mr(0, 0x110, 4).mr(0, 0x120, 4).mr(0, 0x08, 4)
        out[name] = p
    for name, pkt in (("atapi_read10", bytes([0x28, 0, 0, 0, 0, 1, 0, 0, 2, 0, 0, 0])),
                      ("atapi_inquiry", bytes([0x12, 0, 0, 0, 36, 0, 0, 0, 0, 0, 0, 0])),
                      ("atapi_toc", bytes([0x43, 2, 0, 0, 0, 0, 0, 0, 64, 0, 0, 0])),
                      ("atapi_sense", bytes([0x03, 0, 0, 0, 18, 0, 0, 0, 0, 0, 0, 0]))):
        p = P()
        port(p, 1, 0x10400, 0x11400)
        cmd(p, 0x10400, 0x13000, h2d(0xA0, feat=1, dev=0), [(0x24000, 4096)], pkt, flags=5 | 0x20)
        p.mw(0, 0x100 + 0x80 + 0x38, 4, 1).mr(0, 0x100 + 0x80 + 0x10, 4)
        out[name] = p
    p = P()
    port(p, 0, 0x10000, 0x11000)
    p.mw(0, 0x12C, 4, 1).mw(0, 0x12C, 4, 0).mr(0, 0x128, 4).mr(0, 0x124, 4).mw(0, 0x04, 4, 1).mr(0, 0, 4)
    out["comreset_hba_reset"] = p
    return out


def seeds_ide():
    out = {}
    p = P().out(1, 6, 1, 0xE0).out(1, 2, 1, 2).out(1, 3, 1, 1).out(1, 4, 1, 0).out(1, 5, 1, 0).out(1, 7, 1, 0x20)
    p.inp(1, 7, 1).inp(1, 0, 2, 256).inp(1, 7, 1).inp(1, 0, 4, 128)
    out["pio_read"] = p
    p = P().out(1, 6, 1, 0xE0).out(1, 2, 1, 1).out(1, 3, 1, 5).out(1, 7, 1, 0x30)
    for i in range(128):
        p.out(1, 0, 4, 0x11223344 + i)
    p.inp(1, 7, 1)
    out["pio_write"] = p
    p = P().out(1, 7, 1, 0xEC).inp(1, 0, 2, 256)
    out["identify"] = p
    p = P().out(1, 6, 1, 0x40).out(1, 2, 1, 0).out(1, 2, 1, 2).out(1, 3, 1, 0).out(1, 3, 1, 4).out(1, 4, 1, 0).out(1, 4, 1, 0)
    p.out(1, 5, 1, 0).out(1, 5, 1, 0).out(1, 7, 1, 0x29)
    p.inp(1, 0, 2, 512)
    out["read_multiple_ext"] = p
    p = P().ram(0x30000, le32(0x40000, 512 | 0x8000 << 16))
    p.out(5, 4, 4, 0x30000).out(1, 6, 1, 0xE0).out(1, 2, 1, 1).out(1, 3, 1, 3).out(1, 7, 1, 0xC8).out(5, 0, 1, 0x09).inp(5, 2, 1).inp(1, 7, 1)
    out["dma_read"] = p
    p = P().ram(0x30000, le32(0x40000, 1024 | 0x8000 << 16))
    p.out(5, 4, 4, 0x30000).out(1, 6, 1, 0xE0).out(1, 2, 1, 2).out(1, 3, 1, 9).out(1, 7, 1, 0xCA).out(5, 0, 1, 0x01).inp(5, 2, 1)
    out["dma_write"] = p
    # ATAPI on the secondary channel: PACKET with READ(10), PIO
    pkt = bytes([0x28, 0, 0, 0, 0, 2, 0, 0, 1, 0, 0, 0])
    p = P().out(3, 6, 1, 0).out(3, 4, 1, 0x00).out(3, 5, 1, 0x08).out(3, 1, 1, 0).out(3, 7, 1, 0xA0)
    for i in range(6):
        p.out(3, 0, 2, pkt[2 * i] | pkt[2 * i + 1] << 8)
    p.inp(3, 7, 1).inp(3, 0, 2, 1024).inp(3, 2, 1)
    out["atapi_read_pio"] = p
    # ATAPI with DMA: INQUIRY and READ(10)
    for name, pkt in (("atapi_inquiry_dma", bytes([0x12, 0, 0, 0, 36, 0, 0, 0, 0, 0, 0, 0])),
                      ("atapi_read_dma", bytes([0x28, 0, 0, 0, 0, 3, 0, 0, 1, 0, 0, 0]))):
        p = P().ram(0x31000, le32(0x41000, 2048 | 0x8000 << 16)).out(5, 12, 4, 0x31000)
        p.out(3, 6, 1, 0).out(3, 1, 1, 1).out(3, 7, 1, 0xA0)
        for i in range(6):
            p.out(3, 0, 2, pkt[2 * i] | pkt[2 * i + 1] << 8)
        p.out(5, 8, 1, 0x09).inp(5, 10, 1).inp(3, 7, 1)
        out[name] = p
    p = P().out(3, 7, 1, 0xA1).inp(3, 0, 2, 256).out(2, 0, 1, 0x04).out(2, 0, 1, 0x00).inp(1, 1, 1).out(1, 7, 1, 0x90).inp(1, 7, 1)
    out["identify_packet_reset"] = p
    return out


def trb(param, status, ctrl):
    return le64(param) + le32(status, ctrl)


def seeds_xhci():
    out = {}
    def setup(p):
        R = 0
        p.mw(R, 0x40 + 0x30, 4, 0x10000).mw(R, 0x40 + 0x34, 4, 0)     # DCBAAP
        p.mw(R, 0x40 + 0x38, 4, 8)                                      # CONFIG: 8 slots
        p.mw(R, 0x40 + 0x18, 4, 0x14000 | 1).mw(R, 0x40 + 0x1C, 4, 0)  # CRCR
        p.ram(0x12000, le64(0x13000) + le32(16, 0))                     # ERST: one segment of 16
        p.mw(R, 0x1028, 4, 1).mw(R, 0x1038, 4, 0x13000).mw(R, 0x103C, 4, 0).mw(R, 0x1030, 4, 0x12000).mw(R, 0x1034, 4, 0)
        p.mw(R, 0x1020, 4, 2)                                           # IMAN: IE
        p.mw(R, 0x40, 4, 1 | 4)                                         # USBCMD: run, INTE
        p.mw(R, 0x440, 4, 0x200 | 0x10)                                 # PORTSC 1: reset
        return p
    # DCBAA: slot 1 -> output device context at 0x11000
    dcbaa = le64(0, 0x11000)
    # input context: control (drop 0, add A0 A1 A3), slot (port 1, 3 context entries), EP0, EP1 IN
    ictx = bytearray(0x200)
    ictx[0:8] = le32(0, 0xB)
    ictx[0x20:0x28] = le32(3 << 27, 1 << 16)
    ictx[0x40:0x50] = le32(0, (4 << 3) | (64 << 16), 0x16000 | 1, 0)          # EP0: control, MPS 64
    ictx[0x80:0x90] = le32(0, (7 << 3) | (8 << 16), 0x17000 | 1, 0)           # EP1 IN (DCI 3): interrupt IN
    cmds = trb(0, 0, 9 << 10 | 1) + trb(0x15000, 0, 11 << 10 | 1 << 24 | 1) + trb(0x15000, 0, 12 << 10 | 1 << 24 | 1) \
        + trb(0, 0, 23 << 10 | 1) + trb(0x14000, 0, 6 << 10 | 2 | 1)
    def setup_trb(req): return trb(int.from_bytes(req, "little"), 8, 2 << 10 | 1 << 6 | 1 | 3 << 16)
    ep0 = setup_trb(bytes([0x80, 6, 0, 1, 0, 0, 18, 0])) + trb(0x18000, 18, 3 << 10 | 1 << 16 | 1) + trb(0, 0, 4 << 10 | 1 << 5 | 1)
    ep0 += setup_trb(bytes([0x00, 9, 1, 0, 0, 0, 0, 0])) + trb(0, 0, 4 << 10 | 1 << 16 | 1 << 5 | 1)
    ep0 += setup_trb(bytes([0x81, 6, 0, 0x22, 0, 0, 0x40, 0])) + trb(0x18100, 64, 3 << 10 | 1 << 16 | 1) + trb(0, 0, 4 << 10 | 1 << 5 | 1)
    ep0 += setup_trb(bytes([0x80, 6, 2, 3, 9, 4, 0xFF, 0])) + trb(0x18200, 255, 3 << 10 | 1 << 16 | 1 | 1 << 2) + trb(0x18300, 0, 7 << 10 | 1 << 5 | 1) + trb(0, 0, 4 << 10 | 1 << 5 | 1)
    intr = trb(0x19000, 8, 1 << 10 | 1 << 5 | 1 << 2 | 1) * 4 + trb(0x17000, 0, 6 << 10 | 2 | 1)
    p = setup(P()).ram(0x10000, dcbaa).ram(0x15000, bytes(ictx)).ram(0x14000, cmds).ram(0x16000, ep0).ram(0x17000, intr)
    p.mw(0, 0x2000, 4, 0)                 # doorbell: commands
    p.mw(0, 0x2004, 4, 1)                 # slot 1, EP0
    p.mw(0, 0x2004, 4, 3)                 # slot 1, EP1 IN
    p.extra(0, struct.pack("<hhBb", 1000, 2000, 1, 0)).extra(1, bytes([0x1E, 0, 1])).extra(1, bytes([0x1E, 0, 0])).poll()
    p.mr(0, 0x1038, 4).mr(0, 0x440, 4).mr(0, 0x44, 4)
    out["enum_and_report"] = p
    # second port (keyboard), stop/reset endpoint, set TR dequeue, disable slot
    cmds2 = trb(0, 0, 9 << 10 | 1) + trb(0x15000, 0, 11 << 10 | 1 << 24 | 1 << 9 | 1) + trb(0, 0, 15 << 10 | 1 << 24 | 1 << 16 | 1) \
        + trb(0x16000 | 1, 0, 16 << 10 | 1 << 24 | 1 << 16 | 1) + trb(0, 0, 14 << 10 | 1 << 24 | 1 << 16 | 1) \
        + trb(0, 0, 17 << 10 | 1 << 24 | 1) + trb(0, 0, 13 << 10 | 1 << 24 | 1) + trb(0, 0, 10 << 10 | 1 << 24 | 1)
    ictx2 = bytearray(ictx)
    ictx2[0x20:0x28] = le32(3 << 27, 2 << 16)
    p = setup(P()).mw(0, 0x450, 4, 0x200 | 0x10).ram(0x10000, dcbaa).ram(0x15000, bytes(ictx2)).ram(0x14000, cmds2).mw(0, 0x2000, 4, 0)
    p.mw(0, 0x1038, 4, 0x13000 | 8).mw(0, 0x44, 4, 0x18).mw(0, 0x40, 4, 0).mw(0, 0x40, 4, 2)
    out["commands_misc"] = p
    return out


def seeds_fwcfg():
    out = {}
    p = P().out(1, 0, 2, 0).inp(1, 1, 1, 4).out(1, 0, 2, 1).inp(1, 1, 4).out(1, 0, 2, 0x19).inp(1, 1, 4, 20).inp(1, 4, 4).inp(1, 8, 4)
    out["ports"] = p
    desc = be32(0x19 << 16 | 8 | 2) + be32(256) + be32(0) + be32(0x21000)
    p = P().ram(0x20000, desc).out(1, 4, 4, 0).out(1, 8, 4, int.from_bytes(be32(0x20000), "little"))
    desc2 = be32(0x20 << 16 | 8 | 4) + be32(16) + be32(0) + be32(0) + be32(0x22 << 16 | 8 | 2) + be32(64) + be32(0) + be32(0x22000)
    p.ram(0x20100, desc2).out(1, 8, 4, int.from_bytes(be32(0x20100), "little")).out(1, 8, 4, int.from_bytes(be32(0x20110), "little"))
    out["dma"] = p
    return out


def tpm_cmd(p, cmd):
    cmd = bytes(cmd) + b"\0" * ((-len(cmd)) % 8)
    for i in range(0, len(cmd), 8):
        p.mw(0, 0x80 + i, 8, int.from_bytes(cmd[i:i + 8], "little"))
    p.mw(0, 0x4C, 4, 1).mr(0, 0x4C, 4)
    for i in range(0, 32, 8):
        p.mr(0, 0x80 + i, 8)
    return p


def seeds_tpm():
    out = {}
    startup = bytes.fromhex("80010000000c000001440000")
    getrand = bytes.fromhex("80010000000c0000017b0010")
    getcap = bytes.fromhex("8001000000160000017a000000060000010000000020")
    selftest = bytes.fromhex("80010000000b0000014301")
    p = P().mw(0, 0x08, 4, 1).mw(0, 0x40, 4, 1).mr(0, 0x44, 4).mr(0, 0x30, 8)
    for c in (startup, selftest, getrand, getcap):
        tpm_cmd(p, c)
    p.mw(0, 0x40, 4, 2).mw(0, 0x08, 4, 2).mr(0, 0x1000, 4)
    out["startup_getrandom"] = p
    out["regs"] = P().mr(0, 0, 4).mr(0, 0x1000, 4).mw(0, 0x50, 4, 1).mw(0, 0x54, 4, 1).mw(0, 0x48, 4, 1).mr(0, 0x58, 8).mr(0, 0x68, 4)
    return out


def bios_call(p, vec_index, ax=0, bx=0, cx=0, dx=0, si=0, di=0, bp=0, sp=0x7000, es=0, ds=0, ss=0):
    return p.extra(vec_index, struct.pack("<11H", ax, bx, cx, dx, si, di, bp, sp, es, ds, ss))


def seeds_bios():
    I10, I13, I15, I16, I1A, I08, I09, I74 = 2, 5, 6, 7, 9, 0, 1, 10
    out = {}
    p = P()
    bios_call(p, I13, ax=0x0201, bx=0x8000, cx=0x0001, dx=0x0080)      # CHS read, hd
    bios_call(p, I13, ax=0x0302, bx=0x8000, cx=0x0003, dx=0x0000)      # CHS write, floppy
    bios_call(p, I13, ax=0x0800, dx=0x0080).extra(I13, b"").tick(0)
    out["int13_chs"] = p
    p = P().ram(0x6000, bytes([0x10, 0, 2, 0]) + struct.pack("<HHQ", 0x8000, 0, 5))
    bios_call(p, I13, ax=0x4200, si=0x6000, dx=0x0080)
    bios_call(p, I13, ax=0x4300, si=0x6000, dx=0x0080)
    p.ram(0x6100, bytes([0x10, 0, 1, 0]) + struct.pack("<HHQ", 0x9000, 0, 3))
    bios_call(p, I13, ax=0x4200, si=0x6100, dx=0x00E0)
    p.ram(0x6200, struct.pack("<H", 0x1A))
    bios_call(p, I13, ax=0x4800, si=0x6200, dx=0x0080).extra(I13, struct.pack("<11H", 0x4100, 0x55AA, 0, 0x80, 0, 0, 0, 0x7000, 0, 0, 0))
    out["int13_ext"] = p
    p = P().ram(0x6000, b"Hello, BIOS")
    bios_call(p, I10, ax=0x1301, bx=0x0007, cx=11, dx=0x0505, bp=0x6000)
    bios_call(p, I10, ax=0x0E41).extra(I10, struct.pack("<11H", 0x0600, 0x0700, 0x0000, 0x184F, 0, 0, 0, 0x7000, 0, 0, 0))
    bios_call(p, I10, ax=0x1012, bx=0, cx=16, dx=0x6000)
    bios_call(p, I10, ax=0x1017, bx=0, cx=16, dx=0x6100)
    bios_call(p, I10, ax=0x0013).extra(I10, struct.pack("<11H", 0x0C05, 0, 10, 10, 0, 0, 0, 0x7000, 0, 0, 0))
    bios_call(p, I10, ax=0x0920, bx=0x1F, cx=100).extra(I10, struct.pack("<11H", 0x0300, 0, 0, 0, 0, 0, 0, 0x7000, 0, 0, 0))
    out["int10"] = p
    p = P()
    bios_call(p, I15, ax=0xE820, cx=24, dx=0x4150, bx=0, di=0x6000)
    p.b = p.b[:-22] + struct.pack("<11H", 0xE820, 0, 24, 0x4150, 0, 0x6000, 0, 0x7000, 0, 0, 0)
    bios_call(p, I15, ax=0xE801).extra(I15, struct.pack("<11H", 0x8800, 0, 0, 0, 0, 0, 0, 0x7000, 0, 0, 0))
    p.ram(0x6000, bytes(0x12) + struct.pack("<H", 0x9000) + bytes([0, 0, 0]) + bytes(3) + struct.pack("<H", 0xA000) + bytes(4))
    bios_call(p, I15, ax=0x8700, cx=0x100, si=0x6000)
    bios_call(p, I15, ax=0x8600, cx=0, dx=1000)
    bios_call(p, I15, ax=0xC207, bx=0x1234, es=0x2000).extra(I15, struct.pack("<11H", 0xC200, 0x0100, 0, 0, 0, 0, 0, 0x7000, 0, 0, 0))
    out["int15"] = p
    p = P()
    bios_call(p, I16, ax=0x0500, cx=0x1E61)
    bios_call(p, I16, ax=0x0100).extra(I16, struct.pack("<11H", 0, 0, 0, 0, 0, 0, 0, 0x7000, 0, 0, 0))
    bios_call(p, I1A, ax=0x0000).extra(I1A, struct.pack("<11H", 0x0200, 0, 0, 0, 0, 0, 0, 0x7000, 0, 0, 0))
    bios_call(p, I08, sp=0x7000).extra(I09, struct.pack("<11H", 0, 0, 0, 0, 0, 0, 0, 0x7000, 0, 0, 0))
    bios_call(p, I74)
    out["misc"] = p
    return out


def seeds_legacy():
    out = {}
    p = P()
    for port, vals in ((1, (0x11, 0x08, 0x04, 0x01, 0xF8)), (2, (0x11, 0x70, 0x02, 0x01, 0xEF))):
        p.out(port, 0, 1, vals[0])
        for v in vals[1:]:
            p.out(port, 1, 1, v)
    p.out(3, 3, 1, 0x34).out(3, 0, 1, 0x9C).out(3, 0, 1, 0x2E).tick(20000).poll().inp(1, 0, 1).out(1, 0, 1, 0x0B).inp(1, 0, 1).out(1, 0, 1, 0x20)
    p.out(3, 3, 1, 0xB6).out(3, 2, 1, 0x34).out(3, 2, 1, 0x12).out(4, 0, 1, 1).inp(4, 0, 1).out(3, 3, 1, 0x80).inp(3, 2, 1, 2)
    out["pic_pit"] = p
    p = P()
    for idx in (0, 2, 4, 6, 7, 8, 9, 0x0A, 0x0B, 0x0D, 0x10, 0x2E):
        p.out(5, 0, 1, idx).inp(5, 1, 1)
    p.out(5, 0, 1, 0x0A).out(5, 1, 1, 0x26).out(5, 0, 1, 0x0B).out(5, 1, 1, 0x72).tick(1500000).poll().out(5, 0, 1, 0x0C).inp(5, 1, 1)
    out["cmos_rtc"] = p
    p = P().out(7, 0, 1, 0x20).inp(6, 0, 1).out(7, 0, 1, 0x60).out(6, 0, 1, 0x47).out(7, 0, 1, 0xD4).out(6, 0, 1, 0xFF).inp(6, 0, 1, 3)
    p.out(6, 0, 1, 0xF2).inp(6, 0, 1, 3).out(6, 0, 1, 0xED).out(6, 0, 1, 0x07).inp(7, 0, 1).inp(6, 0, 1)
    p.extra(0, struct.pack("<H", 0x1E61)).extra(1, bytes([0x2A, 0, 1]) + struct.pack("<H", 0)).poll().inp(6, 0, 1, 4)
    p.extra(2, bytes([10, 0xF6, 1])).poll().extra(5, b"\0").out(7, 0, 1, 0xD1).out(6, 0, 1, 0xFF)
    out["i8042"] = p
    p = P().out(8, 3, 1, 0x80).out(8, 0, 1, 1).out(8, 1, 1, 0).out(8, 3, 1, 3).out(8, 1, 1, 3).out(8, 4, 1, 0x0B).out(8, 0, 1, 0x41)
    p.inp(8, 2, 1).extra(3, b"x").poll().inp(8, 5, 1).inp(8, 0, 1).out(8, 4, 1, 0x10).inp(8, 6, 1).out(8, 2, 1, 0x07).inp(8, 7, 1)
    out["uart"] = p
    p = P().out(9, 0, 1, 0x0C).out(9, 1, 1, 0x01).out(9, 0, 2, 0x200E).out(9, 0, 1, 0x0F).inp(9, 1, 1).inp(10, 0, 1)
    p.out(11, 8, 1, 0).out(11, 9, 1, 63).out(11, 9, 1, 0).out(11, 9, 1, 32).out(11, 7, 1, 0).inp(11, 9, 1, 3).out(11, 0, 1, 0x10).out(11, 0, 1, 0x41)
    p.out(11, 4, 1, 2).out(11, 5, 1, 0x0F).inp(11, 5, 1).out(11, 14, 1, 5).out(11, 15, 1, 0x40).inp(11, 15, 1)
    for reg, val in ((1, 1024), (2, 768), (3, 32), (4, 0x41)):
        p.out(12, 0, 2, reg).out(12, 1, 2, val)
    p.out(12, 0, 2, 4).inp(12, 1, 2).extra(4).mw(1, 0x500 + 2 * 8, 2, 16).mw(1, 0x500 + 2 * 1, 2, 800).mr(1, 0x500, 8).mr(1, 0x600, 8).mr(1, 0x400, 4).extra(4)
    out["vga"] = p
    p = P().pcir(0, 0, 4).pcir(1, 0, 4).pcir(2, 0x20, 4).pcir(4, 0x10, 4).pciw(4, 0x10, 4, 0xFFFFFFFF).pcir(4, 0x10, 4).pciw(4, 0x10, 4, 0xE0000000)
    p.pciw(3, 0x40, 4, 0xB001).pciw(3, 0x80, 1, 1).inp(13, 8, 4).out(13, 2, 2, 0x0120).out(13, 4, 2, 0x2001).inp(13, 0, 2).out(0, 1, 1, 0)
    p.pciw(1, 0x60, 4, 0x0B0A0B0A)
    out["pci_pm"] = p
    p = P().mw(0, 0, 4, 0x01).mr(0, 0x10, 4).mw(0, 0, 4, 0x12).mw(0, 0x10, 4, 0x8030).mw(0, 0, 4, 0x13).mw(0, 0x10, 4, 0)
    p.out(1, 1, 1, 0xFF).out(5, 0, 1, 0x0B).out(5, 1, 1, 0x40).tick(100000).poll().mw(0, 0, 4, 0x10).mw(0, 0x10, 4, 0x8040)
    out["ioapic"] = p
    return out


def vdi_image(typ=1, nblocks=4, bsize=1 << 12, extra=0, nalloc=2, mp=(0, 0xFFFFFFFF, 1, 0xFFFFFFFE),
              uuid=b"", modify=b"", link=b"", pmod=b""):
    h = bytearray(0x200)
    h[0x40:0x44] = le32(0xBEDA107F); h[0x44:0x48] = le32(0x00010001); h[0x4C:0x50] = le32(typ)
    h[0x48:0x4C] = le32(0x190 if uuid else 0)
    h[0x154:0x158] = le32(0x200); h[0x158:0x15C] = le32(0x400)
    h[0x170:0x178] = le64(nblocks * bsize)
    h[0x178:0x17C] = le32(bsize); h[0x17C:0x180] = le32(extra); h[0x180:0x184] = le32(nblocks); h[0x184:0x188] = le32(nalloc)
    for off, u in ((0x188, uuid), (0x198, modify), (0x1A8, link), (0x1B8, pmod)):
        h[off:off + len(u)] = u
    m = b"".join(le32(x) for x in mp)
    img = bytes(h) + m + bytes(0x200 - len(m)) + bytes(range(256)) * (nalloc * (bsize + extra) // 256)
    return img


def seeds_vdi():
    # cfg, then five files (u24 length + bytes): /vm/m.vbox /vm/a.vdi
    # /vm/Snapshots/b.vdi /vm/Snapshots/c.vdi /d.vdi; then operations
    # (tests/fuzz/fuzz_vdi.c)
    def pack(cfg, files, ops):
        files = list(files) + [b""] * (5 - len(files))
        out = bytes([cfg]) + b"".join(le32(len(f))[:3] + f for f in files)
        return out + b"".join(bytes([k]) + le32(off) + struct.pack("<H", n) for k, off, n in ops)
    ops = ((0, 0, 512), (0, 512 - 256, 1024), (1, 512, 512), (1, 1024 + 256, 256), (0, 0, 2048), (1, 1536, 512), (0, 0, 2048))
    big = ((0, 0, 512), (0, 4096 - 512, 1024), (1, 4096, 512), (1, 8192 + 512, 2048), (0, 4096, 4096), (1, 12288, 512))
    out = {}
    for name, img in (("dynamic", vdi_image()), ("fixed", vdi_image(typ=2, mp=(0, 1, 2, 3), nalloc=4)),
                      ("extra", vdi_image(extra=512))):
        out[name] = pack(0x20, (b"", img), big)
    U = [bytes([i] * 16) for i in range(1, 7)]    # uuids, modify uuids
    F, Z = 0xFFFFFFFF, 0xFFFFFFFE
    a = vdi_image(nblocks=4, bsize=512, nalloc=2, mp=(0, F, 1, Z), uuid=U[0], modify=U[1])
    b = vdi_image(typ=4, nblocks=4, bsize=512, nalloc=1, mp=(F, 0, Z, F), uuid=U[2], modify=U[3], link=U[0], pmod=U[1])
    c = vdi_image(typ=4, nblocks=4, bsize=512, nalloc=1, mp=(0, F, F, F), uuid=U[4], modify=U[5], link=U[2], pmod=U[3])

    def us(u):
        h = u.hex()
        h = h[6:8] + h[4:6] + h[2:4] + h[0:2] + h[10:12] + h[8:10] + h[14:16] + h[12:14] + h[16:]
        return "{%s-%s-%s-%s-%s}" % (h[0:8], h[8:12], h[12:16], h[16:20], h[20:32])

    def att(u):
        return '<StorageControllers><StorageController name="SATA"><AttachedDevice type="HardDisk" port="0">' \
               '<Image uuid="%s"/></AttachedDevice></StorageController></StorageControllers>' % us(u)
    vbox = ('<?xml version="1.0"?><!-- c --><VirtualBox><Machine uuid="%s" name="m"><MediaRegistry><HardDisks>'
            '<HardDisk uuid="%s" location="a.vdi" format="VDI"><HardDisk uuid="%s" location="Snapshots/b.vdi" format="VDI">'
            '<HardDisk uuid="%s" location="Snapshots\\c.vdi" format="VDI"/></HardDisk></HardDisk></HardDisks></MediaRegistry>'
            '<Snapshot uuid="%s" name="S">%s<Snapshots><Snapshot uuid="%s" name="T &amp; &#x55;">%s</Snapshot></Snapshots></Snapshot>'
            '%s</Machine></VirtualBox>' % (us(U[5]), us(U[0]), us(U[2]), us(U[4]), us(U[1]), att(U[0]), us(U[3]), att(U[2]), att(U[4]))).encode()
    files = (vbox, a, b, c)
    out["chain-vbox"] = pack(0x21, files, ops)
    out["chain-vbox-snapshot"] = pack(0x31, files, ops)
    out["chain-top"] = pack(0x20 | 2 << 1, files, ops)
    out["chain-base-has-children"] = pack(0x20, files, ops)
    out["chain-scan-only"] = pack(0x20 | 2 << 1, (b"",) + files[1:], ops)
    # a snapshot image whose parent is in the folder above its own
    out["chain-parent-above"] = pack(0x20, (b"", vdi_image(typ=4, nblocks=4, bsize=512, nalloc=1, mp=(0, F, F, F),
                                                           uuid=U[4], modify=U[5], link=U[0], pmod=U[1]), b"", b"",
                                            vdi_image(nblocks=4, bsize=512, nalloc=2, mp=(0, F, 1, Z), uuid=U[0], modify=U[1])), ops)
    return out


# ---------------------------------------------------------------- reproducers
# Inputs that trigger the bugs found by reading the code (SECURITY.md); each
# is run as  build/fuzz/fuzz_<target> tests/fuzz/repro/<target>-<name>.
def repros():
    out = {}
    # SEC: INT 13h AH=42h with a 64-bit flat buffer address that wraps chk():
    # 512 bytes of disk data are written 16 bytes before guest RAM.
    p = P().ram(0x6000, bytes([0x18, 0, 1, 0]) + struct.pack("<HHQQ", 0xFFFF, 0xFFFF, 0, 2**64 - 16))
    bios_call(p, 5, ax=0x4200, si=0x6000, dx=0x0080)
    out["bios-int13-flat-wrap"] = p
    # Same, AH=43h: 512 bytes from before guest RAM are written to the disk.
    p = P().ram(0x6000, bytes([0x18, 0, 1, 0]) + struct.pack("<HHQQ", 0xFFFF, 0xFFFF, 0, 2**64 - 16))
    bios_call(p, 5, ax=0x4300, si=0x6000, dx=0x0080)
    out["bios-int13-flat-wrap-write"] = p
    # SEC: fw_cfg DMA to an address that wraps fwcfg_gpa(): the file
    # directory (0x19) is written 16 bytes before guest RAM.
    desc = be32(0x19 << 16 | 8 | 2) + be32(256) + be32(0xFFFFFFFF) + be32(0xFFFFFFF0)
    p = P().ram(0x20000, desc).out(1, 4, 4, 0).out(1, 8, 4, int.from_bytes(be32(0x20000), "little"))
    out["fwcfg-dma-wrap"] = p
    # SEC: fw_cfg DMA descriptor itself at a wrapping address.
    p = P().out(1, 4, 4, int.from_bytes(be32(0xFFFFFFFF), "little")).out(1, 8, 4, int.from_bytes(be32(0xFFFFFFF8), "little"))
    out["fwcfg-dma-desc-wrap"] = p
    # SEC: IDE PIO write started on the master, then the empty slave
    # selected: the sector goes to disk_rw(NULL).
    p = P().out(1, 6, 1, 0xE0).out(1, 2, 1, 1).out(1, 3, 1, 0).out(1, 7, 1, 0x30).out(1, 6, 1, 0xF0)
    for i in range(128):
        p.out(1, 0, 4, i)
    out["ide-pio-write-empty-slave"] = p
    # SEC: IDE DMA read set up on the master, empty slave selected, bus
    # master started: bm_run() dereferences the slave's NULL disk.
    p = P().ram(0x30000, le32(0x40000, 512 | 0x8000 << 16))
    p.out(5, 4, 4, 0x30000).out(1, 6, 1, 0xE0).out(1, 2, 1, 1).out(1, 3, 1, 3).out(1, 7, 1, 0xC8).out(1, 6, 1, 0xF0).out(5, 0, 1, 0x09)
    out["ide-dma-empty-slave"] = p
    # review D16: DMA write set up on the master, then SRST (and, second,
    # EXECUTE DEVICE DIAGNOSTIC), then the bus master started: the dropped
    # command used to run. Runs clean either way; the check is in
    # tests/test_disk_guard.c.
    p = P().ram(0x30000, le32(0x40000, 512 | 0x8000 << 16))
    p.out(5, 4, 4, 0x30000).out(1, 6, 1, 0xE0).out(1, 2, 1, 1).out(1, 3, 1, 3).out(1, 7, 1, 0xCA)
    p.out(2, 0, 1, 0x04).out(2, 0, 1, 0x00).out(5, 0, 1, 0x01).inp(5, 2, 1).out(5, 0, 1, 0x00)
    p.out(1, 6, 1, 0xE0).out(1, 2, 1, 1).out(1, 3, 1, 4).out(1, 7, 1, 0xCA).out(1, 7, 1, 0x90).out(5, 0, 1, 0x01).inp(5, 2, 1)
    out["ide-dma-pending-reset"] = p
    # SEC: xHCI OUT endpoint whose ring is a normal TRB and a Link TRB back to
    # it: xhci_doorbell() never returns.
    dcbaa = le64(0, 0x11000)
    ictx = bytearray(0x200)
    ictx[0:8] = le32(0, 0x7)                                                 # add A0 A1 A2
    ictx[0x20:0x28] = le32(2 << 27, 1 << 16)
    ictx[0x40:0x50] = le32(0, (4 << 3) | (64 << 16), 0x16000 | 1, 0)
    ictx[0x60:0x70] = le32(0, (3 << 3) | (8 << 16), 0x1A000 | 1, 0)          # DCI 2: interrupt OUT
    cmds = trb(0, 0, 9 << 10 | 1) + trb(0x15000, 0, 11 << 10 | 1 << 24 | 1) + trb(0x15000, 0, 12 << 10 | 1 << 24 | 1)
    ring = trb(0x19000, 8, 1 << 10 | 1) + trb(0x1A000, 0, 6 << 10 | 1)        # normal, link back (no toggle)
    p = P()
    p.mw(0, 0x40 + 0x30, 4, 0x10000).mw(0, 0x40 + 0x34, 4, 0).mw(0, 0x40 + 0x38, 4, 8).mw(0, 0x40 + 0x18, 4, 0x14000 | 1).mw(0, 0x40 + 0x1C, 4, 0)
    p.mw(0, 0x40, 4, 1).mw(0, 0x440, 4, 0x200 | 0x10)
    p.ram(0x10000, dcbaa).ram(0x15000, bytes(ictx)).ram(0x14000, cmds).ram(0x1A000, ring)
    p.mw(0, 0x2000, 4, 0).mw(0, 0x2004, 4, 2)
    out["xhci-out-ring-loop"] = p
    # review D13: a slot whose DCBAA entry is 0; every command that touches
    # its device context (Configure, Evaluate, Reset/Stop EP, Set TR Dequeue,
    # Reset Device) and doorbells for it wrote at guest-physical 0. Runs
    # clean either way (that is guest memory); the check is tests/test_xhci.c.
    cmds = trb(0, 0, 9 << 10 | 1) + trb(0x15000, 0, 12 << 10 | 1 << 24 | 1) + trb(0x15000, 0, 13 << 10 | 1 << 24 | 1) \
        + trb(0, 0, 14 << 10 | 1 << 24 | 1 << 16 | 1) + trb(0, 0, 15 << 10 | 1 << 24 | 1 << 16 | 1) \
        + trb(0x16000 | 1, 0, 16 << 10 | 1 << 24 | 1 << 16 | 1) + trb(0, 0, 17 << 10 | 1 << 24 | 1)
    p = P(0, bytes([0xAA]) * 64)
    p.mw(0, 0x40 + 0x30, 4, 0x10000).mw(0, 0x40 + 0x34, 4, 0).mw(0, 0x40 + 0x38, 4, 8).mw(0, 0x40 + 0x18, 4, 0x14000 | 1).mw(0, 0x40 + 0x1C, 4, 0)
    p.ram(0x12000, le64(0x13000) + le32(16, 0))
    p.mw(0, 0x1028, 4, 1).mw(0, 0x1038, 4, 0x13000).mw(0, 0x103C, 4, 0).mw(0, 0x1030, 4, 0x12000).mw(0, 0x1034, 4, 0)
    p.mw(0, 0x40, 4, 1).ram(0x10000, le64(0, 0)).ram(0x15000, bytes([0xFF]) * 64).ram(0x14000, cmds)
    p.mw(0, 0x2000, 4, 0).mw(0, 0x2004, 4, 1).mw(0, 0x2004, 4, 2).mw(0, 0x2004, 4, 3)
    out["xhci-no-device-context"] = p
    return out


def seeds_control():
    """The control port (fuzz_control.c): u8 flags, then what a client sends.
    flags: bit 0 -usb, 1 the guest reads keys, 2 CPU 0 does not answer,
    3 two CPUs, 4 framebuffer on, 5 already authenticated, 6-7 chunk size;
    FFh the option parsers, FEh the serial line's token login."""
    tok = b"fuzz-token-1234\n"
    every = (b"help\ntext\nscreen\nscreen ppm\nkeys ab\\r\\x41\\e\nkey shift down\nkey f10\nkey shift up\n"
             b"mouse 10 20 1 -1\nreset\npause\nstat\nregs\nresume\nread b8000 64\nread 0x1000 0x10\n"
             b"debug stat,keys\ndebug\ndebug off\nresize 1920 1080\nresize 0x10 99999999999999999999\n"
             b"resize 1 2 3\ngdb\nquit\n")
    return {
        "auth-all": bytes([0x02]) + tok + every,
        "authed-all-usb-fb": bytes([0x3B]) + every,
        "bytewise": bytes([0x62]) + tok + b"keys hello\\r\nkey ctrl down\nkey c\nkey ctrl up\n",
        "wrong-token": bytes([0x00]) + b"nope\nhelp\n",
        "long-line": bytes([0x20]) + b"keys " + b"x" * 5000 + b"\nhelp\n",
        "stuck-cpu": bytes([0x2C]) + b"regs\nstat\npause\nresume\n",
        "options": bytes([0xFF]) + b"10.0.2.2:5555,token=abcdefgh\n",
        "options-pipe": bytes([0xFF]) + b"pipe:vm-1,token=abcdefgh\n",
        "serial-login": bytes([0xFE, 3]) + b"fuzz-token-1234\r\nls\n",
        "serial-login-wrong": bytes([0xFE, 1]) + b"fuzz-token-1235\n",
    }


def seeds_gdb():
    """The GDB stub (fuzz_gdb.c): u8 flags, then RSP from a logged-in client.
    flags: bits 0-1 paging (none, 32, PAE, 4-level; tables at 0x10000), 2 two
    CPUs, 3 RIP past INT3, 4 no capabilities, 5 5-level, 6-7 chunk size."""
    def pk(body):
        return b"$" + body + b"#%02x" % (sum(body) & 255)

    def rcmd(t):
        return pk(b"qRcmd," + t.hex().encode())
    q8 = lambda v: v.to_bytes(8, "little").hex().encode()
    # 4-level tables at 0x10000: va 0 -> 0x7000 (identity-ish for low memory)
    tables = (pk(b"M10000,8:" + q8(0x11003)) + pk(b"M11000,8:" + q8(0x12003)) +
              pk(b"M12000,8:" + q8(0x13003)) + pk(b"M13038,8:" + q8(0x7003)))
    session = (pk(b"qSupported:multiprocess+;swbreak+;hwbreak+") + pk(b"vMustReplyEmpty") +
               pk(b"QStartNoAckMode") + pk(b"qXfer:features:read:target.xml:0,ffb") + pk(b"?") +
               pk(b"qfThreadInfo") + pk(b"qsThreadInfo") + pk(b"qAttached") + pk(b"Hg0") + pk(b"g") +
               pk(b"m7c00,40") + pk(b"Z0,7c20,1") + pk(b"Z1,7c30,1") + pk(b"Z2,8000,4") + pk(b"Z4,8008,8") +
               pk(b"c") + pk(b"g") + b"\x03" + pk(b"vCont;s:1;c") + pk(b"p10") + pk(b"P0=0102030405060708") +
               pk(b"z0,7c20,1") + pk(b"D"))
    regs = pk(b"g") + pk(b"G" + b"00" * 608) + pk(b"G" + b"11" * 607) + pk(b"p41") + pk(b"P11=00020000")
    return {
        "session-real": bytes([0x04]) + session,
        "session-4level": bytes([0x07]) + rcmd(b"phys") + tables + rcmd(b"virt") + rcmd(b"v2p 7c00") + session,
        "session-5level-bytewise": bytes([0x67]) + session,
        "pae-after": bytes([0x8A]) + session,
        "regs": bytes([0x00]) + regs,
        "nocaps": bytes([0x10]) + pk(b"Z0,7c20,1") + pk(b"s") + pk(b"c") + b"\x03",
        "garbage": bytes([0x00]) + b"$m7c00,4#00$#$$$}}#zz-+-" + pk(b"m" + b"f" * 20 + b",1") + b"$" + b"x" * 17000 + b"#00",
        "bp-table": bytes([0x01]) + b"".join(pk(b"Z0,%x,1" % (0x7c00 + i)) for i in range(260)) + pk(b"c") + pk(b"k"),
    }


def seeds_pflash():
    """fuzz_pflash: u8 size selector, then 11-byte ops (kind, size, u32 offset, u40 value)."""
    def op(write, off, val, size=1, near=True):
        return struct.pack("<BBI", (1 if write else 0) | (2 if near else 0), size, off) + (val & (1 << 40) - 1).to_bytes(5, "little")
    detect = op(0, 100, 0) + op(1, 100, 0x50) + op(0, 100, 0) + op(1, 100, 0x70) + op(0, 100, 0) + op(1, 100, 0xFF)
    prog = b"".join(op(1, 200 + i, 0x10) + op(1, 200 + i, c) for i, c in enumerate(b"vars")) + op(0, 203, 0) + op(1, 203, 0xFF)
    erase = op(1, 4096 + 5, 0x20) + op(1, 4096 + 5, 0xD0) + op(0, 4096, 0) + op(1, 0, 0xFF)
    query = op(1, 0, 0x98) + b"".join(op(0, i, 0) for i in range(0x10, 0x36)) + op(1, 0, 0x90) + op(0, 0, 0, 2) + op(1, 0, 0xF0)
    edge = op(1, 0xFFFFFFF8, 0x10, 8, False) + op(1, 0xFFFFFFF8, 0x1122334455, 8, False) + op(0, 0xFFFFFFFF, 0, 8, False)
    return {"ovmf-detect": bytes([1]) + detect, "ovmf-write": bytes([31]) + detect + prog,
            "erase": bytes([2]) + erase, "query": bytes([0]) + query, "edges": bytes([63]) + edge + prog + erase}


def seeds_virtio_blk():
    """fuzz_virtio_blk.c: ops (u8 op % 10, then its fields; see its comment)."""
    def rq(t, sec, segs, joined=0, reduce=1, big_status=0):
        b = bytes([0, t]) + struct.pack("<Q", sec) + bytes([reduce, len(segs), joined])
        for ln, whole in segs:
            b += struct.pack("<H", ln) + bytes([1 if whole else 0])
        return b + bytes([big_status])
    def ranges(rs):
        b = bytes([2, len(rs)])
        for sec, cnt, fl in rs:
            b += struct.pack("<QI", sec, cnt) + bytes([fl, 1])
        return b
    rw = rq(1, 100, [(7, 1), (0, 1)]) + rq(0, 100, [(7, 1), (0, 1)]) + rq(0, 100, [(100, 0), (412, 0)])
    cmds = rq(3, 0, [(20, 0)]) + rq(2, 0, []) + rq(5, 0, [(0, 1)]) + rq(250, 0, [])
    disc = ranges([(16, 64, 0), (200, 8, 0)]) + rq(4, 0, [(32, 0)]) + ranges([(300, 16, 1)]) + rq(5, 0, [(16, 0)])
    full = bytes([8, 0]) + rq(1, 50, [(3, 1)]) + bytes([8, 2, 7]) + bytes([8, 1, 8, 3]) + rq(0, 50, [(3, 1)])
    edges = rq(0, (1 << 64) - 1, [(1, 1)], reduce=0) + rq(1, 16383, [(1, 1), (1, 1)]) + rq(0, 0, [(9, 0)], joined=1)
    return {"rw": rw, "cmds": cmds, "discard-wz": disc, "disk-full": full, "edges": edges,
            "reset-poll": rw + bytes([6]) + struct.pack("<I", 0x40002002) + rw + bytes([7, 9, 0, 0, 1])}


def seeds_nvme():
    """fuzz_nvme.c: ops (u8 op % 12, then its fields; see its comment)."""
    def io(q, opc, lba, nlb, shape=0, reduce=1, ns=0, c12=0, list_off=0, c10=0, c11=0):
        b = bytes([0, q - 1, opc, ns]) + struct.pack("<Q", lba) + bytes([reduce]) + struct.pack("<HI", nlb, c12)
        if opc == 4:   # Dataset Management (index 4 of the opcode list): CDW10 byte, CDW11
            b += bytes([c10]) + struct.pack("<I", c11)
        b += bytes([shape])
        if shape & 3 == 2:
            b += struct.pack("<H", list_off)
        elif shape & 3 == 3:
            b += struct.pack("<QQ", 0x400000, 0x120000)
        return b
    def adm(opc, c10, c11=0, c12=0, shape=0):
        return bytes([1, opc, 1]) + struct.pack("<III", c10, c11, c12) + bytes([shape])
    rw = io(1, 1, 100, 7) + io(1, 2, 100, 7) + io(1, 1, 2000, 255, shape=2) + io(1, 2, 2000, 255, shape=2, list_off=0xFF8) + \
        io(1, 1, 300, 15, shape=0x11) + io(2, 2, 300, 15, shape=0x51)
    admin = adm(5, 1) + adm(5, 0, 0, 0) + adm(5, 2, 0) + adm(7, 7, 0x00030003) + adm(8, 6) + adm(2, 2 | 127 << 16) + \
        adm(9, 0x0C) * 6 + adm(250, 0)
    cmds = io(1, 0, 0, 0) + io(1, 3, 500, 63) + io(1, 3, 600, 63, c12=1 << 25) + \
        bytes([2]) + struct.pack("<H", 0) + bytes([2]) + struct.pack("<QQ", 1024 << 32, 64) + \
        io(1, 4, 0, 0, shape=3, c10=1, c11=4)
    full = bytes([8, 0]) + io(1, 1, 50, 7) + bytes([8, 2, 7]) + bytes([8, 1, 8, 3]) + io(1, 2, 50, 7)
    edges = io(1, 2, (1 << 64) - 1, 7, reduce=0) + io(1, 1, 16383, 1) + io(1, 2, 0, 4096) + \
        bytes([9, 2]) + struct.pack("<I", 63) + bytes([9, 3]) + struct.pack("<I", 0xFFFFFFFF) + \
        bytes([3]) + struct.pack("<H", 0x14) + bytes([2]) + struct.pack("<Q", 0) + io(1, 2, 0, 7)
    snap = rw + bytes([10]) + struct.pack("<H", 40) + bytes([0xFF]) + bytes([10]) + struct.pack("<H", 3) + bytes([7]) + rw
    # shadow doorbells on, I/O through them, a hostile shadow tail, a full CQ 2, a snapshot, reset
    shadow = bytes([11, 0]) + rw + bytes([11, 1, 2]) + struct.pack("<I", 0xFFFF) + io(1, 2, 100, 7) + \
        io(2, 2, 10, 0) * 5 + bytes([11, 1, 5]) + struct.pack("<I", 1) + bytes([10]) + struct.pack("<H", 500) + bytes([1]) + \
        rw + bytes([6]) + rw
    return {"rw": rw, "admin": admin, "cmds": cmds, "disk-full": full, "edges": edges, "snapshot": snap, "shadow": shadow,
            "reset-poll": rw + bytes([6]) + rw + bytes([7, 5, 4, 1]) + struct.pack("<I", 0)}


def main():
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "corpus")
    sets = dict(legacy=seeds_legacy, ide=seeds_ide, ahci=seeds_ahci, e1000e=seeds_e1000e, net=seeds_net,
                xhci=seeds_xhci, fwcfg=seeds_fwcfg, tpm=seeds_tpm, bios=seeds_bios, vdi=seeds_vdi,
                control=seeds_control, gdb=seeds_gdb, pflash=seeds_pflash, virtio_blk=seeds_virtio_blk,
                nvme=seeds_nvme)
    if sys.argv[1:] == ["repro"]:
        d = os.path.join(os.path.dirname(os.path.abspath(__file__)), "repro")
        os.makedirs(d, exist_ok=True)
        for name, s in repros().items():
            with open(os.path.join(d, name), "wb") as f:
                f.write(bytes(s.b))
        print("repro: %d inputs" % len(os.listdir(d)))
        return
    want = sys.argv[1:] or list(sets)
    for t in want:
        d = os.path.join(root, t)
        os.makedirs(d, exist_ok=True)
        for name, s in sets[t]().items():
            data = s if isinstance(s, (bytes, bytearray)) else s.b
            with open(os.path.join(d, name), "wb") as f:
                f.write(bytes(data))
        print("%s: %d seeds" % (t, len(os.listdir(d))))


if __name__ == "__main__":
    main()
