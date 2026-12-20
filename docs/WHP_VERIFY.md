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

## 8. Nested virtualization (`-nested`), researched and written 2026-12-17, never run
What the API says and what other WHP users do, checked 2026-12-17. Nothing
here has run on a WHP partition yet; the open points at the end are what
the first run must answer.

**The switch.** `WHvPartitionPropertyCodeNestedVirtualization` = `0x00000004`,
a `BOOL` in `WHV_PARTITION_PROPERTY.NestedVirtualization`. It is one of the
processor-related properties that "can only be configured during the
initial creation of the partition, prior to calling `WHvSetupPartition`"
(Microsoft Learn, *Partition Property Data Types*). `WHvSetPartitionProperty`
returns `WHV_E_UNKNOWN_PROPERTY` where the system does not offer a property.
The current pages give no minimum Windows build for this property alone
(a search-engine excerpt of an older revision called it "Experimental" in
the 19H2 Insider builds; not confirmed on the page itself). The value is
the same in the MinGW-w64 header this project builds with (checked by
`tests/test_nested.sh`).

**Is it there?** `WHvGetCapability(WHvCapabilityCodeProcessorFeaturesBanks)`
reports `Bank1.NestedVirtSupport`, bit 6 of the second bank (named in
current MinGW-w64 and SDK headers; the older MinGW header here has no name
for it, so vslop reads the bit by number). QEMU's WHPX sets the property
only when that bit is 1 (`target/i386/whpx/whpx-all.c`, QEMU 11.x).
vslop prints the bit and tries the property either way: the HRESULT is the
real answer. The processor-feature banks need not be changed: OpenVMM
(Microsoft's own VMM on WHP, `vmm_core/virt_whp`) sets only this property
and leaves the feature banks at their defaults.

**Intel and AMD.** Both. The API has both halves: VMX capability codes
(`WHvCapabilityCodeVmxBasic` 0x2000 ... `VmxTrueEntryCtls` 0x2010, the
values of the IA32_VMX_* MSRs the guest will see) and pending-event types
for both `WHvX64PendingEventSvmNestedExit` (7) and `...VmxNestedExit` (8),
plus a nested state type that is "a union of `WHV_X64_VMX_NESTED_STATE`
and `WHV_X64_SVM_NESTED_STATE`" (OpenVMM's `vm/whp/src/abi.rs`). Host
requirements are Hyper-V's own for nested (Microsoft Learn, *Enable nested
virtualization*): Intel VT-x with EPT on Windows 10 / Server 2016 or later;
**AMD EPYC/Ryzen on Windows 11 / Server 2022 or later**. The owner's
machine is an AMD Ryzen 7 7800X3D (Zen 4; QUESTIONS.md 11) on Windows 11,
so it qualifies. Evidence that a Linux KVM guest works on AMD + WHP:
the `devvm` project (github.com/bindreams/devvm issue 215) runs nested VMs
in a Linux guest under QEMU/WHPX on an AMD host, 27 of 27 boots once one
Hyper-V enlightenment was hidden (below); Intel unmeasured there.
OpenVMM's nested prototype (microsoft/nvx PR 121) reached `/dev/kvm`,
KVM API 12, and a `KVM_RUN` exit in an L2 VM.

