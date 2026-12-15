#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Verifies the 16550 UART (COM1) register logic in vslop.c (com_in()/
com_out()): DLAB-dependent register addressing (offsets 0/1 mean DLL/DLM
when LCR bit 7 is set, RBR/IER otherwise), that LSR always reports the
transmitter ready/empty and never reports received data, and that SCR/MCR
are plain read/write registers. Same approach as the other test_*.py files -
reimplemented here so it can run without Windows. The actual "transmit to
stderr" side effect isn't meaningfully testable this way; this only checks
the register state machine around it.
"""


class Uart:
    def __init__(self):
        self.ier = self.lcr = self.mcr = self.scr = self.dll = self.dlm = 0
        self.tx_log = []

    def inp(self, off):
        if off == 0:
            return self.dll if (self.lcr & 0x80) else 0  # RBR: never has data
        if off == 1:
            return self.dlm if (self.lcr & 0x80) else self.ier
        if off == 2:
            return 0x01  # IIR: no interrupt pending, ever
        if off == 3:
            return self.lcr
        if off == 4:
            return self.mcr
        if off == 5:
            return 0x60  # LSR: THRE+TEMT always set, DR always clear
        if off == 6:
            return 0x00
        if off == 7:
            return self.scr
        raise ValueError(off)

    def out(self, off, val):
        if off == 0:
            if self.lcr & 0x80:
                self.dll = val
            else:
                self.tx_log.append(val)
            return
        if off == 1:
            if self.lcr & 0x80:
                self.dlm = val
            else:
                self.ier = val
            return
        if off == 2:
            return  # FCR: accepted, ignored
        if off == 3:
            self.lcr = val
            return
        if off == 4:
            self.mcr = val
            return
        if off in (5, 6):
            return  # read-only
        if off == 7:
            self.scr = val
            return


def test_dlab_switching():
    u = Uart()
    u.out(3, 0x03)           # LCR: 8N1, DLAB=0
    u.out(1, 0x0F)           # IER
    assert u.inp(1) == 0x0F
    u.out(3, 0x83)           # DLAB=1
    u.out(0, 0x01)           # DLL
    u.out(1, 0x00)           # DLM
    assert u.inp(0) == 0x01 and u.inp(1) == 0x00
    u.out(3, 0x03)           # DLAB=0 again
    assert u.inp(1) == 0x0F, "IER should be unaffected by the DLAB round-trip"


def test_tx_and_status():
    u = Uart()
    u.out(0, ord('H'))
    u.out(0, ord('i'))
    assert u.tx_log == [ord('H'), ord('i')]
    assert u.inp(5) == 0x60, "LSR should always report THRE+TEMT, never busy"
    assert u.inp(0) == 0, "RBR should never report received data"


def test_scr_and_mcr_echo():
    u = Uart()
    u.out(7, 0xAB)
    assert u.inp(7) == 0xAB
    u.out(4, 0x0B)
    assert u.inp(4) == 0x0B


if __name__ == "__main__":
    test_dlab_switching()
    test_tx_and_status()
    test_scr_and_mcr_echo()
    print("UART: all assertions passed")
