#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Verifies the PIC (8259) and PIT (8254) state-machine logic in vslop.c's
legacy_devices_register() module by reimplementing it here and exercising it
with a mockable clock - the same model (see vslop_emu.py) used elsewhere in
this project to check Windows-only C logic from Linux. This caught a real
test-ordering bug on first write (not a logic bug, but still: run it, don't
just read it).

This only proves the state machine is internally consistent; it says
nothing about vslop.c actually compiling or running on Windows, and nothing
about the PIC/PIT being wired into real interrupt delivery (deliberately
not yet, see the comment above the Pic typedef in vslop.c).
"""


class Pic:
    def __init__(self):
        self.irr = self.isr = 0
        self.imr = 0xFF
        self.init = False
        self.icw_idx = 0
        self.icw_n = 0
        self.vector_base = 0
        self.read_isr = 0

    def inp(self, port):
        if port & 1:
            return self.imr
        return self.isr if self.read_isr else self.irr

    def out(self, port, val):
        if port & 1:
            if self.init:
                if self.icw_idx == 0:
                    self.vector_base = val & 0xF8
                self.icw_idx += 1
                if self.icw_idx >= self.icw_n:
                    self.init = False
                return
            self.imr = val
            return
        if val & 0x10:
            self.init = True
            self.icw_idx = 0
            self.icw_n = 1 + 1 + (val & 1)
            self.irr = self.isr = 0
            return
        if val & 0x08:
            if val & 2:
                self.read_isr = val & 1
            return
        if (val & 0xE0) == 0x60:
            self.isr &= ~(1 << (val & 7)) & 0xFF
        elif val & 0x20:
            for i in range(8):
                if self.isr & (1 << i):
                    self.isr &= ~(1 << i) & 0xFF
                    break


def test_pic():
    p = Pic()
    assert p.imr == 0xFF, "reset should be fully masked"
    p.out(0x20, 0x11)             # ICW1: IC4=1 -> expect ICW2,ICW3,ICW4 (3 more bytes)
    assert p.init and p.icw_n == 3
    p.out(0x21, 0x08)             # ICW2: vector base 0x08
    assert p.vector_base == 0x08
    p.out(0x21, 0x04)             # ICW3
    p.out(0x21, 0x01)             # ICW4
    assert not p.init, "init sequence should be done after ICW1+ICW2+ICW3+ICW4"
    p.out(0x21, 0xFE)             # OCW1: unmask IRQ0 only
    assert p.inp(0x21) == 0xFE

    p.isr = 0x01
    p.out(0x20, 0x20)             # non-specific EOI
    assert p.isr == 0x00, "non-specific EOI should clear the in-service bit"

    # ICW1 without ICW4 (IC4=0): expect ICW2+ICW3 only (2 bytes)
    p2 = Pic()
    p2.out(0xA0, 0x10)
    assert p2.icw_n == 2
    p2.out(0xA1, 0x70)
    p2.out(0xA1, 0x02)
    assert not p2.init
    print("PIC: all assertions passed")


class Counter:
    def __init__(self):
        self.reload = 0
        self.rl = 3
        self.mode = 0
        self.write_phase = 0
        self.write_lo = 0
        self.read_phase = 0
        self.latched = False
        self.latch_val = 0
        self.t0 = 0.0


class Pit:
    FREQ = 1193182.0

    def __init__(self, clock):
        self.clock = clock
        self.ctr = [Counter(), Counter(), Counter()]

    def count(self, c):
        reload = c.reload if c.reload else 65536
        ticks = int((self.clock() - c.t0) * self.FREQ)
        return reload - (ticks % reload)

    def inp(self, port):
        if port == 0x43:
            return 0xFF
        c = self.ctr[port - 0x40]
        v = c.latch_val if c.latched else self.count(c)
        if c.rl == 2:
            byte = (v >> 8) & 0xFF
        elif c.rl == 1:
            byte = v & 0xFF
        else:
            byte = (v >> 8) & 0xFF if c.read_phase else v & 0xFF
            c.read_phase ^= 1
        if c.rl != 3 or c.read_phase == 0:
            c.latched = False
        return byte

    def out(self, port, val):
        if port == 0x43:
            sel = val >> 6
            if sel == 3:
                return
            c = self.ctr[sel]
            rl = (val >> 4) & 3
            if rl == 0:
                if not c.latched:
                    c.latch_val = self.count(c)
                    c.latched = True
                    c.read_phase = 0
                return
            c.rl = rl
            c.mode = (val >> 1) & 7
            c.write_phase = 0
            c.read_phase = 0
            c.latched = False
            return
        c = self.ctr[port - 0x40]
        if c.rl == 2:
            c.reload = (val << 8) & 0xFFFF
        elif c.rl == 1:
            c.reload = val
        elif not c.write_phase:
            c.write_lo = val
            c.write_phase = 1
            return
        else:
            c.reload = ((val << 8) | c.write_lo) & 0xFFFF
            c.write_phase = 0
        c.t0 = self.clock()


def test_pit():
    t = [0.0]
    pit = Pit(lambda: t[0])

    # program counter 0, mode 3, rl=LSB-then-MSB, reload=1193 (~1ms period)
    pit.out(0x43, 0b00_11_011_0)   # SC=0, RL=11, M=011(3), BCD=0
    pit.out(0x40, 1193 & 0xFF)
    pit.out(0x40, (1193 >> 8) & 0xFF)

    t[0] = 0.0
    v0 = pit.count(pit.ctr[0])
    assert v0 == 1193, f"expected full reload right after programming, got {v0}"

    t[0] = 1193 / Pit.FREQ / 2   # halfway through one period
    vh = pit.count(pit.ctr[0])
    assert abs(vh - 1193 // 2) <= 1, f"expected ~half reload at the midpoint, got {vh}"

    t[0] = (1193 * 2.5) / Pit.FREQ   # 2.5 periods in
    vw = pit.count(pit.ctr[0])
    assert abs(vw - 1193 // 2) <= 1, f"expected periodic wraparound, got {vw}"

    # latch + two-byte read gives a consistent LSB/MSB pair even if time
    # passes between the two reads
    t[0] = 0.0
    pit.out(0x43, 0b00_00_000_0)   # latch command for counter 0
    t[0] = 100.0
    lo = pit.inp(0x40)
    t[0] = 200.0                   # more time passes, shouldn't matter: still latched
    hi = pit.inp(0x40)
    latched_val = lo | (hi << 8)
    assert latched_val == 1193, f"latched read should freeze the value, got {latched_val}"

    # after both halves are consumed, a fresh (unlatched) read is in range
    t[0] = 1193 / Pit.FREQ / 4
    lo2 = pit.inp(0x40)
    hi2 = pit.inp(0x40)
    fresh_val = lo2 | (hi2 << 8)
    assert 0 <= fresh_val <= 1193

    # reload == 0 means 65536
    t[0] = 0.0
    pit.out(0x43, 0b01_11_010_0)  # SC=1, RL=11, M=010(2)
    pit.out(0x41, 0)
    pit.out(0x41, 0)
    assert pit.count(pit.ctr[1]) == 65536
    print("PIT: all assertions passed")


if __name__ == "__main__":
    test_pic()
    test_pit()
