#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A VNC viewer for tests/test_vnc_linux.sh (Python 3, standard library;
the password check uses the 'cryptography' package when it is there).

  test_vnc_linux.py VNCPORT CTLPORT TOKEN [PASSWORD]

Against a vslop running tests/bootdemo.img with -vnc and -control:
  1. RFB 3.8 handshake (None, or VNC authentication with PASSWORD)
  2. a full framebuffer update in raw, then in hextile, each compared pixel
     for pixel with the control port's "screen" (taken right after; the
     text cursor blinks, so a few tries are allowed)
  3. keys typed over VNC - keysyms, and with the QEMU extended key event,
     scan codes - echoed by the boot sector: "text" over the control port
     shows them
  4. an incremental update after the echo carries only the changed part
"""
import socket, struct, sys, time, zlib, os
sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..', 'tools'))
import vslop_ctl

VPORT, CPORT, TOKEN = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
PASSWORD = sys.argv[4] if len(sys.argv) > 4 else None

def fail(msg):
    print('FAIL: ' + msg)
    sys.exit(1)

class Viewer:
    def __init__(self, password=None):
        self.s = socket.create_connection(('127.0.0.1', VPORT), timeout=20)
        v = self.recv(12)
        if v != b'RFB 003.008\n': fail('server version %r' % v)
        self.s.sendall(b'RFB 003.008\n')
        n = self.recv(1)[0]
        types = self.recv(n)
        want = 2 if password else 1
        if list(types) != [want]: fail('security types %r' % types)
        self.s.sendall(bytes([want]))
        if password:
            chal = self.recv(16)
            key = bytes(int('{:08b}'.format(c)[::-1], 2) for c in password.encode().ljust(8, b'\0')[:8])
            from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
            e = Cipher(algorithms.TripleDES(key), modes.ECB()).encryptor()
            self.s.sendall(e.update(chal) + e.finalize())
        res = struct.unpack('>I', self.recv(4))[0]
        if res: fail('security result %d' % res)
        self.s.sendall(b'\x01')
        hdr = self.recv(24)
        self.w, self.h = struct.unpack('>HH', hdr[:4])
        self.recv(struct.unpack('>I', hdr[20:24])[0])
        self.fb = [0] * (self.w * self.h)

    def recv(self, n):
        b = b''
        while len(b) < n:
            k = self.s.recv(n - len(b))
            if not k: fail('VNC connection closed')
            b += k
        return b

    def encodings(self, *encs):
        self.s.sendall(struct.pack('>BxH', 2, len(encs)) + b''.join(struct.pack('>i', e) for e in encs))

    def request(self, incremental):
        self.s.sendall(struct.pack('>BBHHHH', 3, incremental, 0, 0, self.w, self.h))

    def px(self, b, i):
        return b[i] | b[i + 1] << 8 | b[i + 2] << 16

    def update(self):
        """reads one FramebufferUpdate; returns its rectangles"""
        t = self.recv(1)[0]
        if t != 0: fail('message type %d' % t)
        n = struct.unpack('>xH', self.recv(3))[0]
        rects = []
        for _ in range(n):
            x, y, w, h, e = struct.unpack('>HHHHi', self.recv(12))
            rects.append((x, y, w, h, e))
            if e == -223:
                self.w, self.h = w, h
                self.fb = [0] * (w * h)
            elif e == 0:
                d = self.recv(w * h * 4)
                for j in range(h):
                    for i in range(w):
                        self.fb[(y + j) * self.w + x + i] = self.px(d, (j * w + i) * 4)
            elif e == 5:
                for ty in range(y, y + h, 16):
                    for tx in range(x, x + w, 16):
                        tw, th = min(16, x + w - tx), min(16, y + h - ty)
                        f = self.recv(1)[0]
                        if f == 1:
                            d = self.recv(tw * th * 4)
                            for j in range(th):
                                for i in range(tw):
                                    self.fb[(ty + j) * self.w + tx + i] = self.px(d, (j * tw + i) * 4)
                        elif f == 2:
                            c = self.px(self.recv(4), 0)
                            for j in range(th):
                                for i in range(tw):
                                    self.fb[(ty + j) * self.w + tx + i] = c
                        else:
                            fail('hextile subencoding %d' % f)
            else:
                fail('encoding %d' % e)
        return rects

    def key(self, down, keysym):
        self.s.sendall(struct.pack('>BBxxI', 4, down, keysym))

    def qkey(self, down, keysym, code):
        self.s.sendall(struct.pack('>BBHII', 255, 0, down, keysym, code))

def png_pixels(data):
    i, idat, ihdr = 8, b'', None
    while i < len(data):
        n, = struct.unpack('>I', data[i:i + 4])
        t = data[i + 4:i + 8]
        if t == b'IHDR': ihdr = struct.unpack('>IIBBBBB', data[i + 8:i + 21])
        if t == b'IDAT': idat += data[i + 8:i + 8 + n]
        i += 12 + n
    w, h, depth, ctype = ihdr[:4]
    if depth != 8 or ctype not in (2, 6): fail('PNG type %r' % (ihdr,))
    bpp = 3 if ctype == 2 else 4
    raw = zlib.decompress(idat)
    stride = w * bpp
    out, prev, at = [], bytearray(stride), 0
    for _ in range(h):
        f = raw[at]; line = bytearray(raw[at + 1:at + 1 + stride]); at += 1 + stride
        for k in range(stride):
            a = line[k - bpp] if k >= bpp else 0
            b = prev[k]; c = prev[k - bpp] if k >= bpp else 0
            if f == 1: line[k] = (line[k] + a) & 255
            elif f == 2: line[k] = (line[k] + b) & 255
            elif f == 3: line[k] = (line[k] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c; pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[k] = (line[k] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        for k in range(0, stride, bpp):
            out.append(line[k] << 16 | line[k + 1] << 8 | line[k + 2])
        prev = line
    return w, h, out

ctl = vslop_ctl.Ctl('127.0.0.1:%d' % CPORT, TOKEN)
def screen():
    kind, _, data = ctl.cmd('screen')
    if kind != 'DATA': fail('control screen: %s' % kind)
    return png_pixels(data)
def text():
    return ctl.cmd('text')[1] if ctl.cmd('text')[0] != 'DATA' else ctl.cmd('text')[2].decode('latin-1')

# wait for the banner
for _ in range(100):
    if 'vslop test OK' in text(): break
    time.sleep(0.1)
else:
    fail('bootdemo banner never shown')

v = Viewer(PASSWORD)
print('connected: %dx%d%s' % (v.w, v.h, ', with the password' if PASSWORD else ''))
for name, encs in (('raw', (0, -223)), ('hextile', (5, 0, -223, -258))):
    v.encodings(*encs)
    for attempt in range(20):
        v.request(0)
        v.update()
        sw, sh, spx = screen()
        if (sw, sh) != (v.w, v.h): fail('sizes: VNC %dx%d, screen %dx%d' % (v.w, v.h, sw, sh))
        diff = sum(1 for a, b in zip(v.fb, spx) if a != b)
        if not diff: break
        time.sleep(0.13)
    else:
        fail('%s: the VNC picture differs from "screen" in %d pixels' % (name, diff))
    print('%s: the VNC picture equals "screen" (%dx%d, try %d)' % (name, v.w, v.h, attempt + 1))

# keys: keysyms (Shift from the viewer, as a viewer sends it), then scan codes
for ch in 'vn':
    v.key(1, ord(ch)); v.key(0, ord(ch))
v.key(1, 0xffe1); v.key(1, ord('C')); v.key(0, ord('C')); v.key(0, 0xffe1)
v.qkey(1, ord('q'), 0x10); v.qkey(0, ord('q'), 0x10)      # q by its scan code
v.key(1, ord('!')); v.key(0, ord('!'))                    # no Shift held: the 1 key's plain character
for _ in range(50):
    t = text()
    if 'vnCq1' in t: break
    time.sleep(0.1)
else:
    fail('keys typed over VNC not echoed; the screen says %r' % t[-200:])
print('keys over VNC reached the guest: "vnCq1"')

# an incremental update after the echo: only the changed rows
v.request(1)
rects = v.update()
area = sum(w * h for x, y, w, h, e in rects if e in (0, 5))
if not rects or area >= v.w * v.h: fail('incremental update: %r' % rects)
sw, sh, spx = screen()
print('incremental update: %d rectangle(s), %d of %d pixels' % (len(rects), area, v.w * v.h))
print('OK')
