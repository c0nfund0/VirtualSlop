vmmin - minimal PC virtual machine for Windows

> **Disclaimer:** This project is fully created by a clanker (an AI coding agent) and has never been reviewed by a human. Use at your own risk.

A tiny hypervisor front end on the Windows Hypervisor Platform (WHP), the same
API QEMU uses on Windows. One C file, no dependencies besides the Windows SDK.

Status: first draft, never compiled or run on Windows. It was written in a
Linux sandbox and only syntax-checked against a stand-in header. Expect to fix
compile errors and bugs on first contact.

What works (by design)

• Built-in BIOS: INT 10h video, 11h/12h, 13h disk (CHS + LBA extensions),
15h (E820/E801/88h, A20, block move, PS/2 mouse C2), 16h keyboard,
18h/19h, 1Ah time, 08h timer tick (chains INT 1Ch)
• Hard disk image, floppy image, ISO with El Torito boot (no-emulation and
floppy-emulation)
• Window: 80x25 text (CP437) and VGA mode 13h (320x200x256, DAC palette)
• Keyboard through the BIOS buffer, mouse through INT 15h/C2

Not implemented

No PIC, PIT, i8042, CMOS, VGA registers, ATA, serial, LAPIC/IOAPIC, PCI, ACPI.
Real-mode programs that use only BIOS calls work. Anything that talks to
hardware ports directly, and all protected-mode OSes (Linux, Windows), do not
yet. Other graphics modes than 03h/13h are ignored. Unhandled MMIO stops the VM
with a message.

Build

Install the Windows SDK, then in an "x64 Native Tools" prompt: build.bat
(or MinGW-w64 gcc, which build.bat also tries).
Enable Windows Hypervisor Platform in "Turn Windows features on or off",
then reboot.

Run

vmmin -fda bootdemo.img                     (should print a message and echo keys)
vmmin -create disk.img 512                  (blank 512 MB image)
vmmin -hda disk.img -cdrom freedos.iso -boot dc
options: -m MB (default 32)  -boot order using a/c/d

F11 resets, F12 releases the mouse, click the window to capture it.

Roadmap to modern guests

1. Device modules via bus_add_port() (example: debug console on port 0xE9):
PIC+PIT, i8042, CMOS, VGA registers, ATA/ATAPI
2. MMIO + instruction decoding (WinHvEmulation), LAPIC/IOAPIC (WHP can emulate
the LAPIC)
3. Replace the built-in BIOS with a real firmware image (SeaBIOS, then OVMF for
UEFI), PCI bus, ACPI tables
4. virtio-blk / virtio-net, GPU framebuffer

Notes for whoever picks this up

• Core loop and exit handling: vcpu_thread, handle_io.
• BIOS calls are trapped by a stub per interrupt vector at F000:0100+n*8
(out 0xE0,al ; iret); the vector is derived from RIP. INT 16h blocks with an
in-guest sti; hlt; retry loop; keys and mouse wake it with injected vector 7Fh.
• Interrupt injection: inject() uses PendingInterruption plus an
interrupt-window notification. A "halt" exit does not tell us whether RIP is
before or after the HLT; there is a workaround in the Halt case.
• WHP register/enum names were written from memory; if the compiler complains
about one, check WinHvPlatformDefs.h.
