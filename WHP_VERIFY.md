# WHP verification checklist

Found during a static review of `vmmin.c` from this Linux sandbox (no Windows
SDK, no WHP headers, no way to compile or run it here). These are the items
most likely to need a fix during Stage 0 ("fix API name and type errors").
Check these *first* - before a general line-by-line diff against
`WinHvPlatformDefs.h` - since they're the most likely compile errors or,
worse, silent logic bugs.

## 1. `WHvRegisterDeliverabilityNotifications` (done, unverified)

Already changed in this pass: `WHvX64RegisterDeliverabilityNotifications` -&gt;
`WHvRegisterDeliverabilityNotifications` in two places (`inject()` and the
`WHvRunVpExitReasonX64InterruptWindow` case in `vcpu_thread`).

Reasoning: `inject()` already used `WHvRegisterInterruptState` and
`WHvRegisterPendingInterruption` - both *without* an X64 prefix - right next
to the one that had the prefix. These three registers are conceptually the
same family (partition-wide interrupt/event state, not general-purpose or
segment registers), so the inconsistency looked like a transcription slip
rather than an intentional difference. Confidence: moderate-high, not
certain. If the build fails on this symbol, try adding the X64 prefix back;
if it fails on the other two, remove their prefix too - whichever direction
is wrong, the compiler will say so immediately, this is a MSVC/header lookup
away from certainty either way.

## 2. `WHV_X64_PENDING_INTERRUPTION_REGISTER` vector field position

In `inject()`:

```c
pvv.Reg64 = 1ULL | ((uint64_t)vec << 16);
```

This sets bit 0 (InterruptionPending) and places `vec` at bit offset 16.
I have two plausible, conflicting memories of this bitfield's layout and
can't resolve which is right without the real header:

- Layout A (vector right after the low control bits + a 32-bit ErrorCode,
  i.e. vector in the *top* 16 bits): `InterruptionVector` at bit 48, meaning
  the shift should be `<< 48`, not `<< 16`.
- Layout B (vector right after the low control bits, error code afterward):
  `InterruptionVector` at bit 16, matching what's in the code now.

**This one is dangerous if wrong in a way a compile error won't catch**: a
wrong shift still builds and runs, it just delivers interrupts with the
wrong vector number (or corrupts the error-code field), so keyboard/mouse/
timer interrupts would look "stuck" or garbled with no compiler diagnostic
to point at this line. Before trusting interrupt delivery (anything past
plain BIOS teletype output), print or inspect the actual
`WHV_X64_PENDING_INTERRUPTION_REGISTER` struct layout from
`WinHvPlatformDefs.h` and fix the shift amount if it's wrong.

## 3. Everything else

No other register names, struct field names, or function signatures stood
out as questionable in this pass - but "written from memory" per the file's
own header comment means a plain compile pass will likely still turn up a
few more. Fix those as they come up; they should be ordinary name/type
mismatches rather than silent-logic-bug territory like item 2.
