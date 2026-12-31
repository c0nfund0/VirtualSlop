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

Where each module lives: the module map in AGENTS.md ("Where things are").
Adding a device: docs/CODING.md 1.3b.

## Overview (threads)
Windows (`src/vslop.c`), one process:
- **main**: the Win32 window and its message loop (drawing, keyboard and
  mouse input, the close dialog and notification-area icon), or nothing
  visible with `-display none` / `-attach` / `-service`
- **vcpu_thread**: CPU 0, `WHvRunVirtualProcessor` in a loop, handles exits
- **ap_thread**, one per extra CPU (`-smp N`)
- **timer_thread**: every 1 ms, kicks CPU 0 when the guest's timer (PIT) is
  due or the NAT has sockets to poll; flushes mouse packets, pastes, the
  `-attach` screen
- on demand: the control port and gdb (`src/ctl/`), `-serial tcp:`, the
  NAT's sender thread (`src/net/net_user.c`), the console reader

Linux (`src/vslop_kvm.c`): CPU 0 on the main thread (`KVM_RUN`), one
thread per extra CPU, the terminal or the SDL2 window (`-display sdl`,
`src/ui_sdl.h`), a one-shot timer for the PIT, and the same on-demand
threads as Windows (they are in the shared modules, over `host_thread_*`).

Device state is guarded by one recursive lock (`LOCK()`, `src/plat.h`: a
`CRITICAL_SECTION` on Windows, a recursive mutex on Linux). On Windows
other threads wake CPU 0 with `kick()` (an event +
`WHvCancelRunVirtualProcessor`); on Linux CPU 0's loop polls its inputs and
timer itself (`kick()` does nothing) and the other CPUs are taken out of
`KVM_RUN` with a signal.

