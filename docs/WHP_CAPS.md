<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Which WHP features does this Windows have for VMBus and GPU-PV?

This probe settles unknown **U2** of docs/GPUP_STUDY.md (branch
`study/gpup`). A user-mode VMBus, and the GPU-PV device on top of it, need
these WHP features: hypercall exits, the hypervisor's SynIC, posting SynIC
messages, signalling SynIC events, notification ports, triggers, and
`WHvMapGpaRange2`. They are all in the Windows SDK, but nobody has said
which Windows builds have them. The probe asks this Windows directly and
tries each one. No host kernel driver is involved, and none is proposed
(owner's rule).

**State: written and built, not yet run on Windows.** Here it was compiled
with MinGW-w64, and its WHP tables were checked against mingw-w64 master's
`winhvplatformdefs.h` (`-check-header`: 209 bit names, every code and
struct layout, no mismatch). Under Wine it starts, prints `-h`, and does a
full run that reports every WHP function as missing (Wine has no WHP). It
also ran under Wine against a stand-in WinHvPlatform.dll, once with every
call succeeding and once with every call failing, to go through every path.
No WHP result exists yet.

## What the program does

`tools/probe/whp_caps.c` is one file with no dependencies. It loads
`WinHvPlatform.dll` and `WinHvEmulation.dll` from System32 when it runs.

1. **System.** It prints the CPU, the Windows version and build
   (`RtlGetVersion`, plus DisplayVersion and UBR from the registry), and
   whether the process is elevated. It also prints whether the Windows
   hypervisor is running: CPUID.1:ECX bit 31, and CPUID 40000000h's vendor
   string (`Microsoft Hv`) with leaves 40000001h-40000006h.
2. **Exports.** It looks up each of the 70 WHP exports with
   `GetProcAddress`. Each line says `yes` or `MISSING`, plus a tag: `U2`
   (named in U2), `vmbus`, `vpci`, `base` (vslop already uses it), or
   nothing. A missing export is reported and never stops the program.
3. **Capabilities.** It calls `WHvGetCapability` for every code: features,
   extended VM exits, the exception and MSR exit bitmaps, GPA populate
   flags, scheduler features, processor vendor, features and banks, CLFLUSH
   size, XSAVE features, processor and interrupt clock frequencies,
   frequency cap, synthetic processor features, perfmon features, physical
   address width, and the 17 VMX codes (on AMD these are refused). For each
   one it prints the HRESULT, the raw bytes, and the bits that are set. A
   `*` marks a bit the study needs. "study bits NOT set" lists the `*` bits
   that are missing.
4. **Tests on a partition.** These make one partition with one vCPU and
   64 KB of RAM. No guest code ever runs.
   - The partition gets the local APIC (x2APIC, or xAPIC if x2APIC is
     refused), the synthetic features a VMBus host needs (SynIC, synthetic
     timers, hypercall page, VP index, signal events, and so on, limited to
     what step 3 offered), and the extended exits for hypercalls, unknown
     SynIC connections, MSRs and CPUID. Each property is then read back,
     because what was accepted is what counts.
   - `WHvMapGpaRange2` is tried over a fresh `VirtualAlloc` range three
     times: with `GetCurrentProcess()`, with a real handle to this process
     that has all access, and with a handle that has only the VM rights
     (`PROCESS_VM_OPERATION/READ/WRITE` and `QUERY_INFORMATION`). The real
     handles show what a helper process's handle would need.
   - **SynIC, end to end, without a guest.** The probe writes the guest OS
     id and the hypercall MSR from the host, and then checks that the
     hypervisor wrote the hypercall page into guest RAM. Next it turns SynIC
     on from the host (SCONTROL, SIMP, SIEFP, and SINT2 unmasked), posts a
     SynIC message on SINT2 and looks for it in the SIMP page, and signals
     event flag 5 on SINT2 and looks for the bit in the SIEFP page. SINT2 is
     the SINT VMBus uses.
   - Notification ports: an event port on connection 2 (VMBus's event
     connection), with its preferred-VP property set, and a doorbell port
     on 4 bytes at 256 MB. Each one is created and then deleted.
   - Triggers: a SynIC-event trigger (updated once) and an interrupt
     trigger (vector 30h). Each one is created and then deleted. The probe
     does not fire them, because that needs a running guest to observe it.
   - For comparison, the older `WHvRegisterPartitionDoorbellEvent` that
     vslop already uses.
   - VPCI, once each, with arguments that must be refused:
     `WHvAllocateVpciResource` for a PnP id that no device has, and
     `WHvCreateVpciDevice` with no resource. Then the
     `AllowDeviceAssignment` property on a second partition that is never
     set up. No device is touched, and administrator rights are never
     needed.
5. **Results and U2.** A table of every test with PASS, FAIL, FAIL*
   (expected to fail: the VPCI calls), MISSING (not exported) or SKIP (an
   earlier step failed), each with its exact HRESULT. Then the U2 summary
   and a one-line verdict.

The program touches only its own process: its own partitions, its own
memory, and its own process handle. Everything is unmapped and deleted
before it ends. The one exception is the event handle that
`WHvCreateTrigger` returns. Its ownership is not documented, so it is left
open until the program exits a moment later. The program needs the Windows
feature "Windows Hypervisor Platform", which vslop needs anyway. Run no
vslop VM at the same time.

What it does not test: a hypercall exit that really fires, a notification
port that receives a guest's signal, and a trigger that is fired. Each of
those needs guest code that runs. They are the next probe, if this one
passes.

## How to run it (owner)

You need one file: `build\whp_caps.exe` (about 540 KB) from the branch
`study/whp-caps`. Build it with `make probe-whp-caps`, or copy the one
that is already built.

1. Copy `whp_caps.exe` to a folder, for example `C:\vslop-test`.
2. Open PowerShell in that folder. In Explorer, open the folder, then
   File > Open Windows PowerShell, or Shift + right-click > "Open
   PowerShell window here". A normal PowerShell is enough; do not use
   "Run as administrator".
3. On the desktop PC run:

       .\whp_caps.exe -o caps-pc.txt

   On the laptop run:

       .\whp_caps.exe -o caps-laptop.txt

   It should take a second or two. Everything appears on the screen and is
   written to the named file. The program refuses to overwrite a file
   that already exists, so for a second run pick a new name, for example
   `caps-pc-2.txt`.
4. Send the text files back, or paste them into a bench report.

If something goes wrong:
- "WinHvPlatform.dll: NOT FOUND": turn on the Windows feature "Windows
  Hypervisor Platform" and reboot.
- "hypervisor present: NO" in the capabilities: the hypervisor is off
  (`bcdedit /set hypervisorlaunchtype auto`, then reboot).
- `WHvCreatePartition` FAIL: close vslop and any other VM program, then try
  again.

## How to read the result

| Line | What it means for GPU-P |
|---|---|
| `WHvMapGpaRange2 ... yes` and the MapGpaRange2 rows PASS | The bridge can map a helper process's memory (Lock2 pointers, fence pages) into the guest without copying it (study section b). The "VM rights only" row shows whether a narrow handle is enough for a sandboxed helper. If only "all access" passes, the helper needs a full handle. |
| ExtendedVmExits `*HypercallExit` set, and "read back extended exits" shows it | vslop gets the guest's hypercalls that the hypervisor does not handle itself, such as HvPostMessage for VMBus channel messages. Without this there is no VMBus. |
| `*UnknownSynicConnection` | vslop hears about a guest HvSignalEvent on a connection that no notification port has. This is useful for debugging and for lazy port setup. |
| `*X64MsrExit`, `*X64CpuidExit` | vslop already uses these. They are listed because a VMBus host adds MSRs and CPUID leaves. |
| Features `*LocalApicEmulation`, LocalApicEmulationMode rows | The hypervisor's SynIC delivers through its own local APIC, which vslop already uses with `-hyperv`. |
| Synthetic `*AccessSynicRegs`, `*AccessHypercallRegs`, `*AccessVpIndex`, `*SignalEvents` | The guest gets SynIC, the hypercall page, VP indexes and HvSignalEvent. These are the four that VMBus cannot do without. `*AccessSyntheticTimerRegs` and `*AccessPartitionReferenceCounter` are what Windows guests expect beside them. |
| "hypercall page" PASS | The hypervisor writes the hypercall page for this partition. The first bytes are the call instruction: `0F 01 C1` (Intel VMCALL) or `0F 01 D9` (AMD VMMCALL). |
| "SynIC registers set from the host" PASS | vslop can set and restore SynIC state itself. Snapshots of a VMBus guest need this. |
| PostVirtualProcessorSynicMessage PASS, "the message arrived" | Host-to-guest VMBus messages (offers, open results, GPADL replies) work. If the call returns S_OK but the message is "not there", it may be queued until the vCPU runs. That is still a yes for the API. A refusal (FAIL) is a no. |
| SignalVirtualProcessorSynicEvent PASS, "flag ... set" | Host-to-guest ring signals work without a trigger. |
| CreateNotificationPort (event) PASS | Guest-to-host VMBus signals (HvSignalEvent) reach a host event without a VM exit. |
| CreateNotificationPort (doorbell) PASS | The newer form of vslop's doorbells. |
| CreateTrigger (SynIC event) PASS | vslop (or a helper process) can signal the guest by setting an event handle, without calling WHP. This is how a GPU fence wait in a helper could wake the guest cheaply. |
| VPCI rows (FAIL*) | Only the HRESULT matters. E_ACCESSDENIED or "not found" means the API is there but needs a real device or rights. `VirtualPciDeviceSupport` in Features says whether the hypervisor has vPCI at all. This matters only if the 1414:008E device has to arrive on a vPCI bus (U1). |
| ProcessorClockFrequency, InterruptClockFrequency | For the record. vslop's Hyper-V clock already uses them. |
| U2 verdict | "everything the study asks of WHP works here", or which line said NO. |

## Results

Fill in from the two runs. "-" = not run yet.

| Line | AMD Ryzen 7 7800X3D desktop (Windows 11) | Intel i5-8250U laptop |
|---|---|---|
| Windows build (and UBR) | - | - |
| CPUID 40000000h vendor | - | - |
| HypervisorPresent | - | - |
| exports present (of 70) | - | - |
| MapGpaRange2, CreateNotificationPort, CreateTrigger, PostVirtualProcessorSynicMessage exported | - | - |
| ExtendedVmExits raw | - | - |
| HypercallExit / UnknownSynicConnection offered | - | - |
| SyntheticProcessorFeaturesBanks raw | - | - |
| SynIC / SignalEvents offered | - | - |
| Features raw (LocalApicEmulation, VirtualPciDeviceSupport) | - | - |
| LocalApicEmulationMode set | - | - |
| synthetic features accepted (read back) | - | - |
| extended exits accepted (read back) | - | - |
| MapGpaRange2: pseudo / all access / VM rights only | - | - |
| hypercall page written (first bytes) | - | - |
| SynIC registers from the host | - | - |
| PostVirtualProcessorSynicMessage (arrived?) | - | - |
| SignalVirtualProcessorSynicEvent (flag set?) | - | - |
| notification port: event / doorbell | - | - |
| trigger: SynIC event / interrupt | - | - |
| older doorbell event | - | - |
| AllocateVpciResource HRESULT | - | - |
| CreateVpciDevice HRESULT | - | - |
| AllowDeviceAssignment HRESULT | - | - |
| U2 verdict | - | - |

## Sources

- WHP declarations, mingw-w64 master (read 2026-12-28; they follow the
  Windows SDK's):
  https://raw.githubusercontent.com/mingw-w64/mingw-w64/master/mingw-w64-headers/include/winhvplatform.h ,
  https://raw.githubusercontent.com/mingw-w64/mingw-w64/master/mingw-w64-headers/include/winhvplatformdefs.h
- SynIC registers, the message layout and HV_STATUS codes: Microsoft's
  Hypervisor Top-Level Functional Specification, and Linux
  `include/hyperv/hvgdk_mini.h`.
- The study: docs/GPUP_STUDY.md on `study/gpup`; the sibling probe:
  docs/WHP_GPU_MAP.md on `study/whp-gpu-map`.
