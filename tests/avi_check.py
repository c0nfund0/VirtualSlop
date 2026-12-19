#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""avi_check.py - an independent reader for the recorder's AVI files
(src/host/rec_avi.c): parses the RIFF structure itself (standard library
only) and checks it against the AVI 1.0 rules and against itself.

    avi_check.py FILE [--frames LO:HI] [--min-pictures N] [--size WxH]
                      [--fps N] [--audio] [--wav OUT] [--tone HZ:T0:T1]

Checked: RIFF/AVI sizes add up; hdrl's avih and each strl (strh + strf);
every movi chunk's id and size; idx1 has one entry per chunk, with the
right id, offset (from the 'movi' word) and size; avih's and strh's frame
counts = the '00dc' chunks; each non-empty video chunk is a whole JPEG
(SOI ... EOI, SOF0 with the stream's size); the sound stream's length =
its bytes / 4 and, with --audio, its duration = the video's within one
frame. --tone: a tone of HZ between T0 and T1 seconds (and near-silence
outside it), from zero crossings. --wav: the sound written out as a WAV.
Prints one summary line; exit 1 with the reason on the first failure.
"""
import struct
import sys


def fail(msg):
    print("FAIL: %s" % msg)
    sys.exit(1)


def chunks(d, start, end):
    i = start
    while i + 8 <= end:
        cid = d[i:i + 4]
        n, = struct.unpack('<I', d[i + 4:i + 8])
        if i + 8 + n > end:
            fail("chunk %r at %d runs past its list (%d > %d)" % (cid, i, i + 8 + n, end))
        yield cid, i, n
        i += 8 + n + (n & 1)
    if i != end and i != end + 1:
        fail("list ends at %d, chunks at %d" % (end, i))


def main():
    a = sys.argv[1:]
    if not a:
        print(__doc__)
        return 2
    path = a.pop(0)
    opt = {}
    while a:
        k = a.pop(0)
        if k == '--audio':
            opt['audio'] = True
        else:
            opt[k[2:]] = a.pop(0)
    d = open(path, 'rb').read()
    if d[:4] != b'RIFF' or d[8:12] != b'AVI ':
        fail("not a RIFF AVI file")
    rsize, = struct.unpack('<I', d[4:8])
    if rsize + 8 != len(d):
        fail("RIFF size %d + 8 != file size %d" % (rsize, len(d)))
    hdrl = movi = idx = None
    for cid, at, n in chunks(d, 12, len(d)):
        if cid == b'LIST' and d[at + 8:at + 12] == b'hdrl':
            hdrl = (at + 12, at + 8 + n)
        elif cid == b'LIST' and d[at + 8:at + 12] == b'movi':
            movi = (at + 8, at + 12, at + 8 + n)   # the 'movi' word, chunks start, end
        elif cid == b'idx1':
            idx = (at + 8, n)
    if not hdrl or not movi or not idx:
        fail("missing hdrl, movi or idx1")
    avih = None
    streams = []
    for cid, at, n in chunks(d, *hdrl):
        if cid == b'avih':
            avih = struct.unpack('<10I', d[at + 8:at + 48])
        elif cid == b'LIST' and d[at + 8:at + 12] == b'strl':
            strh = strf = None
            for c2, a2, n2 in chunks(d, at + 12, at + 8 + n):
                if c2 == b'strh':
                    strh = d[a2 + 8:a2 + 8 + n2]
                if c2 == b'strf':
                    strf = d[a2 + 8:a2 + 8 + n2]
            if not strh or not strf:
                fail("strl without strh/strf")
            streams.append((strh, strf))
    if not avih or not streams:
        fail("no avih or no streams")
    usec, _, _, flags, total, _, nstreams, _, w, h = avih
    if nstreams != len(streams):
        fail("avih says %d streams, %d strl" % (nstreams, len(streams)))
    vh, vf = streams[0]
    if vh[0:4] != b'vids' or vh[4:8] != b'MJPG' or vf[16:20] != b'MJPG':
        fail("stream 0 is not MJPEG video")
    scale, rate, _, vlen = struct.unpack('<4I', vh[20:36])
    bw, bh = struct.unpack('<ii', vf[4:12])
    if (bw, bh) != (w, h):
        fail("BITMAPINFOHEADER %dx%d != avih %dx%d" % (bw, bh, w, h))
    fps = rate / scale
    au = None
    if len(streams) > 1:
        ah, af = streams[1]
        if ah[0:4] != b'auds':
            fail("stream 1 is not sound")
        ascale, arate, _, alen = struct.unpack('<4I', ah[20:36])
        tag, ch, sr, abps, align, bits = struct.unpack('<HHIIHH', af[:16])
        if (tag, ch, sr, align, bits) != (1, 2, 48000, 4, 16) or arate // ascale != 48000:
            fail("sound format %r" % ((tag, ch, sr, align, bits, ascale, arate),))
        au = alen
    # movi's chunks and the index
    entries = []
    vframes = pictures = abytes = 0
    jpegs = set()
    pcm = bytearray()
    for cid, at, n in chunks(d, movi[1], movi[2]):
        entries.append((cid, at - movi[0], n))
        if cid == b'00dc':
            vframes += 1
            if n:
                j = d[at + 8:at + 8 + n]
                if j[:2] != b'\xff\xd8' or j[-2:] != b'\xff\xd9':
                    fail("video chunk %d is not a whole JPEG" % vframes)
                k = j.find(b'\xff\xc0')
                if k < 0:
                    fail("JPEG without SOF0")
                jh, jw = struct.unpack('>HH', j[k + 5:k + 9])
                if (jw, jh) != (w, h):
                    fail("JPEG %dx%d in a %dx%d stream" % (jw, jh, w, h))
                pictures += 1
                jpegs.add(hash(j))
        elif cid == b'01wb':
            abytes += n
            if 'wav' in opt or 'tone' in opt:
                pcm += d[at + 8:at + 8 + n]
        else:
            fail("unexpected chunk %r in movi" % cid)
    io, il = idx
    if il != 16 * len(entries):
        fail("idx1 has %d entries, movi %d chunks" % (il // 16, len(entries)))
    for k, (cid, off, n) in enumerate(entries):
        e = struct.unpack('<4sIII', d[io + 16 * k:io + 16 * k + 16])
        if e[0] != cid or e[2] != off or e[3] != n:
            fail("idx1 entry %d %r != chunk %r" % (k, e, (cid, off, n)))
    if total != vframes or vlen != vframes:
        fail("frame counts: avih %d, strh %d, chunks %d" % (total, vlen, vframes))
    if au is not None and au * 4 != abytes:
        fail("sound length %d frames, %d bytes" % (au, abytes))
    vdur = vframes / fps
    adur = abytes / 4 / 48000 if au is not None else None
    if 'frames' in opt:
        lo, hi = (int(x) for x in opt['frames'].split(':'))
        if not lo <= vframes <= hi:
            fail("%d frames, wanted %d..%d" % (vframes, lo, hi))
    if 'min-pictures' in opt and len(jpegs) < int(opt['min-pictures']):
        fail("%d different pictures, wanted at least %s" % (len(jpegs), opt['min-pictures']))
    if 'size' in opt and opt['size'] != "%dx%d" % (w, h):
        fail("size %dx%d, wanted %s" % (w, h, opt['size']))
    if 'fps' in opt and abs(fps - float(opt['fps'])) > 1e-6:
        fail("fps %g, wanted %s" % (fps, opt['fps']))
    if opt.get('audio'):
        if adur is None:
            fail("no sound stream")
        if abs(adur - vdur) > 1.0 / fps + 1e-6:
            fail("sound %.3f s, picture %.3f s: out of step" % (adur, vdur))
    tone = ""
    if 'tone' in opt:
        hz, t0, t1 = (float(x) for x in opt['tone'].split(':'))
        left = struct.unpack('<%dh' % (len(pcm) // 4 * 2), bytes(pcm[:len(pcm) // 4 * 4]))[0::2]

        def stats(a, b):
            s = left[int(a * 48000):int(b * 48000)]
            if not s:
                return 0, 0
            zc = sum(1 for i in range(1, len(s)) if (s[i - 1] < 0) != (s[i] < 0))
            return zc / 2 / (len(s) / 48000), max(abs(x) for x in s)
        f_in, peak_in = stats(t0 + 0.1, t1 - 0.1)
        _, peak_before = stats(0, max(0, t0 - 0.15))
        _, peak_after = stats(t1 + 0.15, adur)
        if abs(f_in - hz) > hz * 0.02 or peak_in < 1000:
            fail("tone between %.2f and %.2f s: %.1f Hz, peak %d" % (t0, t1, f_in, peak_in))
        if peak_before > 100 or peak_after > 100:
            fail("sound outside the tone: peak %d before, %d after" % (peak_before, peak_after))
        # where it starts: the first loud sample
        first = next(i for i, x in enumerate(left) if abs(x) > 1000) / 48000
        if abs(first - t0) > 0.15:
            fail("the tone starts at %.3f s, played at %.3f s" % (first, t0))
        tone = ", %.0f Hz tone from %.3f s (played at %.3f s)" % (f_in, first, t0)
    if 'wav' in opt:
        with open(opt['wav'], 'wb') as f:
            f.write(b'RIFF' + struct.pack('<I', 36 + len(pcm)) + b'WAVEfmt ' +
                    struct.pack('<IHHIIHH', 16, 1, 2, 48000, 192000, 4, 16) + b'data' + struct.pack('<I', len(pcm)) + pcm)
    snd = ", sound %.3f s" % adur if adur is not None else ", no sound"
    print("%dx%d at %g fps: %d frames (%.3f s), %d JPEG pictures (%d different)%s%s, %d bytes, index ok" %
          (w, h, fps, vframes, vdur, pictures, len(jpegs), snd, tone, len(d)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
