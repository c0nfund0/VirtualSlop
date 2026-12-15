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

## Stage 2 - legacy device modules (each optional)
Status 2026-12-15, all on Linux/KVM only; on Windows only serial output has
been seen working. Each core module also has a Python model in `tests/`.
1. PIC (8259) + PIT (8254) + port 61h. **Working:** the only interrupt path,
   for BIOS guests and operating systems alike (FreeDOS, Linux).
2. i8042 keyboard controller (60h/64h). **Working:** keys arrive as scan
   codes on IRQ1, for DOS (through the BIOS's INT 09h) and Linux. Keyboard
   and mouse answer probing commands. Not yet: mouse movement through the
   controller (Linux has no mouse), key repeat, extended (E0) keys.
3. CMOS/RTC (70h/71h). **Working** for Linux (sets its clock from it); no
   alarm or periodic interrupt; reports local time (QUESTIONS.md 9).
   VGA registers: the CRT controller's display start and cursor work (Linux's
   text console scrolls with them); DAC and the rest not started.
4. IDE controller with ATA disk and ATAPI CD-ROM (`src/dev_ata.h`), on PCI
   (`src/dev_pci.h`). **Working:** Linux's `ata_piix` driver finds both,
   reads and writes the disk (whole-disk checksum matches the image file),
   mounts the CD. PIO only, no DMA; writes are slow (about 0.4 MB/s).
5. Serial port, COM1 (3F8h-3FFh). **Working:** transmit, receive, both
   interrupts; the Linux console in `-kernel` mode.

## Stage L - Linux by direct kernel boot (a shortcut, taken ahead of Stage 3)
The shortest route to a real protected-mode OS: load the kernel ourselves
(`-kernel`, Linux 32-bit boot protocol) instead of waiting for SeaBIOS, a boot
loader and a disk controller. Needs only what Stage 2 already has, made real.
- Direct loader: kernel + initrd + command line + memory map (`linux_boot()`)
- PIC and PIT deliver real interrupts
- COM1 receive and interrupts; the host terminal is the serial console
- Test: a distribution kernel boots to a shell on the serial console, accepts
  typed commands, powers off
- Status (2026-12-15): **passes on Linux/KVM** (Alpine 6.6 "virt" kernel +
  BusyBox initramfs, `tests/test_linux_boot.sh`). The Windows/WHP side is
  written, compiles, and has not been run.
- Since then (2026-12-15): Linux also boots from an ISO through the BIOS
  (ISOLINUX), with a disk and CD on IDE and the VGA text console; see Stage 2.
  Still missing for an installed distribution: APIC/ACPI (the kernel finds a
  PIC-only, ACPI-less machine), networking, more than one CPU.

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

## Stage N - nested virtualization (owner's requirement, 2026-12-15)
A guest must be able to run its own hypervisor (KVM in a Linux guest, WSL2 or
Hyper-V in a Windows guest), because that is what VirtualBox gets wrong: on
the development setup, KVM inside a VirtualBox guest corrupts its own guests'
memory while they load kernel modules (docs/QUESTIONS.md 11).
- WHP: `WHvPartitionPropertyCodeNestedVirtualization` (in the SDK and MinGW
  headers); KVM: the host's `kvm_intel`/`kvm_amd` `nested` parameter, and
  VMX/SVM left visible in CPUID.
- Needs a Linux guest with storage and modules first (Stages L, 2 and 3).
- Test: inside a vslop Linux guest, run QEMU with KVM on a stock Linux
  kernel and initramfs that load many modules (the Alpine ISO), repeatedly,
  with no crashes; compare against QEMU in software mode as the reference.

## Later
Snapshots, shared folders, multi-vCPU, configuration file, disk formats (qcow2, vhdx).
