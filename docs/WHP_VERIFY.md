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
