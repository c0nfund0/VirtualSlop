# Architecture

## Source layout
The machine - everything described below except "Overview", the
hypervisor calls, and "Display and input" - is one module per `.c`/`.h`
pair under `src/core/`, `src/bios/`, `src/dev/`, `src/net/`, `src/disk/`
and `src/ctl/` (docs/CODING.md 1.3a), and makes no host or hypervisor
calls. A platform layer links it and supplies those: `src/vslop.c` with
`src/host/host_win.c` and `host_fs_win.c` (WHP + Win32, described in this
document) or `src/vslop_kvm.c` with `src/host/host_posix.c` and
`host_fs_posix.c` (KVM + a terminal). The contract is `src/plat.h` (the
lock and types) and the prototypes under "platform contract" in
`src/core/base.h`, plus `host_listen()` and the like in
`src/ctl/control.h`, `hfs_*()` in `src/dev/dev_virtiofs.h` and
`gdb_plat_*()` in `src/ctl/gdbstub.h`.

## Overview (Windows platform, `src/vslop.c`)
One process, four threads:
- **main**: Win32 window, message loop, rendering, keyboard and mouse input
- **vcpu_thread**: runs `WHvRunVirtualProcessor` in a loop and handles exits
- **timer_thread**: ~18.2 Hz tick (injects INT 08h) and ~100 Hz mouse packet flush

Shared state is protected by one `CRITICAL_SECTION` (`g_lock`). Other threads wake the
vCPU with `kick()` (set an event and call `WHvCancelRunVirtualProcessor`).

