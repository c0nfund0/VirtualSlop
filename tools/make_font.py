#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate src/dev/font_vga16.h, the 8x16 CP437 font text_fb_render() draws with.

Source: the "VGA" 8x16 console fonts of Debian/Ubuntu's console-setup
package (/usr/share/consolefonts/*-VGA16.psf.gz). console-setup builds them
from u_vga16.bdf, Copyright (c) 2000, 2001 Dmitry Bolkhovityanov, under an
MIT/X11-style permissive licence (quoted in the header this script writes
and in /usr/share/doc/console-setup/copyright.fonts.gz). That licence is
compatible with GPL-3.0-or-later. The Terminus-based files are skipped
(Terminus is under the OFL).

Each of the 256 CP437 characters is looked up by its Unicode code point in
the PSF files' Unicode tables, in this order of files: FullGreek-VGA16
(the only "full" VGA font with real double-line box drawing and the
triangle symbols; the smaller ones map those to single-line stand-ins),
then Lat15-VGA16 and Uni2-VGA16 (for a few accented letters FullGreek
lacks). U+25BA/U+25C4 (CP437 10h/11h) are not in any of them; U+25B6/U+25C0
(the same pointers, solid) stand in.

    python3 -I tools/make_font.py [FONTDIR] > src/dev/font_vga16.h
"""
import glob, gzip, os, struct, sys

DIR = sys.argv[1] if len(sys.argv) > 1 else '/usr/share/consolefonts'
ORDER = ['FullGreek-VGA16.psf.gz', 'Lat15-VGA16.psf.gz', 'Uni2-VGA16.psf.gz']
STANDIN = {0x25BA: 0x25B6, 0x25C4: 0x25C0}

CP437_LO = [0x0000, 0x263A, 0x263B, 0x2665, 0x2666, 0x2663, 0x2660, 0x2022, 0x25D8, 0x25CB,
            0x25D9, 0x2642, 0x2640, 0x266A, 0x266B, 0x263C, 0x25BA, 0x25C4, 0x2195, 0x203C,
            0x00B6, 0x00A7, 0x25AC, 0x21A8, 0x2191, 0x2193, 0x2192, 0x2190, 0x221F, 0x2194,
            0x25B2, 0x25BC]


def cp437(i):
    if i < 0x20: return CP437_LO[i]
    if i == 0x7F: return 0x2302
    if i < 0x80: return i
    return ord(bytes([i]).decode('cp437'))


def load(path):
    """(glyphs, {code point: glyph number}) of an 8x16 PSF1 or PSF2 font."""
    d = gzip.open(path).read()
    tab = {}
    if d[:2] == b'\x36\x04':
        mode, h = d[2], d[3]
        n = 512 if mode & 1 else 256
        assert h == 16, path
        gl = [d[4 + i * 16:4 + (i + 1) * 16] for i in range(n)]
        off, i = 4 + n * 16, 0
        if mode & 2:
            while off + 1 < len(d) and i < n:
                u, = struct.unpack_from('<H', d, off); off += 2
                if u == 0xFFFF: i += 1
                elif u != 0xFFFE: tab.setdefault(u, i)
        return gl, tab
    magic, ver, hs, flags, n, cb, h, w = struct.unpack_from('<8I', d, 0)
    assert magic == 0x864AB572 and h == 16 and w == 8 and cb == 16, path
    gl = [d[hs + i * cb:hs + (i + 1) * cb] for i in range(n)]
    s, j, i = d[hs + n * cb:], 0, 0
    if flags & 1:
        while j < len(s) and i < n:
            b = s[j]
            if b == 0xFF: i += 1; j += 1; continue
            if b == 0xFE: j += 1; continue
            k = 1 if b < 0x80 else 2 if b < 0xE0 else 3 if b < 0xF0 else 4
            tab.setdefault(ord(s[j:j + k].decode('utf-8')), i); j += k
    return gl, tab


fonts = [(f, *load(os.path.join(DIR, f))) for f in ORDER]
glyphs, origin = [], []
for c in range(256):
    u = cp437(c)
    for want in (u, STANDIN.get(u)):
        if want is None: continue
        hit = next(((f, gl[tab[want]]) for f, gl, tab in fonts if want in tab), None)
        if hit: break
    if c == 0:
        hit = ('blank', bytes(16))
    if not hit: sys.exit('no glyph for CP437 %02Xh (U+%04X)' % (c, u))
    origin.append(hit[0]); glyphs.append(hit[1])

LICENCE = '''Copyright (c) 2000, 2001 by Dmitry Bolkhovityanov.  All Rights Reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is fur-
nished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FIT-
NESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
XFREE86 PROJECT BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CON-
NECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

Except as contained in this notice, the name of Dmitry Bolkhovityanov
shall not be used in advertising or otherwise to promote the sale, use
or other dealings in this Software without prior written authorization
from the Dmitry Bolkhovityanov.'''

out = sys.stdout
out.write('/* SPDX-License-Identifier: GPL-3.0-or-later AND X11 */\n/*\n')
out.write(' * font_vga16.h - 8x16 bitmap font, CP437 order, for text_fb_render().\n')
out.write(' * GENERATED by tools/make_font.py; do not edit by hand.\n *\n')
out.write(' * Glyphs from the u_vga16 font by Dmitry Bolkhovityanov, as packaged in\n')
out.write(' * Debian/Ubuntu console-setup\'s VGA16 console fonts (%s).\n' % ', '.join(ORDER))
out.write(' * Its licence (MIT/X11 style, compatible with GPL-3.0-or-later):\n *\n')
for line in LICENCE.split('\n'):
    out.write((' * ' + line).rstrip() + '\n')
out.write(' */\n\n')
out.write('/* glyph c, row y (0 = top): bit 7 is the leftmost pixel */\n')
out.write('static const unsigned char font_vga16[256][16] = {\n')
for c in range(256):
    u = cp437(c)
    out.write('    { %s },  /* %02X U+%04X%s */\n' % (', '.join('0x%02X' % b for b in glyphs[c]), c, u,
              '' if origin[c] == ORDER[0] else ' ' + origin[c]))
out.write('};\n')
