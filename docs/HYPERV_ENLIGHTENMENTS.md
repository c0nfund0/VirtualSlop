<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Hyper-V enlightenments (`-hyperv`)

Roadmap 0.4 (docs/ROADMAP_1.0.md): give Windows guests the paravirtual
interfaces they use on Microsoft's hypervisor - a reference clock, the
synthetic interrupt controller and timers, the hypercall page - and measure
what it changes. Written 2026-12-20. **Never run on WHP**: everything in
"What WHP provides" is **from documentation, not yet measured**; the bench
experiment at the end is how it gets measured.

## Findings (from documentation, not yet measured)

### What the guest looks for
A guest learns about Hyper-V from CPUID (Hyper-V TLFS, "Feature discovery",
https://learn.microsoft.com/en-us/virtualization/hyper-v-on-windows/tlfs/feature-discovery):

| Leaf | What |
|---|---|
| 1, ECX bit 31 | "a hypervisor is present" |
| 40000000h | EAX the highest hypervisor leaf ("at least 0x40000005" on Microsoft's), EBX-EDX "Microsoft Hv" |
| 40000001h | EAX "Hv#1" (0x31237648): the Microsoft interface |
| 40000002h | the hypervisor's build and version |
| 40000003h | EAX/EBX: HV_PARTITION_PRIVILEGE_MASK, which synthetic MSRs and hypercalls the partition may use (bit 0 VP runtime, 1 reference counter, 2 SynIC, 3 synthetic timers, 4 APIC access MSRs, 5 hypercall MSRs, 6 VP index, 9 reference TSC page, 10 guest idle, 11 frequency MSRs; EBX bit 4 post messages, 5 signal events); EDX: features (bit 5 guest idle state, 8 timer frequencies, 19 direct synthetic timers) |
| 40000004h | recommendations: EAX bit 2 remote TLB flush by hypercall, 3 APIC MSRs instead of MMIO, **5 relaxed timing** ("the VM should disable any watchdog timeouts that rely on the timely delivery of external interrupts"), 10 cluster IPI hypercall, 11 extended processor masks; EBX the spinlock retry count (0xFFFFFFFF never notify) |
| 40000005h | limits: EAX the most virtual processors |

The bit numbers are also in Linux's `include/asm-generic/hyperv-tlfs.h` and
`arch/x86/include/asm/hyperv-tlfs.h` (checked against 6.8's headers).
The synthetic MSRs: GUEST_OS_ID 40000000h, HYPERCALL 40000001h, VP_INDEX
40000002h, VP_RUNTIME 40000010h, TIME_REF_COUNT 40000020h, REFERENCE_TSC
40000021h, TSC_FREQUENCY 40000022h, APIC_FREQUENCY 40000023h, EOI/ICR/TPR
40000070h-72h, VP_ASSIST_PAGE 40000073h, SCONTROL..EOM 40000080h-84h,
SINT0-15 40000090h-9Fh, STIMER0-3 CONFIG/COUNT 400000B0h-B7h, GUEST_IDLE
400000F0h (same headers; QEMU's hyperv.rst for the ones it names).

### What WHP provides
WHP (since Windows Server 2022 / Windows 11, build 20348) has a partition
property `WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks`
(0x100C) and a capability `WHvCapabilityCodeSyntheticProcessorFeaturesBanks`
(0x1008): a bank of feature bits, `WHV_SYNTHETIC_PROCESSOR_FEATURES`
(learn.microsoft.com, "WHvPartitionPropertyDataTypes" and "WHvGetCapability";
the layout from mingw-w64's `winhvplatformdefs.h`, master of 2026-12,
which matches the Windows SDK):

| Bit | Name | `-hyperv` feature |
|---|---|---|
| 0, 1 | HypervisorPresent, Hv1 | every one (the base) |
| 2 | AccessVpRunTimeReg | runtime |
| 3 | AccessPartitionReferenceCounter | time |
| 4 | AccessSynicRegs | synic |
| 5 | AccessSyntheticTimerRegs | stimer |
| 6 | AccessIntrCtrlRegs | vapic |
| 7 | AccessHypercallRegs | every one (the base) |
| 8 | AccessVpIndex | vpindex |
| 9 | AccessPartitionReferenceTsc | time |
| 10 | AccessGuestIdleReg | idle |
| 11 | AccessFrequencyRegs | frequencies |
| 15 | EnableExtendedGvaRangesForFlushVirtualAddressList | tlbflush |
| 18 | FastHypercallOutput | every one (the base) |
| 22 | DirectSyntheticTimers | stimer-direct |
| 25 | TbFlushHypercalls | tlbflush |
| 26 | SyntheticClusterIpi | ipi |

Processor properties "can only be configured during the initial creation
of the partition, prior to calling WHvSetupPartition" (the data types page).
The hypervisor then implements the features itself - the hypercall page,
the MSRs, SynIC and the timers - and fills CPUID 40000000h-4000000Ah to
match; the VMM emulates none of it. That is how QEMU's WHPX accelerator
uses it (target/i386/whpx/whpx-all.c, master at 632b0c71d3, 2026-12-08):
it sets HypervisorPresent, Hv1, FastHypercallOutput, VP runtime, reference
counter and TSC, hypercall, frequency and VP index always, and SynIC,
synthetic timers, IntrCtrl, cluster IPI, direct timers, guest idle and TB
flush only with WHP's local APIC ("These technically work without the
Hyper-V LAPIC but behave oddly for multi-core VMs"); it passes the
hypervisor's own answers for 40000000h/40000001h/40000010h through, and
treats a property failure as fatal. It names Windows Server 2022 (build
20348) as the first that implements the property. The relaxed-timing
recommendation has no bank bit: it is a CPUID bit the VMM sets.

Before -hyperv, vslop.c hid all of this: leaf 1's hypervisor bit cleared
and 40000000h-40000010h zeroed, because a partition *without* the bank
still answered "Hv#1", and Windows 11 then expected hypercalls and
synthetic timers the partition did not give it and stopped at the firmware
logo (owner's test, 2026-12-16). Without `-hyperv` that stays as it was.

### What KVM provides
KVM implements the same interface when the VMM's CPUID says "Hv#1"
(Documentation/virt/kvm/api.rst, `KVM_GET_SUPPORTED_HV_CPUID`,
`KVM_CAP_HYPERV_SYNIC2`): the VMM builds leaves 40000000h-40000005h itself,
switches SynIC on per vCPU, and answers the hypercalls KVM leaves to user
space (`KVM_EXIT_HYPERV`: HvPostMessage, HvSignalEvent - VMBus, which vslop
does not have) - vslop answers "invalid hypercall code". On this
development machine's KVM (Linux 6.8, AMD) every feature but `idle` is
offered.

## Design

- `-hyperv [on|off|LIST]`, vm.cfg `hyperv = ...` ("hyperv" alone is on),
  vslop-manager Settings > System "Hyper-V enlightenments (faster Windows
  guests)" (ticked: `hyperv = on`, or the list vm.cfg had). **Off by
  default** until the bench has measured it.
- Features: `relaxed vpindex runtime time synic stimer stimer-direct
  frequencies vapic ipi tlbflush idle`. Needs (QEMU's): synic needs vpindex;
  stimer needs vpindex, synic and time; stimer-direct needs stimer; ipi and
  tlbflush need vpindex. A list without a feature's needs is refused.
- Needing the hypervisor's local APIC (as QEMU's WHPX and KVM's SynIC do):
  synic, stimer, stimer-direct, vapic, ipi, tlbflush, idle.
- `on`: what this Windows (or KVM) offers and the options allow; the rest
  is left out with one note. A **list**: exactly those, or vslop refuses to
  start, naming what is missing and why (fail closed for an explicit
  request). `-noapic` with a list holding an APIC feature is refused when
  the options are read.
- The policy is `src/core/cpu_hyperv.h` (header-only, no host calls); the
  WHP side `hyperv_enable()` in src/vslop.c (asks the capability, sets
  bank 0 before WHvSetupPartition, keeps the hypervisor's CPUID answers for
  40000000h-40000010h and sets or clears the relaxed bit); the KVM side
  `hyperv_settle()`, `hyperv_vcpu()`, `hyperv_exit()` and `cpuid_set()` in
  src/vslop_kvm.c. vslop prints `vslop: Hyper-V enlightenments: LIST`.
  `VSLOP_DEBUG=hyperv` (WHP) prints each hypervisor CPUID leaf the guest
  reads, once.
- MSR numbers are not emulated by vslop on either side; a synthetic MSR the
  partition was not given still reaches vslop's unimplemented-MSR handler
  on WHP (reads give the last value written).

### With -nested
Allowed together (no rule refuses it; the KVM test runs `-hyperv LIST
-smp 2 -nested`). A Windows 11 guest that sees VT-x/AMD-V turns on its own
Hyper-V (VBS); that inner hypervisor then runs on the outer one's
enlightenments. vslop offers none of the nested-only features (enlightened
VMCS, reenlightenment, direct TLB flush), so whether VBS benefits is for the
bench to see. **Never run on WHP.**

### Snapshots (0.6.5, snapshot format 6)
The enlightenments' state is the hypervisor's: the hypercall and reference
TSC pages, SynIC's control, SIMP/SIEFP pages and SINTs, the synthetic
timers' configuration and counts, the VP runtime and assist page, the
partition's reference time. Since 0.6.5 a snapshot carries it (save, load,
live snapshots from the manager, save state); before, `snapshot save` was
refused while `-hyperv` was on. What each platform saves:

| | Linux/KVM | Windows/WHP (never run on WHP) |
|---|---|---|
| synthetic MSRs | `KVM_GET/SET_MSRS`: guest OS id, hypercall, reference TSC, VP runtime, VP assist, SCONTROL, SIEFP, SIMP, SINT0-15, STIMER0-3 config/count (what QEMU's `kvm_get_msrs()` keeps) | the same through WHP's register names (`WHvRegisterSint0`..`Simp` 0x4000-0x4013, `WHvRegisterVpRuntime` 0x5000, `WHvX64RegisterHypercall` 0x5001, `WHvRegisterGuestOsId` 0x5002, `WHvRegisterVpAssistPage` 0x5013, `WHvRegisterReferenceTsc` 0x5017); WHP names no timer registers |
| SynIC message and event pages | guest RAM (in the snapshot already) | per CPU `WHvGet/SetVirtualProcessorState` (`SynicMessagePage` 0, `SynicEventFlagPage` 1), 4 KB each |
| synthetic timers | the STIMER MSRs | per CPU `WHvGet/SetVirtualProcessorState` (`SynicTimerState` 2), one block |
| reference time | the VM's kvmclock (`KVM_GET/SET_CLOCK`), which KVM's reference counter and TSC page follow | `WHvPartitionPropertyCodeReferenceTime` (0x100B); set again with the partition's time suspended if refused while it runs |

Restore order: the reference time first (section `HYV0`, before any CPU's
state), then per CPU after its TSC the MSRs - guest OS id before the
hypercall page (KVM ignores the hypercall MSR until the OS id is set),
SynIC before the timers, each timer's config before its count - then the
SynIC pages, the timers last. On WHP (never run on WHP since this
change): a register that holds the snapshot's value already is not
written - the owner's first run (AMD, Windows 11) had every CPU's write of
the hypercall MSR (0x262003: enabled, locked) refused with
HV_STATUS_INVALID_PARAMETER (0xC0350005), both into the running VM and
when resuming saved state; the hypercall MSR is partition-wide, and once
locked the hypervisor seems to refuse any write to it, even of its own
value, so CPU 0 of a running VM and CPU 1 after CPU 0 set it failed
alike. A locked hypercall value WHP refuses is written unlocked and then
locked (if only the unlocked write is taken, it stays unlocked, with a
note); a refused VP runtime is left counting from its value (a note).
Before a load changes anything each CPU checks what it can without a
write (SnapHvOps.try_cpu: a hypercall MSR the running guest locked with
another value - a snapshot from another boot of the guest - cannot be
changed, and the load is refused with nothing changed; a reset makes a
fresh partition). A CPU that refuses its state partway stops the machine
as crashed, naming the CPU and the refused register, and the message says
that the snapshot file is unchanged. `VSLOP_DEBUG=hyperv` logs every
synthetic register at a load: the value before, the snapshot's and WHP's
answer ("already: not written", "taken", "refused (0x...)"), and each
state block's answer. The format (docs/VM_FORMAT.md "Machine state
files"): format 6, written only with `-hyperv` on, so every other snapshot
stays format 5 and loads in older vslops. A load is refused, changing
nothing, when the snapshot's `-hyperv` features differ from the running
machine's (none, or another list: `on` gives what the host offers, so the
same VM on another host may differ). A snapshot file is untrusted: each
MSR must be one the features bring, with the reserved bits the guest's own
write could not set clear (an unmasked SINT below vector 16, a page MSR's
bits 11:1, a direct-mode timer without `stimer-direct` are refused), each
block at most 4 KB (the pages exactly 4 KB), the blocks only from WHP. The
WHP state types and register numbers are the Windows SDK's and mingw-w64's
(checked against mingw-w64 master, 2026-12); the calls are looked up at run
time, and a Windows without `WHvGetVirtualProcessorState` refuses the
snapshot (with synic or stimer on) rather than losing the timers.
Tested on KVM (`tests/test_hyperv_linux.sh`): a Linux guest on the Hyper-V
clock (`hyperv_clocksource_tsc_page`) and synthetic timers (stimer0's clock
events, the HVS interrupts), 2 CPUs, saved, run on and loaded back, and
loaded into a vslop started afresh: the clock goes on from the saved time
and the timers fire on both CPUs. Without the reference time the fresh
guest's clock stood still for as long as it had run before the save;
without the MSRs it hung.

## Bench experiment

Needs the owner's Windows host, a Windows 11 VM in vslop-manager's library
with the guest agent installed (`vslop-agent.exe`, started at logon), and `vslop.exe` 0.4 or later.

1. Capability check (no guest):
   `vslop.exe -hyperv relaxed,vpindex,time,synic,stimer,frequencies -fda build\bootdemo.img`
   Pass: the line `vslop: Hyper-V enlightenments: relaxed,vpindex,time,synic,stimer,frequencies (WHP synthetic features 0x... of 0x...)`;
   the second number is what this Windows offers - write it down. A
   refusal names what is missing.
2. Windows 11 boots with it, then without:
   `vslop.exe -config "%USERPROFILE%\vslop VMs\Win11\vm.cfg" -hyperv on`
   (`set VSLOP_DEBUG=hyperv` first to log the CPUID leaves Windows reads).
   Pass: it reaches the desktop; in the guest
   `Get-CimInstance Win32_ComputerSystem | select HypervisorPresent` is True,
   `systeminfo` says "A hypervisor has been detected". Then the same
   without `-hyperv`: HypervisorPresent False, as before.
3. Measure (copy `tools\hyperv_bench.ps1` into the guest first, e.g. with
   the VM window's Devices > Send files): on the host
   `powershell -ExecutionPolicy Bypass -File tools\hyperv_bench.ps1 -Vslop build\vslop.exe -Config "%USERPROFILE%\vslop VMs\Win11\vm.cfg" -Modes off,on -Runs 2`
   and, while each run settles, in the guest
   `powershell -ExecutionPolicy Bypass -File hyperv_bench.ps1 -Guest -Label off` (or `on`).
   Each run prints one line (boot to the agent, vslop.exe's CPU at idle over
   60 s); the guest line has HypervisorPresent, the performance counter's
   frequency (10 MHz = the hypervisor's reference time), the timer
   resolution and the guest's own CPU load. Paste them into
   docs/BENCH_REPORTS.md.
4. With `-smp 2` and with `-nested` once each (`-Modes on`): boots, and
   whether VBS still comes up (`msinfo32`, "Virtualization-based security").
5. Snapshots with `-hyperv on` (0.6.5): in vslop-manager's Snapshots window
   (it must not say "not possible"), take a live snapshot at the desktop,
   use the guest a minute, restore it: the desktop comes back, the clock in
   the taskbar goes on from the snapshot's time (then the agent's clock
   sync puts it right), the mouse and typing work, a video plays smoothly.
   Then Save state, close vslop-manager, start the VM again (a cold start):
   it resumes at the desktop the same way. Then once under load (a video
   playing, or `winsat cpu -xtime 60` running): take and restore; the
   program goes on. A failure prints "vslop: snapshot: ... refused
   (0x...)" in the VM's log: note the line. Run this step with
   `VSLOP_DEBUG=hyperv` set (vm.cfg's environment or the console) and
   keep the "hyperv: snapshot" lines: each synthetic register's value
   before, the snapshot's, and whether Windows took it.

What would settle QUESTIONS.md 14: which features this Windows offers; that
Windows 11 boots with each; whether idle CPU and boot time get better; and
whether `on` can become the default for the Windows 11 preset.