## Guest memory
One RAM block (`-m MB`, default 32; no upper limit beyond the host's)
allocated with `VirtualAlloc` (`mmap` on Linux) and mapped in two parts, as
on a PC: up to 3 GB from guest physical 0, the rest from 4 GB up
(`ram_size`/`ram_high` in the core); the gap below 4 GB is for devices (I/O
APIC, local APIC, later PCI memory). The BIOS memory map (INT 15h E820), the
Linux boot memory map and the CMOS memory bytes all report both parts. VGA
memory (A0000, B8000) is plain RAM that the window reads directly. There is
no ROM; the BIOS lives in RAM at F000:0000. Any other access outside RAM goes
to the memory-mapped device bus.

## Built-in BIOS (high-level emulation)
- Every interrupt vector 0-255 points to a stub at F000:(0100 + n*8):
  `out 0E0h,al ; iret ; sti ; hlt ; jmp back`.
- The `out` causes an I/O exit. `handle_io` derives the vector from RIP, loads the
  registers, calls `bios_call`, writes the registers back. The guest's own `iret`
  returns to the caller, so handlers edit the FLAGS image on the stack
  (`CF_SET`/`CF_CLR`/`ZF`).
- Implemented: INT 08h (tick, chains 1Ch), 10h (video), 11h, 12h, 13h (CHS, LBA
  extensions 41-48h, El Torito 4Bh), 15h (E820, E801, 88h, 24h, 86h, 87h, C2 mouse),
  16h (keyboard), 18h, 19h (reset), 1Ah (time), 74h (mouse callback).
- INT 16h with no key returns "block": RIP is set to the stub's `sti; hlt; retry`
  loop. The next keyboard interrupt (IRQ1) wakes it.
- Booting is done by the host (`do_boot`): load sector 0 to 7C00, or the El Torito
  image, set registers, start. There is no POST.

## Interrupts
One path for every guest. Devices raise interrupt lines with `pic_set_irq()`;
`inject()` delivers whatever the 8259 PIC pair has pending, at the vector the
guest programmed, when the CPU can take it (IF=1, no interrupt shadow, nothing
already pending), and otherwise asks the hypervisor for an exit as soon as it
can. The built-in BIOS programs the PICs (08h and 70h) and the PIT (18.2 Hz)
the way a PC BIOS does, and its own handlers send EOI: INT 08h (timer), INT
09h (keyboard), INT 74h (mouse). An operating system reprograms them as it
likes.

With a local APIC (KVM today; `-noapic` turns it off; WHP not yet), the
hypervisor emulates the local APIC and vslop adds an I/O APIC
(`src/dev/dev_ioapic.c`, 24 inputs at FEC00000h). Every PIC line also drives the
I/O APIC input of the same number (the timer, IRQ0, drives input 2). The PIC
still reaches the CPU through the local APIC's LINT0 in "virtual wire" mode,
so DOS sees no difference; an OS that switches to the I/O APIC masks the PIC.
The I/O APIC sends each interrupt to the platform as an APIC message
(`hv_msi_pin()`: on KVM a GSI routed as an MSI); for level-triggered inputs
the platform reports the guest's end-of-interrupt back (`ioapic_eoi()`).
Guests find the I/O APIC through ACPI (`src/dev/dev_acpi.c`: RSDP, RSDT/XSDT,
MADT, written at every reset) or an MP table, for kernels built with MP-table
support.

Several CPUs (`-smp N`, KVM only so far, needs the APIC): CPU 0 runs on the
main thread as before and is the only one that runs BIOS code and takes the
PIC's interrupts; each other CPU has its own thread that runs the guest and
passes its port and memory accesses to the devices. One recursive lock
(`LOCK()`) guards all device state: CPU 0 holds it except while inside the
hypervisor, the other threads take it per exit.

Everything that touches devices runs on the vCPU thread (with several CPUs:
under the device lock). `machine_poll()`,
called before every guest entry, lets the PIT raise IRQ0 when its programmed
time has come, the UART update IRQ4, the keyboard controller take the next
waiting byte, and the mouse raise IRQ12. Other threads (the window, the
terminal) only put input into a queue and `kick()` the vCPU. The platform
must also make the vCPU loop run when `pit_irq_at` passes: KVM arms a
one-shot timer for it, Windows' timer thread cancels the run.

Known uncertainty on WHP: a Halt exit may report RIP at or after the HLT. The
halt handler looks at the instruction RIP points to, through the guest's page
tables if paging is on. See WHP_VERIFY.md.

## Keyboard
Keys travel as on a PC. The platform hands BIOS key words (scan code << 8 |
ASCII) to `kbd_push()`; the keyboard controller turns each into a make and a
break code (scan code set 1), delivers them one at a time through port 60h and
IRQ1. The BIOS's INT 09h handler reads the make code and puts the key word
into the BIOS keyboard buffer, so DOS gets exact characters while a program
that hooks INT 09h, or Linux's keyboard driver, sees real scan codes.

## Direct Linux boot
`-kernel` bypasses the BIOS entirely. `linux_boot()` copies the kernel's
protected-mode part to 1 MB and the initrd to the top of RAM, fills in the
"zero page" (the kernel's own setup header, command line pointer, initrd
location, memory map), and asks the platform for a vCPU in flat 32-bit
protected mode (`cpu_enter_pm32()`), which is where the Linux boot protocol
says to start. The kernel switches itself to 64-bit mode from there. The
console is COM1; the platform connects it to its terminal.

The guest must not be told about hardware that is not there, so both
platforms hide the local APIC and the host hypervisor's own guest interface
(KVM's, Hyper-V's) in CPUID, for every guest.

## Devices
Each in its own module under `src/dev/`, registered from
`legacy_devices_register()` in `src/core/machine.c`:
- **PIC (8259)** at 20h/21h + A0h/A1h, **PIT (8254)** at 40h-43h, **port 61h**
  (counter 2's output, which kernels time the CPU with).
- **i8042** at 60h/64h: keyboard and the controller protocol; keyboard and
  mouse answer the probing commands drivers send. The mouse sends no
  movement through it yet (DOS gets mouse packets through INT 15h/C2).
- **CMOS/RTC** at 70h/71h: 128-byte NVRAM, clock fields read live from the host.
- **16550 UART (COM1)** at 3F8h-3FFh, transmit, receive, IRQ4.
- **VGA CRT controller** at 3D4h/3D5h and 3DAh: display start (how an OS
  console scrolls) and cursor; the displays draw through it.

In their own files:
- **`src/dev/dev_pci.c`**: PCI configuration space (CF8h/CFCh) with an i440FX host
  bridge, a PIIX3 ISA bridge and a PIIX3 IDE controller, so stock drivers
  (Linux `ata_piix`) bind. No memory-mapped BARs.
- **`src/dev/dev_ata.c`**: two IDE channels, legacy ports, IRQ 14/15. Primary
  master is the `-hda` image (ATA, LBA28/LBA48/CHS, PIO single and
  multiple), secondary master the `-cdrom` image (ATAPI, the MMC commands
  Linux needs to find and read a data CD). PIO, and bus-master DMA through
  the PIIX's BAR4: the guest lists its buffers (PRD table) and the whole
  transfer is copied in one step with one interrupt. On Linux/KVM: about
  950 MB/s disk reads, 500 MB/s writes, 230 MB/s CD reads (PIO: about 20).

- **`src/dev/dev_tpm.c`** (`-tpm FILE`): TPM 2.0 with the CRB interface at
  FED40000h (locality 0; locality request/relinquish, cmdReady/goIdle,
  START, one 3968-byte command/response buffer). The TPM itself is libtpms
  (TCG reference code, linked when the build finds it; see README.md for the
  licence consequence). A command runs to completion inside the guest's
  write to START. The permanent state is read from FILE at start and
  rewritten whole, atomically, through the platform's `host_save_file()`
  each time libtpms stores it; a machine reset is a TPM power cycle. ACPI:
  a `TPM2` table and `\_SB.TPM_` (`MSFT0101`) in the DSDT (`src/dev/dev_acpi.c`).

Each core device also has a Python model of its logic in `tests/`.

## Device registry (the extension point)
`bus_add_port(lo, hi, in_fn, out_fn, ctx)` claims an I/O port range. Unclaimed reads
return all ones, unclaimed writes are ignored. String I/O (`rep ins/outs`) is handled
in `io_string` (real mode and flat 32-bit without paging only).
`bus_add_mmio(lo, hi, rd, wr, ctx)` does the same for guest-physical memory
outside RAM. KVM decodes the guest's instruction itself; on Windows the WHP
instruction emulator (WinHvEmulation) does, through callbacks in `vslop.c`.
Unclaimed memory reads return all ones and the first few are reported. Firmware is likewise meant to be swappable: the built-in BIOS is
stage 1; a real image (SeaBIOS, OVMF) maps at the top of 4 GB.

## Display and input
- Window is 720x400 client (80x25 cells of 9x16). Text uses Consolas and a CP437 to
  Unicode table; attribute bit 7 blinks (INT 10h AX=1003h switches to bright bg).
- Mode 13h: 320x200 indexed, DAC palette from INT 10h AH=10h, stretched 2x.
- Keyboard: `WM_CHAR` gives ASCII, scan code from `lParam`; special keys from
  `WM_KEYDOWN`. Keys go straight into the BDA ring buffer (0x41E).
- Mouse: click to capture, relative deltas by re-centring the cursor. Packets are
  PS/2 3-byte style, delivered to the guest handler registered with INT 15h/C2/07.
  F12 releases, F11 resets.
  Known uncertainty: `int74()` jumps into the registered handler with the mouse
  packet (status/X/Y) pushed onto the stack and never sets AX/BX/CX/DX. Whether
  the real INT 15h/AX=C207h convention expects the packet in registers or on the
  stack (and in what order) is unverified - see QUESTIONS.md. Not exercised by
  `bootdemo.img`, so it doesn't block Stage 0.

## Disks
Raw image files via Win32 file APIs. HDD CHS geometry is synthetic (16 heads, 63
sectors, capped at 1024 cylinders). Floppy geometry is guessed from file size. CD uses
2048-byte sectors on drive E0h; El Torito no-emulation and floppy emulation are
supported, hard-disk emulation is not.
Known limitation: the floppy disk parameter table written by `bios_init()`
(`fdt`, at F000:0B00) is a fixed 1.44 MB/18-sectors-per-track table regardless of
the actual mounted floppy image's geometry; only `fd.type` (returned in BL by
INT 13h AH=08h) varies per image. A 360K/720K/2.88M floppy would report the wrong
sectors-per-track to any code that reads the table directly instead of trusting
CH/CL/DH from AH=08h. Low priority: doesn't affect `bootdemo.img`, and most guest
code trusts the register values over the table.
