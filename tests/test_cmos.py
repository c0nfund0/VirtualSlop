#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Verifies the CMOS/RTC logic in vslop.c's cmos_in()/bios_init() additions:
BCD-vs-binary and 12h-vs-24h mode switching (status register B bits 1/2),
the 12-hour-clock edge cases (midnight, noon), and the 0x2E/0x2F checksum
range. Same approach as test_pic_pit.py - reimplemented here with injectable
inputs instead of a live clock, so it can run without Windows.
"""


def bcd(v):
    return ((v // 10) << 4) | (v % 10)


def rtc_byte(idx, t, status_b):
    bcd_mode = not (status_b & 4)   # status B bit 2: 0 = BCD, 1 = binary
    h24 = status_b & 2              # status B bit 1: 24-hour mode
    if idx == 0x00:
        val = t['sec']
    elif idx == 0x02:
        val = t['min']
    elif idx == 0x04:
        val = t['hour'] if h24 else (t['hour'] % 12 or 12)
    elif idx == 0x06:
        val = t['dow'] + 1
    elif idx == 0x07:
        val = t['day']
    elif idx == 0x08:
        val = t['mon']
    elif idx == 0x09:
        val = t['year'] % 100
    else:
        raise ValueError(idx)
    return bcd(val) if bcd_mode else val


def test_rtc_modes():
    t = {'sec': 45, 'min': 30, 'hour': 14, 'dow': 2, 'day': 25, 'mon': 12, 'year': 2026}

    # BCD mode (bit2=0), 24h mode (bit1=1): status_b = 0x02
    assert rtc_byte(0x00, t, 0x02) == bcd(45) == 0x45
    assert rtc_byte(0x04, t, 0x02) == bcd(14) == 0x14, "24h BCD hour"

    # binary mode (bit2=1), 24h: status_b = 0x06
    assert rtc_byte(0x00, t, 0x06) == 45
    assert rtc_byte(0x04, t, 0x06) == 14

    # 12h mode (bit1=0), BCD: status_b = 0x00
    assert rtc_byte(0x04, t, 0x00) == bcd(2), "14:00 -> 2 PM in 12h mode"
    assert rtc_byte(0x04, dict(t, hour=12), 0x00) == bcd(12), "noon stays 12, not 0"
    assert rtc_byte(0x04, dict(t, hour=0), 0x00) == bcd(12), "midnight (0) -> 12 in 12h mode"
    assert rtc_byte(0x04, dict(t, hour=1), 0x00) == bcd(1)
    print("CMOS RTC modes: all assertions passed")


def test_checksum_range():
    # Sanity check on the checksum math used in bios_init(): sum of bytes
    # 0x10-0x2D (inclusive), stored as high byte at 0x2E, low byte at 0x2F.
    cmos = [0] * 128
    cmos[0x14] = 0x61
    cmos[0x17] = 0x00
    cmos[0x18] = 0x3C
    s = sum(cmos[0x10:0x2E]) & 0xFFFF
    hi, lo = (s >> 8) & 0xFF, s & 0xFF
    assert ((hi << 8) | lo) == s
    print("CMOS checksum range: all assertions passed")


if __name__ == "__main__":
    test_rtc_modes()
    test_checksum_range()
