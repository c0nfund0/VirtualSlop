# Roadmap

Each stage has an acceptance test, and a stage counts as done only when that
test has passed on real Windows. Stages have not been taken strictly in order:
Stage 2 was started early, and Stage L was done ahead of Stage 3, both on
purpose. Paths are relative to the repository root.

## Stage 0 - get the draft running
Status 2026-12-15: the bootdemo test passes on Windows + WHP (reported by the
owner) and under Linux/KVM, and F11 resets. Clean window close not yet reported.
- Compile with MSVC or MinGW; fix API name and type errors.
- Test: `vslop -fda tests/bootdemo.img` shows "vslop test OK", echoes typed keys, ESC halts.
- Test: F11 resets; closing the window exits cleanly.

## Stage 1 - real-mode DOS with BIOS services only
Status 2026-12-15: FreeDOS boots on Windows + WHP (reported by the owner) and
under Linux/KVM (1.3 boot floppy, to a prompt, commands run). Hard disk boot
is blocked on QUESTIONS.md item 6; ISO boot, mouse and mode 13h are untried.
- FreeDOS floppy, then hard disk image, then bootable ISO (El Torito).
- Test: boots to a prompt, `dir`, text editor, keyboard repeat, Ctrl combos.
- Test: mouse with a PS/2 DOS driver (CTMOUSE `/P`); mode 13h demo program.
- Known gaps to check: INT 16h wait loop and HLT/RIP behaviour, timer tick rate,
  mouse capture feel.

## Stage 2 - legacy device modules (each optional, own section of the core)
Status 2026-12-15: items 1 and 5 work for a directly booted Linux kernel on
Linux/KVM (Stage L); nothing in this stage has been exercised on Windows
beyond serial output. Each module's logic also has a Python model in `tests/`.
1. PIC (8259) + PIT (8254) + port 61h. **Working on KVM for Linux guests:**
   real interrupt delivery with guest-programmed vectors, masking, EOI and
   cascade; PIT counter 0 raises IRQ0 in periodic and one-shot modes; counter
   2's output is readable at port 61h, which is what a kernel times the CPU
   with. Guests on the built-in BIOS do not use it yet: they still get
   interrupts from the fixed-vector queue (`irq_vec()`). Moving them over is
   the remaining work here.
