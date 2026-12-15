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

## 5. APIC emulation, several CPUs, memory-mapped I/O (written 2026-12-15; runs since 2026-12-16)
Result: Ubuntu 24.04 desktop runs on WHP with the APIC, 2 CPUs, OVMF, SATA,
USB and network (owner, 2026-12-16), after the fixes recorded below. Also
fixed on the way: string I/O (REP INS/OUTS) cut 64-bit addresses to 16 bits
and ignored paging - now through WinHvEmulation; PS/2 bytes waited for a CPU
wake-up (doubled keys); the mouse capture overrode the USB tablet; xHCI
events that arrived while interrupts were off never interrupted.
Written against the MinGW-w64 headers, modelled on how QEMU's WHPX backend
uses the same API; compiles; not run. What to watch on the first runs:
- **HLT with APIC emulation on.** Unknown whether WHP still returns a Halt
  exit or keeps the processor halted inside the hypervisor until an
  interrupt. vslop handles both: CPU 0 waits at most 1 ms per Halt exit,
  other CPUs `Sleep(1)`. If Halt exits do happen, a guest's local APIC timer
  can be up to 1 ms late, and an idle guest costs some host CPU.
- **PIC interrupts with APIC emulation on** - settled 2026-12-15: as a
  `WHvRegisterPendingEvent` of type ExtInt they never reached the guest (the
  built-in BIOS got no keys in GRUB; with `-noapic` it did). They now go in
  through `WHvRegisterPendingInterruption`, as without the APIC. That alone
  did not help either (owner's next test): the cause is CPU 0's LINT0, masked
  at reset on WHP. KVM presets it to ExtINT; QEMU's WHPX backend does the same
  through `WHvSetVirtualProcessorInterruptControllerState2`, and so does
  vslop's vm_create() now (APIC on, LINT0 ExtINT, LINT1 NMI). With that,
  FreeDOS got exactly one key through the pending-interruption register: the
  APIC then holds the vector in service, since DOS acknowledges only the PIC.
  So PIC interrupts go back to the ExtInt pending event (QEMU's way), now
  with LINT0 open. Still one key only (next test): readiness had been read
  from the pending-event register. Now, as in QEMU, an ExtInt goes in only
  after an interrupt-window exit. `VSLOP_DEBUG=intr` logs the decisions.
  The trace then showed the real stop: with APIC emulation WHP runs HLT
  itself (no Halt exit) and an ExtInt pending event does not wake the
  halted CPU. vslop now clears HaltSuspend in `WHvRegisterInternalActivityState`
  when it injects. Not yet run.
- **Halt exits with APIC emulation** (see the first point): answered by the
  same trace - there are none for CPU 0 in the BIOS's HLT.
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

## 7. Windows 11 as a guest (owner's runs, 2026-12-16) - settled
- **MSRs WHP does not implement raise #GP in the guest** unless the partition
  asks for MSR exits (`ExtendedVmExits.X64MsrExit` plus
  `X64MsrExitBitmap.UnhandledMsrs`). Windows' kernel on AMD reads DE_CFG
  (C0011029h) and writes the perf counters C0010000h-C0010003h before it can
  survive a fault: bug check 1AA (EXCEPTION_ON_INVALID_STACK), then nested
  0xA bug checks, then `jmp $` with nothing on screen. `msr_exit()` now keeps
  them as plain registers and names each one once on stderr.
- **CPUID**: leaf 1 ECX bit 31 (hypervisor present) is cleared and all of
  40000000h-40000010h reads zero, so a guest sees plain hardware and does
  not look for Hyper-V's enlightenments.
- **No HPET**: Windows then times itself with the RTC's periodic and update
  interrupts (IRQ 8) and status A's UIP bit; vslop's RTC had none of them
  and the kernel waited forever. Implemented in `vslop_core.h`.
- **xHCI**: Windows writes ERDP before ERSTBA. vslop took that as unread
  events, set Event Handler Busy, and no later event interrupted. EHB is now
  cleared when the event ring is (re)initialised.
- **Keyboard**: on the PS/2 path keys are now real make/break events
  (`kbd_raw()`), so modifiers reach a guest that decodes scan codes.
- **TPM**: with `-tpm FILE` setup's hardware check passes; without it,
  setup logs `Tbsi_GetDeviceInfo` 0x8028400F (no TPM) and refuses, and the
  LabConfig bypasses were not honoured on 23H2 here.
- How these were found: `VSLOP_DEBUG=stat` (see `stat_exit()` in vslop.c).
