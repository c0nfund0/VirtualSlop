#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Draw vslop's program icon: src/vslop.ico and the website's favicon.

An original design, drawn here from geometry (no third-party artwork): a
rounded tile with a blue-to-violet gradient, a light screen inside it, and
on the screen a bold "V" whose point drips one drop ("slop"). Small sizes
(16-24 px) leave out the screen's frame and the drop, so the V stays sharp.

Standard library only (zlib + struct); each pixel is the coverage of a
6x6 grid of samples, so the output is the same on every machine.

    python3 -I tools/make_icon.py            # writes src/vslop.ico, docs/assets/favicon.png,
                                             # docs/assets/vslop-icon.png (256 px)
    python3 -I tools/make_icon.py --boot-logo FILE.bmp   # the UEFI firmware's logo (tools/build_ovmf.sh)

The .ico holds 16, 20, 24, 32, 40, 48 and 64 px as 32-bit BMPs (alpha) and
256 px as a PNG, as Windows expects. vslop.rc and manager.rc use it as
icon resource 1 (Explorer shows the lowest-numbered icon).
"""
import math, os, struct, sys, zlib

SIZES = [16, 20, 24, 32, 40, 48, 64, 256]
SS = 6                      # samples per pixel per axis

def lerp(a, b, t): return tuple(a[i] + (b[i] - a[i]) * t for i in range(len(a)))

def rrect(x, y, x0, y0, x1, y1, r):
    """inside a rounded rectangle?"""
    cx = min(max(x, x0 + r), x1 - r); cy = min(max(y, y0 + r), y1 - r)
    return (x - cx) ** 2 + (y - cy) ** 2 <= r * r and x0 <= x <= x1 and y0 <= y <= y1

def seg_dist(px, py, ax, ay, bx, by):
    dx, dy = bx - ax, by - ay
    t = max(0.0, min(1.0, ((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy)))
    return math.hypot(px - ax - t * dx, py - ay - t * dy)

TILE_TOP = (0.20, 0.45, 0.95)    # blue
TILE_BOT = (0.45, 0.22, 0.80)    # violet
SCREEN = (0.95, 0.97, 1.00)
SCREEN_IN = (0.12, 0.16, 0.30)   # dark glass
VCOL = (0.25, 0.90, 0.75)        # teal-green V and drop

def sample(x, y, small):
    """colour (r,g,b,a) of the design at x, y in [0,1)"""
    if not rrect(x, y, 0.02, 0.02, 0.98, 0.98, 0.20):
        return (0, 0, 0, 0)
    col = lerp(TILE_TOP, TILE_BOT, (x + y) / 2)
    if small:
        # no frame: the V straight on the tile, thicker
        w = 0.105
        if seg_dist(x, y, 0.22, 0.24, 0.50, 0.78) < w or seg_dist(x, y, 0.78, 0.24, 0.50, 0.78) < w:
            return (1.0, 1.0, 1.0, 1.0)
        return col + (1.0,)
    # the screen: a light frame with dark glass inside
    if rrect(x, y, 0.13, 0.15, 0.87, 0.75, 0.07):
        col = SCREEN
        if rrect(x, y, 0.17, 0.19, 0.83, 0.71, 0.04):
            col = lerp(SCREEN_IN, (0.20, 0.26, 0.48), y)
    # the stand under the screen
    elif rrect(x, y, 0.40, 0.75, 0.60, 0.80, 0.0) or rrect(x, y, 0.30, 0.79, 0.70, 0.84, 0.02):
        col = SCREEN
    # the V on the glass
    w = 0.062
    if seg_dist(x, y, 0.30, 0.29, 0.50, 0.62) < w or seg_dist(x, y, 0.70, 0.29, 0.50, 0.62) < w:
        col = VCOL
    # the drop falling from the V's point, over the frame
    dy = y - 0.80
    if dy > -0.10:
        r = 0.055
        if (x - 0.50) ** 2 + (dy - 0.03) ** 2 < r * r:
            col = VCOL
        elif -0.10 < dy < 0.03 and abs(x - 0.50) < r * (dy + 0.10) / 0.13:
            col = VCOL
    return col + (1.0,)

def render(n):
    small = n <= 24
    px = []
    for j in range(n):
        row = []
        for i in range(n):
            acc = [0.0, 0.0, 0.0, 0.0]
            for sj in range(SS):
                for si in range(SS):
                    r, g, b, a = sample((i + (si + 0.5) / SS) / n, (j + (sj + 0.5) / SS) / n, small)
                    acc[0] += r * a; acc[1] += g * a; acc[2] += b * a; acc[3] += a
            a = acc[3] / (SS * SS)
            if a > 0:
                c = [min(255, round(acc[k] / acc[3] * 255)) for k in range(3)]
            else:
                c = [0, 0, 0]
            row.append((c[0], c[1], c[2], round(a * 255)))
        px.append(row)
    return px

def png(px):
    n = len(px)
    raw = b''.join(b'\0' + bytes(v for p in row for v in p) for row in px)
    def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xFFFFFFFF)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', n, n, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))

def bmp(px):
    """the icon's DIB: BITMAPINFOHEADER (height doubled), BGRA bottom-up, AND mask"""
    n = len(px)
    hdr = struct.pack('<IiiHHIIiiII', 40, n, 2 * n, 1, 32, 0, 0, 0, 0, 0, 0)
    xor = b''.join(bytes((p[2], p[1], p[0], p[3])) for row in reversed(px) for p in row)
    stride = ((n + 31) // 32) * 4
    mask = b''
    for row in reversed(px):
        bits = bytearray(stride)
        for i, p in enumerate(row):
            if p[3] == 0: bits[i // 8] |= 0x80 >> (i % 8)
        mask += bytes(bits)
    return hdr + xor + mask

def boot_logo(px):
    """a BMP file, 24 bits without alpha, on the black the firmware draws it on"""
    n = len(px)
    pad = bytes(-3 * n % 4)
    rows = b''.join(bytes(round(p[k] * p[3] / 255) for p in row for k in (2, 1, 0)) + pad for row in reversed(px))
    return (struct.pack('<2sIHHI', b'BM', 54 + len(rows), 0, 0, 54) +
            struct.pack('<IiiHHIIiiII', 40, n, n, 1, 24, 0, len(rows), 2835, 2835, 0, 0) + rows)

def ico(images):
    out = struct.pack('<HHH', 0, 1, len(images))
    off = 6 + 16 * len(images)
    body = b''
    for n, data in images:
        out += struct.pack('<BBBBHHII', n % 256, n % 256, 0, 0, 1, 32, len(data), off)
        off += len(data); body += data
    return out + body

def main():
    if len(sys.argv) == 3 and sys.argv[1] == '--boot-logo':
        with open(sys.argv[2], 'wb') as f: f.write(boot_logo(render(256)))
        return
    if len(sys.argv) != 1: sys.exit(__doc__)
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
    imgs, big = [], None
    for n in SIZES:
        px = render(n)
        imgs.append((n, png(px) if n == 256 else bmp(px)))
        if n == 256: big = px
        if n == 64: fav = px
    with open(os.path.join(root, 'src', 'vslop.ico'), 'wb') as f: f.write(ico(imgs))
    with open(os.path.join(root, 'docs', 'assets', 'favicon.png'), 'wb') as f: f.write(png(fav))
    with open(os.path.join(root, 'docs', 'assets', 'vslop-icon.png'), 'wb') as f: f.write(png(big))
    print('wrote src/vslop.ico (%s px), docs/assets/favicon.png, docs/assets/vslop-icon.png' % ', '.join(map(str, SIZES)))

if __name__ == '__main__':
    main()