2. i8042 keyboard/mouse controller (ports 60h/64h). **Drafted:** controller
   protocol only (self-test, command byte, output port, port enable/disable);
   every device command gets a plain ACK. It delivers no real keystrokes or
   mouse data, so only BIOS guests (which use the BIOS keyboard buffer) have a
   keyboard. The reset pulse (command FEh, or the output port's reset bit)
   resets the machine; Linux probes the controller without complaint.
3. CMOS/RTC (ports 70h/71h). **Working on KVM for Linux guests** (the kernel
   sets its clock from it): 128-byte NVRAM, time read live from the host,
   BCD/binary and 12h/24h honoured, memory-size bytes mirror the BIOS data
   area. No alarm or periodic interrupt. Reports local time (QUESTIONS.md 9).
   VGA register set (CRTC cursor, 3DAh retrace, DAC ports): not started.
4. ATA/ATAPI primary channel (PIO) for hard disk and CD: not started. Needs
   string I/O, which has never run on WHP.
5. Serial port, COM1 (3F8h-3FFh). **Working on KVM for Linux guests:**
   transmit, receive, and both interrupts; identifies as a 16550A. It is the
   Linux console. Transmit has also been seen working on Windows.

## Stage L - Linux by direct kernel boot (a shortcut, taken ahead of Stage 3)
The shortest route to a real protected-mode OS: load the kernel ourselves
(`-kernel`, Linux 32-bit boot protocol) instead of waiting for SeaBIOS, a boot
loader and a disk controller. Needs only what Stage 2 already has, made real.
- Direct loader: kernel + initrd + command line + memory map (`linux_boot()`)
- PIC and PIT deliver real interrupts (`g_pic_live`)
- COM1 receive and interrupts; the host terminal is the serial console
- Test: a distribution kernel boots to a shell on the serial console, accepts
  typed commands, powers off
- Status (2026-12-15): **passes on Linux/KVM** (Alpine 6.6 "virt" kernel +
  BusyBox initramfs, `tests/test_linux_boot.sh`). The Windows/WHP side is
  written, compiles, and has not been run.
- Not covered, and still needed for an installed distribution: a disk (virtio
  or ATA), PCI, APIC/ACPI (the kernel currently finds a PIC-only, ACPI-less
  machine), networking, a display, more than one CPU.

## Stage 3 - platform for protected-mode OSes
- MMIO dispatch with WinHvEmulation; `bus_add_mmio`
- LAPIC (WHP `LocalApicEmulationMode`) and IOAPIC
- Replace the built-in BIOS with SeaBIOS: needs fw_cfg or enough chipset, PCI host
  bridge, CMOS, PIC/PIT
- Test: boot a Linux live ISO to a text console; boot Windows 7/XP-era installer if
  attempted

## Stage 4 - modern guests
- UEFI via OVMF image; ACPI tables; PCI bus with config space
- virtio-blk, virtio-net (or e1000), a framebuffer GPU (bochs/std-VGA or virtio-gpu)
- Build OVMF with `SECURE_BOOT_ENABLE=TRUE` and ship its default Microsoft-signed
  KEK/db varstore template, so Secure-Boot-capable firmware is there from the
  start rather than retrofitted later for Stage 4b.
- Test: Linux installer with a disk; Windows 10 installer

## Stage 4b - Windows 11 (confirmed goal: TPM 2.0 + Secure Boot)
Windows 11 setup additionally requires a TPM 2.0 device, which is real new work,
not a flag to flip. In order:
1. **Prerequisite, not parallelizable:** Stage 3's MMIO dispatch (`bus_add_mmio`,
   WinHvEmulation) and Stage 4's ACPI tables must both already work. A TPM 2.0
   device is MMIO-only (no legacy BIOS/port-I/O path exists for it) and is
   discovered by the guest via an ACPI `TPM2` table plus a DSDT device with
   `_HID MSFT0101` - without ACPI there's no way for the guest to even find it.
2. **WHP gives none of this for free.** Hyper-V's own vTPM (for Hyper-V VMs)
   runs through VBS and is not reachable via the WHP API; vslop needs its own
   independent software TPM, it cannot borrow the host's.
3. **Don't write a TPM 2.0 command processor from scratch** - the spec surface
   (hierarchies, PCRs, NV storage, sessions, crypto suites) is too large to be
   worth reimplementing. Embed an existing one, most likely Microsoft's own
   `ms-tpm-20-ref` (TCG reference implementation, open source C); vslop's own
   code is then "just" the CRB (Command Response Buffer) MMIO register
   emulation wiring command/response buffers in and out of that library. CRB is
   simpler than the older TIS register interface and is what OVMF's TPM2
   support expects.
- Test: Windows 11 installer's hardware check passes and setup proceeds past
  the TPM/Secure Boot gate.

No custom code signing is needed anywhere in this: vslop.exe itself is a
plain user-mode EXE calling WHP (no kernel driver, same category as WSL2 or
QEMU's whpx backend), Secure Boot validates the *guest's* boot chain using
Microsoft's standard keys already in OVMF's default varstore (not anything
vslop produces), and Windows' own built-in `tpm.sys` talks to the emulated
CRB device using the standard protocol without knowing or caring it's
emulated. The only tangential signing topic is SmartScreen possibly flagging
an unsigned `vslop.exe` if it's ever distributed to other people - unrelated
to any of the above, and not something this roadmap needs to solve for.

## Later
Snapshots, shared folders, multi-vCPU, configuration file, disk formats (qcow2, vhdx).
