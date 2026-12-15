# Roadmap

Each stage has an acceptance test. Do not start the next stage until the current
one passes on real Windows.

## Stage 0 - get the draft running
- Compile with MSVC or MinGW; fix API name and type errors.
- Test: `vmmin -fda bootdemo.img` shows "vmmin test OK", echoes typed keys, ESC halts.
- Test: F11 resets; closing the window exits cleanly.

## Stage 1 - real-mode DOS with BIOS services only
- FreeDOS floppy, then hard disk image, then bootable ISO (El Torito).
- Test: boots to a prompt, `dir`, text editor, keyboard repeat, Ctrl combos.
- Test: mouse with a PS/2 DOS driver (CTMOUSE `/P`); mode 13h demo program.
- Known gaps to check: INT 16h wait loop and HLT/RIP behaviour, timer tick rate,
  mouse capture feel.

## Stage 2 - legacy device modules (each optional, own file or section)
1. PIC (8259) + PIT (8254) + port 61h: programs that read the timer directly
2. i8042 keyboard/mouse controller: games and protected-mode kernels
3. CMOS/RTC; VGA register set (CRTC cursor, 3DA retrace, DAC ports)
4. ATA/ATAPI primary channel (PIO) for hard disk and CD; needs string I/O and
   probably WinHvEmulation for 32-bit paging guests
5. Serial port (debug)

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
- Test: Linux installer with a disk; Windows 10/11 installer (needs TPM/Secure Boot
  decisions or bypass)

## Later
Snapshots, shared folders, multi-vCPU, configuration file, disk formats (qcow2, vhdx).
