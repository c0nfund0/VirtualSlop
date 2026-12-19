#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the tones in a WAV file vslop's -audio wav:FILE wrote.

    python3 tests/hda_wav_check.py FILE HZ [HZ ...]

The file must be 48 kHz 16-bit stereo PCM. It is cut into 0.05 s windows;
windows that are not silent are grouped by their frequency (zero
crossings), since the WAV sink leaves out the silence between streams and
two tones may touch; groups shorter than 0.3 s are dropped and the rest
must be the expected tones, in order. In the middle of each
(away from its start and end) the frequency is measured twice - from zero
crossings and from the strongest bin of a DFT over 0.1 s - and must be
within 1 % of HZ; the RMS level must be in a sane range (the guest played
amplitude 8000 at 0 dB, so about 5600), left and right equal, and the sum
of the other bins small (a pure sine, not noise or a broken stream).
Prints one summary line; exit 1 on any failure. Standard library only.
"""
import math, struct, sys


def fail(msg):
    print("FAIL: " + msg)
    sys.exit(1)


def read_wav(path):
    d = open(path, "rb").read()
    if len(d) < 44 or d[:4] != b"RIFF" or d[8:16] != b"WAVEfmt ":
        fail("%s: not a WAV file" % path)
    fmt, ch, rate, _, align, bits = struct.unpack("<HHIIHH", d[20:36])
    if (fmt, ch, rate, bits) != (1, 2, 48000, 16):
        fail("format %d, %d channels, %d Hz, %d bits" % (fmt, ch, rate, bits))
    n = struct.unpack("<I", d[40:44])[0]
    if n > len(d) - 44:
        fail("header says %d data bytes, the file has %d" % (n, len(d) - 44))
    s = struct.unpack("<%dh" % (n // 2), d[44:44 + n // 4 * 4])
    return s[0::2], s[1::2]


def segments(left, quiet=200, win=2400):
    """(start, end) of the runs of loud windows with about one frequency."""
    out, cur = [], None
    for a in range(0, len(left) - win + 1, win):
        w = left[a:a + win]
        f = None
        if max(abs(v) for v in w) > quiet:
            f = sum(1 for i in range(1, win) if (w[i - 1] < 0) != (w[i] < 0)) / 2 / (win / 48000.0)
        if f is not None and cur and cur[1] == a and abs(f - cur[2]) <= cur[2] * 0.05:
            cur[1] = a + win
        else:
            if cur:
                out.append(cur)
            cur = [a, a + win, f] if f is not None else None
    if cur:
        out.append(cur)
    return [(s, e) for s, e, _ in out if e - s >= 14400]   # at least 0.3 s


def dft_peak(x, lo, hi, rate=48000):
    """Strongest frequency in [lo, hi] Hz (1 Hz steps) and its share of the
    energy in the 50-5000 Hz range (10 Hz steps)."""
    n = len(x)
    def power(f):
        w = 2 * math.pi * f / rate
        c = s = 0.0
        for k, v in enumerate(x):
            c += v * math.cos(w * k)
            s += v * math.sin(w * k)
        return c * c + s * s
    best = max(range(int(lo), int(hi) + 1), key=power)
    peak = power(best)
    total = sum(power(f) for f in range(50, 5001, 10)) + 1e-9
    near = sum(power(f) for f in range(50, 5001, 10) if abs(f - best) <= 20)
    return best, peak, near / total


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    left, right = read_wav(sys.argv[1])
    want = [float(h) for h in sys.argv[2:]]
    seg = segments(left)
    if len(seg) != len(want):
        fail("%d tones in the file (expected %d): %s" % (len(seg), len(want), seg))
    notes = []
    for (a, b), hz in zip(seg, want):
        m = (a + b) // 2
        x = left[m - 2400:m + 2400]                      # 0.1 s from the middle
        y = right[m - 2400:m + 2400]
        if x != y:
            fail("%g Hz: left and right differ" % hz)
        # zero crossings over the middle half of the tone
        q = left[a + (b - a) // 4:b - (b - a) // 4]   # (segments are whole windows: no edge effects inside)
        zc = sum(1 for i in range(1, len(q)) if (q[i - 1] < 0) != (q[i] < 0))
        fz = zc / 2 / (len(q) / 48000.0)
        f, _, share = dft_peak(x, hz * 0.9, hz * 1.1)
        rms = math.sqrt(sum(v * v for v in x) / len(x))
        if abs(fz - hz) > hz * 0.01 or abs(f - hz) > hz * 0.01:
            fail("%g Hz tone measured %.1f Hz (zero crossings), %d Hz (DFT)" % (hz, fz, f))
        if not 3000 <= rms <= 6500:
            fail("%g Hz tone: RMS %.0f (expected about 5657)" % (hz, rms))
        if share < 0.95:
            fail("%g Hz tone: only %.1f%% of the energy at the tone" % (hz, 100 * share))
        notes.append("%g Hz: %.1f Hz / %d Hz, RMS %.0f, %.1f s, %.1f%% pure" % (hz, fz, f, rms, (b - a) / 48000.0, 100 * share))
    print("WAV ok: " + "; ".join(notes))


if __name__ == "__main__":
    main()
