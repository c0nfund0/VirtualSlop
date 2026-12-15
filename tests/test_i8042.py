#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""
Verifies the i8042 controller state machine in vslop.c (i8042_in()/
i8042_out() in i8042_register()'s section): self-test responses, the
command-byte and output-port pending-write sequencing, enable/disable
bits, and the keyboard-vs-mouse ACK tagging via the 0xD4 prefix. Same
approach as test_pic_pit.py/test_cmos.py - reimplemented here so it can
run without Windows.

Caught a real bug on first write: the default output port value had bit 0
(the CPU reset line, active low) clear, which the controller's own logic
would read as "reset asserted" at every startup - backwards from a running
system. Fixed the constant, not the test.
"""


class I8042:
    def __init__(self):
        self.outbuf = 0
        self.obf = False
        self.obf_is_aux = False
        self.last_cmd = False
        self.pending = 0       # 0=none, 1=expect cmd-byte write, 2=expect output-port write
        self.next_is_aux = False
        self.cmdbyte = 0x45
        self.outport = 0x03    # bit0=1 (reset line NOT asserted), bit1=1 (A20 enabled)
        self.reset_triggered = False

    def queue(self, v, aux=False):
        self.outbuf = v
        self.obf = True
        self.obf_is_aux = aux

    def status(self):
        s = 0x14
        if self.obf:
            s |= 0x01
        if self.obf and self.obf_is_aux:
            s |= 0x20
        if self.last_cmd:
            s |= 0x08
        return s

    def inp(self, port):
        if port == 0x60:
            self.obf = False
            return self.outbuf
        return self.status()

    def out(self, port, val):
        if port == 0x60:
            self.last_cmd = False
            if self.pending == 1:
                self.cmdbyte = val
                self.pending = 0
                return
            if self.pending == 2:
                self.outport = val
                if not (val & 1):
                    self.reset_triggered = True
                self.pending = 0
                return
            aux = self.next_is_aux
            self.next_is_aux = False
            self.queue(0xFA, aux)
            return
        self.last_cmd = True
        self.next_is_aux = False
        if val == 0x20:
            self.queue(self.cmdbyte)
        elif val == 0x60:
            self.pending = 1
        elif val == 0xA7:
            self.cmdbyte |= 0x20
        elif val == 0xA8:
            self.cmdbyte &= ~0x20 & 0xFF
        elif val == 0xA9:
            self.queue(0x00)
        elif val == 0xAA:
            self.queue(0x55)
        elif val == 0xAB:
            self.queue(0x00)
        elif val == 0xAD:
            self.cmdbyte |= 0x10
        elif val == 0xAE:
            self.cmdbyte &= ~0x10 & 0xFF
        elif val == 0xD0:
            self.queue(self.outport)
        elif val == 0xD1:
            self.pending = 2
        elif val == 0xD4:
            self.next_is_aux = True


def test_self_test():
    c = I8042()
    c.out(0x64, 0xAA)
    assert c.status() & 1, "OBF should be set after self-test command"
    assert c.inp(0x60) == 0x55
    assert not (c.status() & 1), "OBF should clear after reading the response"


def test_command_byte_roundtrip():
    c = I8042()
    c.out(0x64, 0x20)             # read command byte
    assert c.inp(0x60) == 0x45    # default
    c.out(0x64, 0x60)             # write command byte...
    c.out(0x60, 0x61)             # ...new value
    c.out(0x64, 0x20)
    assert c.inp(0x60) == 0x61, "command byte should have been updated"


def test_enable_disable_bits():
    c = I8042()
    c.out(0x64, 0xAD)  # disable keyboard
    assert c.cmdbyte & 0x10
    c.out(0x64, 0xAE)  # enable keyboard
    assert not (c.cmdbyte & 0x10)
    c.out(0x64, 0xA7)  # disable mouse
    assert c.cmdbyte & 0x20
    c.out(0x64, 0xA8)  # enable mouse
    assert not (c.cmdbyte & 0x20)


def test_output_port_and_reset():
    c = I8042()
    c.out(0x64, 0xD0)
    assert c.inp(0x60) == 0x03, "default output port: A20 reported enabled, reset line not asserted"
    c.out(0x64, 0xD1)             # write output port...
    c.out(0x60, 0x03)             # ...bit0=1 (reset line not asserted): no reset
    assert not c.reset_triggered
    c.out(0x64, 0xD1)
    c.out(0x60, 0x00)             # bit0=0: reset line asserted -> triggers a machine reset
    assert c.reset_triggered


def test_keyboard_vs_mouse_ack():
    c = I8042()
    c.out(0x60, 0xF4)             # plain data write: keyboard command
    assert c.inp(0x60) == 0xFA
    assert not c.obf_is_aux

    c.out(0x64, 0xD4)             # prime: next data write targets the mouse
    c.out(0x60, 0xF4)
    assert c.status() & 0x20, "status bit5 should flag the pending byte as AUX (mouse)"
    assert c.inp(0x60) == 0xFA


if __name__ == "__main__":
    test_self_test()
    test_command_byte_roundtrip()
    test_enable_disable_bits()
    test_output_port_and_reset()
    test_keyboard_vs_mouse_ack()
    print("i8042: all assertions passed")
