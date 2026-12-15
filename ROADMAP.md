# Roadmap

Each stage has an acceptance test. Do not start the next stage until the current
one passes on real Windows.

## Stage 0 - get the draft running
Status 2026-12-15: the bootdemo test passes on Windows + WHP (reported by the
owner) and under Linux/KVM. F11 reset and clean window close not yet reported.
- Compile with MSVC or MinGW; fix API name and type errors.
- Test: `vmmin -fda bootdemo.img` shows "vmmin test OK", echoes typed keys, ESC halts.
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

## Stage 2 - legacy device modules (each optional, own file or section)
1. PIC (8259) + PIT (8254) + port 61h: programs that read the timer directly.
   **Drafted** in vmmin.c (`legacy_devices_register()`), register-level only:
   guest code can initialize/query a real 8259 and read a real counting
   8254, but neither is wired into actual interrupt delivery yet (irq_vec()/
   inject() are untouched - the existing BIOS-driven INT 08h/16h/74h path
   still does the delivering). State-machine logic checked against a Python
   model in test_pic_pit.py (run in CI); still entirely unverified on real
   Windows/WHP, and the IRQ-routing half of this item is unstarted.
2. i8042 keyboard/mouse controller (**drafted**: `i8042_register()`/`i8042_in()`/
   `i8042_out()` in vmmin.c, ports 60h/64h). Implements the controller
   protocol correctly (self-test, command-byte and output-port read/write,
   keyboard/mouse port enable/disable) so guest init code probing it gets
   sane answers. Does NOT implement the simulated devices' real command sets
   - every plain data write just gets a generic 0xFA ACK, tagged keyboard or
   mouse depending on whether 0xD4 primed it. **Does not deliver real
   keystrokes through this path at all** - the existing host-to-BDA pipeline
   (kbd_push/kbd_get) is untouched and remains the only way keys reach the
   guest; a protected-mode guest reading raw scan codes from port 0x60
   instead of calling the BIOS would get ACKs, never real key data. That's
   the single biggest gap here, same category as the PIC's unwired interrupt
   delivery. One real (not stubbed) behavior: the output port's reset bit
   is wired to the same g_reset flag F11 uses, for the classic "pulse the
   keyboard controller's reset line" trick. Logic checked against
   `test_i8042.py` (caught a real bug: the default output-port value had the
   reset-line bit backwards, which would have reported "reset asserted" at
   every startup).
3. CMOS/RTC (**drafted**, same basis as item 1: `cmos_register()`/`cmos_in()`/
   `cmos_out()` in vmmin.c, ports 70h/71h, 128-byte NVRAM, RTC date/time
   fields computed live from the host clock, BCD/binary and 12h/24h modes
   honored per status register B, memory-size/equipment bytes mirror the
   BDA/INT 15h-88h values already set in `bios_init()` so the two can't
   disagree, checksum at 0x2E/0x2F. Logic checked against `test_cmos.py`
   in CI. Entirely unverified on real hardware); VGA register set (CRTC
   cursor, 3DA retrace, DAC ports) still unstarted
4. ATA/ATAPI primary channel (PIO) for hard disk and CD; needs string I/O and
   probably WinHvEmulation for 32-bit paging guests - still unstarted, the
   one real piece of this stage left that's genuinely useful before Stage 3
5. Serial port (**drafted**: `com1_register()`/`com_in()`/`com_out()` in
   vmmin.c, COM1 at 3F8h-3FFh, 16550-compatible register set). Transmit
   actually works end to end - a byte written to THR goes straight to
   stderr, same idea as the existing debugcon example at port 0xE9 - so
   this is ready to catch `console=ttyS0`-style kernel log output once
   there's a protected-mode guest to produce any. Receive is a permanent
   no-op (LSR always reports "no data waiting") rather than a believable
   fake, since there's no real serial input source to back it. No interrupt
   is ever raised, same as every other module this stage. Logic checked
   against `test_uart.py`.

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
   runs through VBS and is not reachable via the WHP API; vmmin needs its own
   independent software TPM, it cannot borrow the host's.
3. **Don't write a TPM 2.0 command processor from scratch** - the spec surface
   (hierarchies, PCRs, NV storage, sessions, crypto suites) is too large to be
   worth reimplementing. Embed an existing one, most likely Microsoft's own
   `ms-tpm-20-ref` (TCG reference implementation, open source C); vmmin's own
   code is then "just" the CRB (Command Response Buffer) MMIO register
   emulation wiring command/response buffers in and out of that library. CRB is
   simpler than the older TIS register interface and is what OVMF's TPM2
   support expects.
- Test: Windows 11 installer's hardware check passes and setup proceeds past
  the TPM/Secure Boot gate.

No custom code signing is needed anywhere in this: vmmin.exe itself is a
plain user-mode EXE calling WHP (no kernel driver, same category as WSL2 or
QEMU's whpx backend), Secure Boot validates the *guest's* boot chain using
Microsoft's standard keys already in OVMF's default varstore (not anything
vmmin produces), and Windows' own built-in `tpm.sys` talks to the emulated
CRB device using the standard protocol without knowing or caring it's
emulated. The only tangential signing topic is SmartScreen possibly flagging
an unsigned `vmmin.exe` if it's ever distributed to other people - unrelated
to any of the above, and not something this roadmap needs to solve for.

## Later
Snapshots, shared folders, multi-vCPU, configuration file, disk formats (qcow2, vhdx).
