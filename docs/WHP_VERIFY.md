# WHP verification checklist

Items in `src/vslop.c` that were written from memory and needed checking against
the real `WinHvPlatformDefs.h`. Both were checked on 2026-12-15 against the
MinGW-w64 copy of the header (first real compile of the file). Neither has
been exercised on a running WHP partition yet.

## 1. Deliverability-notifications register name - settled
The name is `WHvX64RegisterDeliverabilityNotifications`. An earlier pass had
removed the `X64` prefix on a guess; MinGW-w64 rejects the unprefixed name.
MSVC in CI had accepted the unprefixed one, so the current SDK evidently has
both; the prefixed spelling is the one that builds everywhere. Used in
`hv_intr_window()` and the interrupt-window exit case.

## 2. Vector position in `WHV_X64_PENDING_INTERRUPTION_REGISTER` - settled
The header's layout is: InterruptionPending:1, InterruptionType:3,
DeliverErrorCode:1, InstructionLength:4, NestedEvent:1, Reserved:6,
InterruptionVector:16, then a 32-bit ErrorCode. So the vector is at bit 16
and `1 | (vec << 16)` in `hv_intr_inject()` is right (type 0 = external
interrupt). Still worth watching on the first WHP run, since a mistake here
would show up as wrong or missing interrupts, not as an error.

## 3. Also found by that first compile
`timeBeginPeriod` needs `<mmsystem.h>`, which `WIN32_LEAN_AND_MEAN` leaves
out. Fixed.

## 4. Still unverified until it runs on WHP
- Where RIP points after a Halt exit (the Halt case has a workaround for the
  BIOS wait loop either way).
- The initial register state of a fresh WHP virtual processor: `do_boot()`
  only sets selector and base of CS/DS/ES/SS and relies on the rest being a
  normal real-mode reset state.
- `io_string()` (REP INS/OUTS): no guest has exercised it. KVM does string
  I/O itself, so the Linux build never runs this function.

## 5. APIC emulation, several CPUs, memory-mapped I/O (written 2026-12-15, never run)
Written against the MinGW-w64 headers, modelled on how QEMU's WHPX backend
uses the same API; compiles; not run. What to watch on the first runs:
- **HLT with APIC emulation on.** Unknown whether WHP still returns a Halt
  exit or keeps the processor halted inside the hypervisor until an
  interrupt. vslop handles both: CPU 0 waits at most 1 ms per Halt exit,
  other CPUs `Sleep(1)`. If Halt exits do happen, a guest's local APIC timer
  can be up to 1 ms late, and an idle guest costs some host CPU.
- **PIC interrupts with APIC emulation on** go in as a `WHvRegisterPendingEvent`
  of type ExtInt (not `WHvRegisterPendingInterruption`). If DOS or the BIOS
  stops getting timer ticks or keys with the APIC on, this is the suspect;
  `-noapic` is the comparison.
- **Other CPUs start suspended** (`WHvRegisterInternalActivityState`,
  StartupSuspend) and are meant to be started by the guest's INIT/SIPI
  through the emulated local APIC. If a Linux guest with `-smp 2` reports
  only one CPU, or "CPU1 failed to boot", this is the suspect.
- **I/O APIC interrupts** go out with `WHvRequestInterrupt`; level-triggered
  ones should come back as `WHvRunVpExitReasonX64ApicEoi`.
- **Memory-mapped I/O** goes through WinHvEmulation (`WHvEmulatorTryMmioEmulation`),
  and so does all port I/O of CPUs other than 0 (`WHvEmulatorTryIoEmulation`).

## 6. UEFI firmware (-bios), written 2026-12-15, never run
- vslop maps the image just below 4 GB and relies on a fresh WHP virtual
  processor starting at the reset vector (CS base FFFF0000h, RIP FFF0h)
  without setting any register. If `-bios OVMF.fd` shows nothing on the
  console at all, check this first.
- OVMF's console is the serial port: the Windows build runs it in the
  console window, like `-kernel`.
