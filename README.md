vmmin - minimal PC virtual machine for Windows

> **Disclaimer:** This project is fully created by a clanker (an AI coding agent) and has never been reviewed by a human. Use at your own risk.

A tiny hypervisor front end on the Windows Hypervisor Platform (WHP), the same
API QEMU uses on Windows. Two C files (`vmmin.c` + `vmmin_core.h`), no
dependencies besides the Windows SDK.

Why: to replace VirtualBox on Windows. VirtualBox brings its own hypervisor,
which runs poorly once the Windows hypervisor is active, and keeping that off
is increasingly impractical (WSL2, Docker Desktop and Windows security
features all turn it on). vmmin is built on the Windows hypervisor instead, so
there is nothing to conflict with. It therefore requires the "Windows
Hypervisor Platform" feature and cannot run without it.

Status: early. On Windows it boots the test image and FreeDOS (one manual
session so far). The machine itself (BIOS, devices, boot logic in
`vmmin_core.h`) also builds for Linux/KVM as `vmmin_kvm`, where the same two
boot. Booting from hard disk or ISO, the mouse and graphics mode are not yet
demonstrated, and nothing newer than real-mode DOS can run.

Try it on Linux (needs access to /dev/kvm)

    make
    build/vmmin_kvm -fda bootdemo.img          (type keys; ESC halts the guest; Ctrl-] quits)

What works (by design)

• Built-in BIOS: INT 10h video, 11h/12h, 13h disk (CHS + LBA extensions),
15h (E820/E801/88h, A20, block move, PS/2 mouse C2), 16h keyboard,
18h/19h, 1Ah time, 08h timer tick (chains INT 1Ch)
• Hard disk image, floppy image, ISO with El Torito boot (no-emulation and
floppy-emulation)
• Window: 80x25 text (CP437) and VGA mode 13h (320x200x256, DAC palette)
• Keyboard through the BIOS buffer, mouse through INT 15h/C2

Benchmark

build/vslbench.img (built by `make` from bench/) is a bootable floppy that times CPU, memory, VM exits,
BIOS calls, text, video memory and disk, for comparing vmmin with VirtualBox
on the same machine. See bench/README.md.

Not implemented

PIC, PIT, port 61h, i8042, CMOS/RTC, and a 16550 UART (COM1) have been
drafted (register-level only - see ROADMAP.md Stage 2 and ARCHITECTURE.md),
but none of them deliver real interrupts yet, and i8042 doesn't deliver real
keystrokes either; the existing BIOS-driven paths still do the real work.
VGA registers, ATA/ATAPI, LAPIC/IOAPIC, PCI, ACPI remain fully unimplemented.
Real-mode programs that use only BIOS calls work. All protected-mode OSes
(Linux, Windows) do not yet. Other graphics modes than 03h/13h are ignored.
Unhandled MMIO stops the VM with a message.

None of this - old or new - has been confirmed to compile or run on a real
Windows/WHP machine. See "For whoever (or whichever agent) picks this up"
below before trusting any of it.

Build

Install the Windows SDK, then in an "x64 Native Tools" prompt: build.bat
(or MinGW-w64 gcc, which build.bat also tries).
Enable Windows Hypervisor Platform in "Turn Windows features on or off"
(or, in an Administrator PowerShell:
Enable-WindowsOptionalFeature -Online -FeatureName HypervisorPlatform -All),
then reboot. Without it vmmin stops at startup with "Windows Hypervisor
Platform is not available".

Run

vmmin -fda bootdemo.img                     (should print a message and echo keys)
vmmin -create disk.img 512                  (blank 512 MB image)
vmmin -hda disk.img -cdrom freedos.iso -boot dc
options: -m MB (default 32)  -boot order using a/c/d

F11 resets, F12 releases the mouse, click the window to capture it.

Roadmap to modern guests

See ROADMAP.md for the full, current, staged plan with acceptance tests and
drafted-vs-done status for each item - this section used to duplicate it in
short form, which just went stale; don't maintain two copies.

For whoever (or whichever agent) picks this up

Start with AGENTS.md, not this file - it's the actual entry point (working
rules, current state, full file index) and is kept current every session.
In short, in reading order:

1. AGENTS.md - working rules, current state, file index, and this repo's
   git/CI/deploy setup
2. ROADMAP.md - the staged plan; what's drafted, what's untouched
3. ARCHITECTURE.md - how the code is organized and known uncertainties
4. WHP_VERIFY.md - exact WHP API items to check first when you finally get
   a real compiler on this
5. QUESTIONS.md - open decisions that need a judgment call, not something
   derivable from the code

Specific code notes:
• Core loop and exit handling: vcpu_thread, handle_io.
• BIOS calls are trapped by a stub per interrupt vector at F000:0100+n*8
(out 0xE0,al ; iret); the vector is derived from RIP. INT 16h blocks with an
in-guest sti; hlt; retry loop; keys and mouse wake it with injected vector 7Fh.
• Interrupt injection: inject() uses PendingInterruption plus an
interrupt-window notification. A "halt" exit does not tell us whether RIP is
before or after the HLT; there is a workaround in the Halt case.
• WHP register/enum names were written from memory; if the compiler complains
about one, check WinHvPlatformDefs.h (and WHP_VERIFY.md first).
