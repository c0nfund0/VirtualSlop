# Architecture

## Source layout
`src/vslop_core.h` holds everything described below except "Overview", the
hypervisor calls, and "Display and input": it is the machine, and makes no
host or hypervisor calls. A platform file includes it and supplies those:
`src/vslop.c` (WHP + Win32, described in this document) or `src/vslop_kvm.c` (KVM + a
terminal, single-threaded, no mouse or graphics display). The contract is the
list of prototypes at the top of `src/vslop_core.h`.

## Overview (Windows platform, `src/vslop.c`)
One process, four threads:
- **main**: Win32 window, message loop, rendering, keyboard and mouse input
- **vcpu_thread**: runs `WHvRunVirtualProcessor` in a loop and handles exits
- **timer_thread**: ~18.2 Hz tick (injects INT 08h) and ~100 Hz mouse packet flush

Shared state is protected by one `CRITICAL_SECTION` (`g_lock`). Other threads wake the
vCPU with `kick()` (set an event and call `WHvCancelRunVirtualProcessor`).

## Guest memory
One flat RAM block (`-m MB`, default 32) allocated with `VirtualAlloc` and mapped at
guest physical 0 with `WHvMapGpaRange`. VGA memory (A0000, B8000) is plain RAM that
the window reads directly. There is no ROM; the BIOS lives in RAM at F000:0000.
Any access outside RAM is an MMIO exit and currently stops the VM.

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
  loop. Key and mouse events inject vector 7Fh (harmless) to wake it.
- Booting is done by the host (`do_boot`): load sector 0 to 7C00, or the El Torito
  image, set registers, start. There is no POST.

## Interrupts
There are two delivery paths, chosen by `g_pic_live`.

Guests on the built-in BIOS use the original one, which has no PIC in the loop:
`irq_vec(vector)` queues a raw vector and `inject()` delivers it when the CPU
can take an interrupt (IF=1, no interrupt shadow, nothing pending), otherwise
it asks the hypervisor for an exit when that becomes true. No EOI is needed.
The PIC's registers exist and can be programmed, but they decide nothing here.

A directly booted kernel gets real 8259 behaviour; see the next section.

Known uncertainty on WHP: a Halt exit may report RIP at or after the HLT. The
BIOS wait loop and the Linux idle loop each have a workaround that looks at
the instruction RIP points to. See WHP_VERIFY.md.

## Direct Linux boot and real interrupts
`-kernel` bypasses the BIOS entirely. `linux_boot()` copies the kernel's
protected-mode part to 1 MB and the initrd to the top of RAM, fills in the
"zero page" (the kernel's own setup header, command line pointer, initrd
location, memory map), and asks the platform for a vCPU in flat 32-bit
protected mode (`cpu_enter_pm32()`), which is where the Linux boot protocol
says to start. The kernel switches itself to 64-bit mode from there.

Such a guest programs the interrupt hardware itself, so `linux_boot()` sets
`g_pic_live`. From then on devices raise lines with `pic_set_irq()`,
`machine_poll()` (called before every guest entry) lets the PIT raise IRQ0
when its programmed time has come and the UART update IRQ4, and `inject()`
delivers whatever the PIC has pending at the vector the guest gave it. All of
that runs on the vCPU thread. The platform's only extra duty is to make the
vCPU loop run when `pit_irq_at` passes (KVM: a one-shot timer; Windows: the
timer thread cancels the run) and to feed terminal input to `com1_push()`.
BIOS guests are unaffected: with `g_pic_live` off, `inject()` uses the
`irq_vec()` queue as before.

The guest must not be told about hardware that is not there, so both
platforms hide the local APIC and the host hypervisor's own guest interface
(KVM's, Hyper-V's) in CPUID.

## Legacy device modules
All live in `src/vslop_core.h` and are registered from `legacy_devices_register()`.
Each also has a Python model of its logic in `tests/`. State by module is in
ROADMAP.md Stage 2; in short:
- **PIC (8259)** at 20h/21h + A0h/A1h, **PIT (8254)** at 40h-43h, **port 61h**:
  counters follow the host clock; with `g_pic_live` they deliver real
  interrupts.
- **16550 UART (COM1)** at 3F8h-3FFh: transmit goes to `com1_tx` (stderr by
  default, the terminal in `-kernel` mode), receive comes from `com1_push()`,
  interrupts on IRQ4 when the PIC is live.
- **CMOS/RTC** at 70h/71h: 128-byte NVRAM, clock fields read live from the host.
- **i8042** at 60h/64h: controller protocol and the reset line only. No real
  keystrokes; BIOS guests get keys through the BIOS keyboard buffer instead.
- **Not written:** ATA/ATAPI and the VGA register set.

## Device registry (the extension point)
`bus_add_port(lo, hi, in_fn, out_fn, ctx)` claims an I/O port range. Unclaimed reads
return all ones, unclaimed writes are ignored. String I/O (`rep ins/outs`) is handled
in `io_string` (real mode and flat 32-bit without paging only). MMIO is not
implemented; it needs WinHvEmulation (instruction decoding) and a similar
`bus_add_mmio`. Firmware is likewise meant to be swappable: the built-in BIOS is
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