**CPUID and MSRs.** With the property set the hypervisor itself gives the
guest VMX (leaf 1 ECX bit 5) or SVM (80000001h ECX bit 2, leaf 8000000Ah)
and implements VMXON/VMRUN, the IA32_VMX_* MSRs, VM_CR, VM_HSAVE_PA and
EFER.SVME; QEMU only reads the VMX MSR values from the capability codes
above for its CPU model, it does not emulate them. vslop's own filters
never touched those bits: `cpuid_exit()` changes only APIC, x2APIC,
TSC-deadline and "hypervisor present" in leaf 1, the APIC bit in
80000001h, and zeroes 40000000h-40000010h; 8000000Ah is not in the exit
list at all. `cpu_nested.h` now makes the rule explicit (VMX/SVM and leaf
8000000Ah only with `-nested`, the same on KVM) and vslop prints once what
the guest got (`vslop: nested: CPUID 1 VMX on|off`, `... 80000001h SVM
on|off`). `msr_exit()` only sees MSRs the hypervisor does *not* implement;
if a VMX/SVM MSR ever arrives there with `-nested`, vslop names it ("the
guest's own hypervisor may not work"). IA32_FEATURE_CONTROL (3Ah), if
unimplemented, behaves well anyway: it reads 0 (unlocked), Linux writes
lock + VMX-outside-SMX, `msr_exit()` keeps the value, KVM reads it back.

**Hiding the hypervisor helps here.** Hyper-V advertises in leaf 4000000Ah
(nested features) the enlightened GPA-flush hypercalls (Intel EAX bit 18,
AMD "enlightened NPT TLB" bit 22) to nested-capable partitions, but rejects
them for WHP partitions: an L1 Linux that uses them leaves its own guests
on stale page tables (devvm issue 215: L2 panics in `hv_send_ipi`; OpenVMM
masks both bits with a "WORKAROUND" comment). vslop zeroes every
4000000xh leaf and clears the hypervisor bit, so the guest's KVM does not
know it runs on Hyper-V and never uses them. A Windows guest with Hyper-V
(WSL2) would likewise run as on bare metal, without Hyper-V-on-Hyper-V
enlightenments: slower, possibly fine; untested.

**Known limits.**
- Needs the hypervisor's local APIC: QEMU found that nested + no in-kernel
  irqchip "is not allowed as of build 26300.7939" (`WHvSetupPartition`
  fails, `0xC0350005`), and OpenVMM refuses the combination
  ("nested_virt requires the in-hypervisor APIC"). vslop stops with a
  message for `-nested -noapic` or when APIC emulation is unavailable.
- OpenVMM: "The HV rejects the generic hypercall intercept on nested
  partitions" (vslop does not use hypercall exits). Nested state is not
  saved/restored by QEMU's WHPX (no snapshots of a running nested guest).
- Microsoft supports only Hyper-V-in-Hyper-V and WSL2 nested; "Non-Microsoft
  virtualization on Hyper-V virtualization isn't supported" (Microsoft
  Learn, *What is nested virtualization for Hyper-V?*), i.e. KVM in the
  guest works by the evidence above but without a vendor promise.
- The host's own settings are unchanged: WHP itself must be on, as always.

**Open until the first run.** Whether WHP's CPUID default for leaf 1 /
80000001h really carries VMX/SVM with the property set (vslop's log line
says); whether any VMX/SVM MSR reaches `msr_exit()`; whether F11 (a fresh
partition) works with the property; whether the GDB stub's exception
exits coexist with it; how fast an L2 guest runs.

## 9. Large pages for guest RAM (`-mem-pages large`), written 2026-12-19, never run

vslop allocates guest RAM with `VirtualAlloc(MEM_RESERVE | MEM_COMMIT |
MEM_LARGE_PAGES)` (size rounded up to `GetLargePageMinimum()`, which needs
SeLockMemoryPrivilege enabled in the token for the call) and maps it with
`WHvMapGpaRange` as before: low RAM from guest 0, high RAM from 4 GB, both
2 MB aligned in the buffer and in guest space.

**Not documented, to find out on the bench.**
- Whether `WHvMapGpaRange` accepts large-page memory at all. If it refuses,
  vslop stops with "WHvMapGpaRange refused guest RAM in large pages ...;
  start without -mem-pages large" (no automatic fallback: the RAM is
  already filled at that point).
- Whether Hyper-V's SLAT then maps 2 MB pages. Microsoft documents large
  SLAT pages for Hyper-V's own VMs (their RAM is backed by 2 MB pages when
  it can be); nothing says what WHP does with a user-mode buffer. The
  answer is a measurement: `tools/memlat` in a guest, `-mem-pages small`
  vs `large` (tools/memlat/README.md, "How to read it").
- Whether mapping a 2 MB page range is slower or faster at partition
  creation (F11 makes a new partition and maps it again).

## 10. Hyper-V enlightenments (`-hyperv`), researched and written 2026-12-20, never run

`WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks` (0x100C) and
`WHvCapabilityCodeSyntheticProcessorFeaturesBanks` (0x1008), bank 0's bit
layout and what QEMU's WHPX sets: docs/HYPERV_ENLIGHTENMENTS.md, from
documentation, not yet measured. The numbers are checked against mingw-w64
master's header (tests/test_hyperv.sh does it when the installed MinGW-w64
names them; this machine's does not). To find out on the bench: whether the
owner's Windows offers the bank, which bits, whether WHvSetPartitionProperty
accepts it, and Windows 11's behaviour with it (QUESTIONS.md 14).