## Guest memory
One RAM block (`-m MB`, default 512; no upper limit beyond the host's)
allocated with `VirtualAlloc` (`mmap` on Linux) and mapped in two parts, as
on a PC: up to 3 GB from guest physical 0, the rest from 4 GB up
(`ram_size`/`ram_high` in the core); the gap below 4 GB is for devices (I/O
APIC, local APIC, TPM, PCI memory BARs, the firmware image). The BIOS memory map (INT 15h E820), the
Linux boot memory map and the CMOS memory bytes all report both parts. VGA
memory (A0000, B8000) is plain RAM that the displays read directly; the
std-VGA's 16 MB framebuffer is RAM mapped through `hv_map_ram()`. With the
built-in BIOS there is no ROM: it lives in RAM at F000:0000. With `-bios`
(OVMF) the firmware image sits below 4 GB, with `-bios-vars` its variable
store is a flash chip on the memory bus (`src/dev/dev_pflash.c`). Any other
access outside RAM goes to the memory-mapped device bus. Every
guest-physical address is turned into a host pointer by
`src/core/guest_mem.h` only.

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

With a local APIC (the default on both platforms; `-noapic` turns it off),
the hypervisor emulates the local APIC (KVM: split irqchip; WHP: its xAPIC
emulation) and vslop adds an I/O APIC
(`src/dev/dev_ioapic.c`, 24 inputs at FEC00000h). Every PIC line also drives the
I/O APIC input of the same number (the timer, IRQ0, drives input 2). The PIC
still reaches the CPU through the local APIC's LINT0 in "virtual wire" mode,
so DOS sees no difference; an OS that switches to the I/O APIC masks the PIC.
The I/O APIC sends each interrupt to the platform as an APIC message
(`hv_msi_pin()`: on KVM a GSI routed as an MSI, on WHP
`WHvRequestInterrupt`); PCI devices send MSI/MSI-X the same way. For level-triggered inputs
the platform reports the guest's end-of-interrupt back (`ioapic_eoi()`).
Guests find the I/O APIC through ACPI (`src/dev/dev_acpi.c`: RSDP, RSDT/XSDT,
MADT, FADT, DSDT, written at every reset) or an MP table, for kernels built
with MP-table support. Where the built-in BIOS's tables sit in the F
segment: `src/dev/fseg_layout.h`.

Several CPUs (`-smp N`, both platforms, needs the APIC): CPU 0 is the only
one that runs BIOS code and takes the PIC's interrupts; each other CPU has
its own thread that runs the guest and passes its port and memory accesses
to the devices. CPUID's topology (`src/core/cpu_topo.h`) makes them cores of
one package. One recursive lock (`LOCK()`) guards all device state: CPU 0
holds it except while inside the hypervisor, the other threads take it per
exit.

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
platforms hide the host hypervisor's own guest interface (KVM's, Hyper-V's)
in CPUID for every guest, and the local APIC with `-noapic`. CPUID/MSR
policy shared by both: `src/core/cpu_topo.h`, `cpu_pmu.h` (no PMU),
`cpu_timer.h` (ARAT, which Windows 11 needs on Intel), `cpu_nested.h`
(`-nested`).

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
  (Linux `ata_piix`) bind; memory and I/O BARs, MSI and MSI-X capabilities
  for the PCI devices below.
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

- PCI devices, each a module under `src/dev/`: std-VGA or virtio-vga
  (`dev_vga.c`, `dev_virtio_gpu.c`; 00:02.0), AHCI (`dev_ahci.c`, 00:03.0),
  the network card (`dev_virtio_net.c` by default or `dev_e1000e.c`,
  00:04.0) behind the user-mode NAT (`src/net/`), xHCI with a HID tablet
  and keyboard (`dev_xhci.c`, `usb_hid.c`; `-usb`, 00:05.0), virtio-serial
  for the guest agent (`dev_virtio_serial.c`, `-agent`, 00:06.0), virtio-fs
  shares (`dev_virtiofs.c`, `-share`, 08h-0Fh), virtio-blk (`dev_virtio_blk.c`,
  00:07.0 for the boot disk, 12h-14h for `-drive` extras), NVMe
  (`dev_nvme.c`, `-hd-bus nvme`, 00:10.0), virtio-input (`-virtio-input`,
  10h-11h), virtio-rng (`-rng`, 00:18.0), virtio-mem (`dev_virtio_mem.c`,
  `-mem-max`, 00:1C.0), HD Audio (`dev_hda.c`, `-audio`,
  00:1B.0), further network cards from 00:15.0 up; the virtio ones over
  `dev_virtio.c` (virtio 1.x PCI transport).
- Platform: power management, PM timer and the ACPI power button
  (`dev_pm.c`), fw_cfg (`dev_fwcfg.c`), SMBIOS (`dev_smbios.c`), the
  firmware and its variable store (`dev_fw.c`, `dev_pflash.c`).

What the device list is, per option, in docs/ROADMAP.md and README.md.
The oldest devices also have Python models of their logic in `tests/`.

## Device registry (the extension point)
`bus_add_port(lo, hi, in_fn, out_fn, ctx)` claims an I/O port range. Unclaimed reads
return all ones, unclaimed writes are ignored. String I/O (`rep ins/outs`) is handled
in `io_string` (real mode and flat 32-bit without paging only).
`bus_add_mmio(lo, hi, rd, wr, ctx)` does the same for guest-physical memory
outside RAM. KVM decodes the guest's instruction itself; on Windows the WHP
instruction emulator (WinHvEmulation) does, through callbacks in `vslop.c`.
Unclaimed memory reads return all ones and the first few are reported.
Firmware is swappable: the built-in BIOS for DOS, `-kernel` and the boot
demo; `-bios OVMF.fd` (UEFI) for modern guests, mapped at the top of 4 GB.

## Display and input
- One renderer for every display (`src/dev/dev_display.c`): text mode with
  the built-in 8x16 VGA font, mode 13h, and the std-VGA or virtio-gpu
  framebuffer, into pixels for the window, `-screenshot`, the control
  port's `screen` and `-attach`. Windows: a resizable Win32 window
  (`-gditext` keeps the old GDI/Consolas text path); Linux: the terminal
  (text only) or the SDL2 window (`-display sdl`). After a resize the
  picture is scaled with bars and a virtio-gpu guest is asked for the
  window's size.
- Keyboard: the window's keys go to the PS/2 controller as scan codes
  (`src/core/kbd_layout.c` for `-kbd` and pasted text), or to the USB
  keyboard while the guest uses it.
- Mouse: the USB tablet (absolute, `-usb`) when the guest drives it; else
  click to capture and relative PS/2 packets, delivered through INT 15h
  C2h to a DOS handler. The host key, Right Ctrl, releases it (F11 and F12
  go to the guest).
  Known uncertainty: `int74()` jumps into the registered handler with the mouse
  packet (status/X/Y) pushed onto the stack and never sets AX/BX/CX/DX. Whether
  the real INT 15h/AX=C207h convention expects the packet in registers or on the
  stack (and in what order) is unverified - see QUESTIONS.md.

## Disks
Raw images and VirtualBox `.vdi` images and snapshot chains
(`src/disk/disk_vdi.c`, `disk_vbox.c`), through the platform's `host_*`
file calls (Win32 or POSIX). An image is opened so that no other program
may write it meanwhile (Windows share mode, Linux `flock()`); one in use
elsewhere is refused. A host write failure pauses the machine instead of
failing the guest's write (`src/disk/disk_guard.c`). HDD CHS geometry is synthetic (16 heads, 63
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
