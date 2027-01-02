<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# GPU-PV phase 1: a VMBus host and a GPU-PV device that logs

Written 2026-12-28. **Not yet run on Windows.** What has run is named
in each section: the unit tests and the fuzz target on Linux.
docs/GPUP_STUDY.md (branch `study/gpup`) is the study this plan follows.
It settled what GPU-PV needs and listed the unknowns U1-U5. The owner's
WHP probe results (docs/WHP_CAPS.md, branch `study/whp-caps`; AMD
7800X3D, RTX 3080, Windows build 26300) are the starting point:

- WHP accepts the synthetic features 0x200401FB. That covers SynIC, the
  hypercall page, the VP index and SignalEvents (bit 29).
- WHP accepts the extended exits 0x423: CPUID, MSR, HypercallExit and
  UnknownSynicConnection.
- `WHvPostVirtualProcessorSynicMessage`, `WHvSignalVirtualProcessorSynicEvent`,
  notification ports, triggers and `WHvMapGpaRange2` all return S_OK.
- When the probe wrote the hypercall MSR from the host, the page in the
  probe's own RAM stayed empty (see "The hypercall page" below).
- `whp_gpu_map.exe` mapped host Vulkan memory of every type into a guest.

Phase 1 is the first milestone the study suggests: the VMBus core, plus a
GPU-PV device that offers the two channels and **logs** every message the
Windows guest sends. It calls no D3DKMT function and needs no host driver
or administrator rights. It is off by default.

## Switching it on

    set VSLOP_DEBUG=gpup
    vslop.exe ... -hyperv on

`VSLOP_DEBUG=gpup` asks for it. `-hyperv` must give the guest `synic`.
WHP must also offer SignalEvents and HypercallExit. If one is missing,
vslop prints one line saying which, and the machine runs as it would
without the switch. It is a debug switch, not an option, so phase 1 adds
nothing to the option table, vm.cfg or the manager, and needs no CHANGELOG
entry. It becomes an option when the device does something useful.

## Where the code lives

| File | What |
|---|---|
| `src/dev/vmbus.c` + `.h` | The VMBus host: the channel-management protocol, GPADLs, ring buffers and the two hypercalls. Machine code: no host or hypervisor calls. |
| `src/dev/dev_gpupv.c` + `.h` | The GPU-PV device: two channels on the bus. It decodes and logs each message, and gives the minimum answer. |
| `src/dev/dev_vpci.c` + `.h` | Phase 1b: the VMBus PCI bus (a third channel) with one function, 1414:008E, whose configuration space names the vGPU channel. |
| `src/dev/dev_acpi.c` | With the bus on: `\_SB.VMOD` (ACPI0004, with the IoSpace window in its `_CRS`) holding `VMBS` (`_HID "VMBus"`). That is where Windows' vmbus.sys and Linux's hv_vmbus look for the bus. |
| `src/core/machine.c` | One row: `gpupv_register`, `vmbus_reset`, `vmbus_poll`. |
| `src/core/vslop_snap_dev.c` | A snapshot is refused while the bus is on. |
| `src/vslop.c` | WHP: SignalEvents, the hypercall exit, the exit handler, and the two delivery calls (looked up at run time). |
| `src/vslop_kvm.c` | KVM: one note that the bus is for Windows hosts in phase 1. |

The bus talks to the platform through two function pointers (`VmbusOps`):
post a 256-byte SynIC message to a CPU's SINT, and set an event flag on a
CPU's SINT. The platform installs them once it has set the partition up
for them. Without them the bus stays off. The unit test installs fakes.

## How VMBus maps onto WHP

| VMBus needs | WHP gives (probe: S_OK) | In phase 1 |
|---|---|---|
| SynIC in the guest (SIMP, SIEFP, SINTs, EOM) | the hypervisor's SynIC with `-hyperv synic` (bank bit 4) | the hypervisor's, untouched |
| The hypercall page | the hypervisor's (bank bit 7, part of every `-hyperv`) | untouched (see below) |
| Guest -> host messages: HvPostMessage (0x5C) to connection 1 or 4 | HypercallExit (extended exit bit 5): the hypervisor sends calls it does not handle itself to the VMM | `WHvRunVpExitReasonHypercall` -> `vmbus_hc_post_message()` |
| Guest -> host ring signals: HvSignalEvent (0x5D) to a channel's connection id | the same exit; also notification ports | the hypercall exit. Notification ports, which avoid the exit, come in phase 2 |
| Host -> guest messages (offers, replies) on SINT 2 | `WHvPostVirtualProcessorSynicMessage` | a queue of 64 messages, retried from the poll while a slot is busy |
| Host -> guest ring signals: event flag = relid on SINT 2 | `WHvSignalVirtualProcessorSynicEvent` (bank bit 29, SignalEvents) | called directly. Triggers, which avoid the call, come in phase 2 |
| GPADLs and ring buffers | guest RAM, read and written by vslop | `core/guest_mem.h`, page by page through the GPADL's page list |
| IoSpace (the guest's `SETIOSPACEREGION` range) | `WHvMapGpaRange2` of a helper's memory (phase 2+) | only declared in ACPI and logged |

The hypercall exit gives RCX (call code, fast bit, rep count), RDX and R8
(input and output GPA, or fast input) and XMM0-5. vslop writes the
result to RAX and moves RIP past the instruction. The hypervisor already
handles a call made outside ring 0 (it injects #UD). vslop also refuses one
that reaches it, with HV_STATUS_ACCESS_DENIED. A code vslop does not know
gets HV_STATUS_INVALID_HYPERCALL_CODE, and a rate-limited note is printed.

### The hypercall page

The probe wrote GuestOsId and the hypercall MSR from the host, and the page
in the probe's buffer stayed empty. The likely reason: on Hyper-V the
hypercall page, and also SIMP and SIEFP, are *overlay* pages. The
hypervisor maps its own page over that guest-physical address, and the
RAM behind it is not written. The guest sees the overlay. The VMM's view
of RAM does not. If that is right, the guest's own MSR write gives it a
working page, and vslop must never write those pages itself. Phase 1
leaves them alone. The owner's test settles it: with `-hyperv on` and no
`gpup`, Windows 11 must reach the desktop (docs/HYPERV_ENLIGHTENMENTS.md,
bench step 2). If it hangs at the logo or bug-checks at the first
hypercall, the page is empty, and phase 1b would have to emulate the
hypercall MSR. That means leaving AccessHypercallRegs out, so that the
MSR write exits to vslop, writing VMCALL/VMMCALL + RET into the page, and
catching every hypercall through the exit.

### KVM

KVM emulates SynIC (`KVM_CAP_HYPERV_SYNIC2`, which vslop already turns on
with `-hyperv synic`) and leaves HvPostMessage and HvSignalEvent to user
space (`KVM_EXIT_HYPERV_HCALL`). But KVM has no call that posts a message.
The VMM must write the message into the guest's SIMP page itself. It learns
where that page is from `KVM_EXIT_HYPERV_SYNIC`, and on EOM it must check
the slot again. It then raises the SINT through an `KVM_IRQ_ROUTING_HV_SINT`
GSI route. That route would sit in the GSI routing table vslop's own I/O
APIC and MSIs use. QEMU's hw/hyperv does exactly this. It is possible, but it
is its own piece of work (about 2-3 agent-days), and it would only help
Linux guests: GPU-PV needs D3DKMT, which only a Windows host has. So in
phase 1 the bus is off on KVM. vslop prints one note when `gpup` is asked
for. The Linux guest test is ruled out anyway: the test kernel (Alpine
6.6.134-virt, `build/test-vmlinuz`) builds hv_vmbus as a module, and the
test initramfs has no modules. Loading modules is also what crashes
guests on this development VM (AGENTS.md "Known gaps").

### Snapshots

`snapshot save`, live snapshots and Save state are refused while the bus is
on: "GPU-PV logging (VSLOP_DEBUG=gpup) is on: the VMBus state cannot be
saved yet". A snapshot would need the connection, the GPADLs (their page
lists), each channel's ring indexes and the queued messages. The SynIC
pages are already saved with `-hyperv` (format 6). This can come once the
device does real work. Until then the refusal costs nothing.

## The VMBus core (src/dev/vmbus.c)

Versions accepted: 6.0, 5.3, 5.2, 5.1, 5.0, 4.1, 4.0 and 3.0 (Windows 8.1).
The guest asks for its newest first and steps down on a "not supported"
reply. Windows 11 starts at 6.0 (test30). From 5.0 on, vslop answers with
message connection id 4 (before 5.0 the reply's word holds the version).
From 6.0 on the reply carries one more word, the features granted: none
yet (the guest asks for them in INITIATE_CONTACT's feature flags).
Messages go to the CPU the guest named (`target_vcpu`) and to SINT 2. As
Hyper-V does (OpenVMM's vmbus_server, read 2026-12-28), the guest's SINT
and VTL fields count only in the 56-byte INITIATE_CONTACT that carries a
client id: Windows 11 sends 40 bytes with SINT 0, and SINT 0 is not
enabled (test30: HV_STATUS_INVALID_SYNIC_STATE on every post).
Every accepted version signals a channel with HvSignalEvent on its own
connection id, and host -> guest with the channel's event flag in the
SIEFP page. Older versions (Windows 7 and Server 2008) use the interrupt
page instead, which phase 1 does not implement, so they are refused, as
is any version not in the list. Monitor pages are not offered (no
monitor id in the offers).

Messages handled (Linux `hyperv.h` numbering): INITIATE_CONTACT (14) ->
VERSION_RESPONSE (15); REQUESTOFFERS (3) -> one OFFERCHANNEL (1) per
channel, then ALLOFFERS_DELIVERED (4); GPADL_HEADER (8) and GPADL_BODY (9)
-> GPADL_CREATED (10); OPENCHANNEL (5) -> OPENCHANNEL_RESULT (6);
CLOSECHANNEL (7); GPADL_TEARDOWN (11) -> GPADL_TORNDOWN (12); MODIFYCHANNEL
(22) -> MODIFYCHANNEL_RESPONSE (24) from 5.3 on; UNLOAD (16) ->
UNLOAD_RESPONSE (17). RELID_RELEASED (13) and TL_CONNECT_REQUEST (21) are
logged and ignored. Anything else is logged and dropped.

Offers: `chn_flags` 0, `is_dedicated_interrupt` 1, no monitor id (the
guest signals with HvSignalEvent), connection id 0x10000 + relid. The
global GPU-PV channel offers `mmio_megabytes` 1024.

Ring buffers, as the Linux guest lays them out: the GPADL named in
OPENCHANNEL holds the guest -> host ring in pages [0, off) and the host ->
guest ring in pages [off, n), where off is `downstream_ringbuffer_pageoffset`.
Each ring starts with a 4 KB header (write index, read index, interrupt mask,
pending send size, feature bits), followed by its data. vslop keeps its own
copy of the index it owns (the read index of the incoming ring, the write
index of the outgoing one). It writes that copy out and never reads its own
index back. It reads the guest's index once per pass and checks it (below
the data size, 8-byte aligned). A packet is a 16-byte descriptor (type,
data offset/8, length/8, flags, transaction id), its data padded to 8
bytes, and an 8-byte trailer (the start index << 32). vslop signals the
guest after a write when the guest has not masked interrupts and had read
everything before it. After reading, it signals when that read moved the
free space past the guest's `pending_send_sz`. Those are the rules the
Linux guest itself uses (`hv_need_to_signal`, `hv_pkt_iter_close`).

### Bounds (all hostile input; AGENTS.md security rules)

| What | Bound | On violation |
|---|---|---|
| Message payload | 240 bytes (the SynIC limit); each type's minimum length | hypercall gets HV_STATUS_INVALID_PARAMETER, or the message is logged and dropped |
| HvPostMessage input | 8-byte aligned, may not cross a page, in RAM | HV_STATUS_INVALID_ALIGNMENT, HV_STATUS_INVALID_PARAMETER |
| Connection ids | messages to 1 or 4 only, events to an offered channel's id | HV_STATUS_INVALID_CONNECTION_ID |
| Channel ids (relid) | 1..4, offered | the message is dropped (logged) |
| CPU numbers (`target_vcpu`, `target_vp`) | below `-smp` | refused (version "not supported", open status failure) |
| GPADLs | 128 at once; ids unique and not 0; ranges 1..16; each range offset < 4096 and count > 0; 65536 pages each, 262144 pages in all (2 MB of page lists); PFNs below 2^40 | GPADL_CREATED with a failure status, nothing kept |
| Rings | 2..2048 pages each (8 MB of data); a GPADL used for one open ring only; its pages must be RAM when read | OPENCHANNEL_RESULT failure; a channel whose ring turns bad is marked broken and goes quiet (logged once) |
| Packets | length >= 16, data offset 16..length, at most 128 KB + 4 KB (DXG_MAX_VM_BUS_PACKET_SIZE plus headers), all of it within what the guest wrote | the channel is broken |
| Work per signal | 64 packets or 1 MB, the rest from the poll | - |
| Host -> guest messages | 64 queued; each retried at most 100000 times | dropped with a log line |
| Log lines | the first 20000 messages in full, then counts only | - |

Guest memory is touched only through `core/guest_mem.h`. The ring
indexes go through `gm_ld32`/`gm_st32` on `gpa_ptr()`. Every guest structure
is copied once and checked in the copy. All of the bus's state is under the
device lock: hypercall exits come in under it, as do the poll and resets.

## The GPU-PV device (src/dev/dev_gpupv.c)

Two channels, with the class GUIDs from the study (Linux `hyperv.h`):

- global: `{dde9cbc0-5060-4436-9448-ea1254a5d177}`, instance
  `{5d5b0a1c-6f73-4c6f-8a70-76736c6f7031}`, mmio 1024 MB;
- vGPU: `{6e382d18-3336-4f4b-acc4-2b7703d4df4a}`, instance
  `{5d5b0a1c-6f73-4c6f-8a70-76736c6f7032}`.

U1 is answered (test31, below): Windows has no driver for the two
channels as VMBus devices. Phase 1b adds the VMBus PCI bus.

Each in-band packet is logged with its channel, sequence number, length,
transaction id and flags. The 20-byte command header is decoded:
`command_id`, `process`, `channel_type`, `async_msg`, `command_type` (named
from dxgvmbus.h: 1000-1022 global, 0-68 vGPU). The 16-byte extension header
(command offset, vGPU LUID) is decoded too, when it is there: interface
version 40 and up. Then the first 32 bytes after the header are printed in
hex. Only numbers and hex reach the terminal, never guest text.

Answers, only when the packet asks for a completion (flags bit 0): a
VM_PKT_COMP with the same transaction id and 64 bytes:
- SETIOSPACEREGION: STATUS_SUCCESS (the range is logged and kept for
  later);
- commands whose result starts with a handle (CREATEPROCESS, CREATEDEVICE,
  CREATECONTEXTVIRTUAL, CREATEPAGINGQUEUE, ESCAPE): all zeros, a null
  handle;
- everything else: STATUS_NOT_SUPPORTED (0xC00000BB), then zeros.
Async messages and completions from the guest get no answer. Phase 1c
(below) answers the adapter commands of the vGPU channel in their own
layout.

The DXGK offers carry channel flag 1 (enumerate as a device interface):
with it, test40, vrd opened the vGPU channel. `VSLOP_DEBUG=gpup,gpupdevnode`
offers them with flags 0 (a PnP device each, test31-test39);
`VSLOP_DEBUG=gpup,gpupnoglobal` leaves the global channel out.

## Phase 1b: the VMBus PCI bus (src/dev/dev_vpci.c)

**U1, answered by test31** (Windows 11, `VSLOP_DEBUG=gpup`, build c446b5b):
the guest booted, negotiated VMBus 6.0, took the offers, and PnP showed

    ACPI\VMBUS\0   "Microsoft Hyper-V Virtual Machine Bus"   OK
    ROOT\VID\0000                                            OK
    VMBUS\PowerDevice                                         OK
    VMBUS\{6E382D18-3336-4F4B-ACC4-2B7703D4DF4A}\{5D5B0A1C-6F73-4C6F-8A70-76736C6F7032}   Unknown, problem 28, 0xC0000490
    VMBUS\{DDE9CBC0-5060-4436-9448-EA1254A5D177}\{5D5B0A1C-6F73-4C6F-8A70-76736C6F7031}   Unknown, problem 28, 0xC0000490

Problem 28 with 0xC0000490 means no matching driver: nothing in the box
binds the DXGK channel GUIDs as devices, and no GPADL_HEADER or
OPENCHANNEL followed. The Windows path is the one Linux's dxgkrnl shows:
a PCI function 1414:008E on Hyper-V's VMBus PCI bus, found by the in-box
vpci driver; its configuration space names the vGPU channel.

**The bus.** A third channel, class `{44c4f61d-4444-4400-9d52-802e27ede19f}`
(Linux pci-hyperv.c's "PCI pass-through" class), instance
`{5d5b0a1c-6f73-4c6f-8a70-76736c6f7033}`, mmio 0 (no BARs). The protocol
(message base 0x42490000), as vslop answers it, every message logged:

| Guest -> host | vslop |
|---|---|
| QUERY_PROTOCOL_VERSION (Windows 11: 1.6, 1.5, ...) | 1.1-1.5 accepted (1.5 adds RESET_DEVICE), others STATUS_REVISION_MISMATCH (the guest steps down) |
| BUS_D0ENTRY (the configuration window's address) | accepted when page aligned and inside the VMBus MMIO window with 8 KB of room; the window is then trapped, and BUS_RELATIONS2 follows unsolicited |
| QUERY_BUS_RELATIONS | BUS_RELATIONS2 (1.3+) or BUS_RELATIONS: one function, 1414:008E, class 03/80/00, slot 0 |
| QUERY_RESOURCE_REQUIREMENTS | no BARs |
| RESOURCES_ASSIGNED / 2 / 3, RESOURCES_RELEASED | taken |
| POWER_STATE_CHANGE, RESET_DEVICE | taken |
| CREATE_INTERRUPT_MESSAGE / 2 / 3 | an x86 MSI address (0xFEE00000, the first CPU named) and data (the vector); the function raises none yet |
| DELETE_INTERRUPT_MESSAGE, EJECTION_COMPLETE | logged |
| READ_BLOCK, WRITE_BLOCK, anything else | STATUS_NOT_SUPPORTED |
| BUS_D0EXIT | the window is removed |

Host -> guest: BUS_RELATIONS(2), and PCI_EJECT from `vpci_eject()` (hot
removal, for later; tested). Anything before the version is refused.
Slots other than 0, vectors outside 0x10-0xFF, more than 32 vectors or
processors, CPUs past `-smp` are refused.

**The configuration window**: two pages the guest places in the VMBus
window. A 32-bit write at +0 selects the slot; +4 KB is that function's
configuration space (other slots read all ones). The function's space:
vendor 1414, device 008E, class 03/80/00, subsystem 1414:008E, no BARs or
capabilities (test37 changed this: see below), command register bits 0-2 writable. From Linux's dxgkrnl:
offset 192 the vGPU channel's instance GUID, 208 the DXGK interface
version (40; the guest writes the one it settles on), 212 the vGPU LUID
on read (0x7032) and the guest's capabilities on write, 220 the host's
capabilities (0). The VMBus window grew by 64 MB (now 2 GB) so the
configuration window has room next to the global channel's 1024 MB.

**The device id.** 1414:008E is what Linux's dxgkrnl binds ("virtual
render", next to 008A "compute accelerator"), and the study names the
same id for Hyper-V's GPU-P function. vslop logs it at start-up. Which Windows component binds it is the next unknown
(U1b): the hope is the in-box one that opens the DXGK channels; the
vendor's driver from HostDriverStore is phase 2.

**The direct offers stay.** Hyper-V offers both DXGK channels on the VMBus
as well: Linux binds the global channel by its class, and finds the vGPU
channel by the instance GUID the PCI function names. The two "Unknown"
devices in Device Manager are expected until a driver binds them.
`VSLOP_DEBUG=gpup,gpupnodirect` offers only the PCI bus, for comparison.

## Tests

- `tests/test_vmbus.sh` (+ `.c`, ASan + UBSan) runs the core and the
  device against a fake guest on the stub platform. It covers version
  negotiation (5.x accepted, 2.4 refused, a bad CPU refused), offers and
  ALLOFFERS_DELIVERED, a GPADL in one message and over two bodies, open,
  ring traffic both ways including wraparound, the interrupt mask, the
  pending send size, the work budget continued from the poll, the
  completions the device sends, close, teardown and unload. Hostile input:
  short and oversized messages, unknown relids, duplicate and zero GPADL
  ids, too many pages, PFNs outside RAM, rings that do not fit, indexes
  past the ring, a packet longer than the ring holds, a busy SynIC slot,
  hypercall inputs that are misaligned or cross a page.
- Fuzz target `vmbus` (`tests/fuzz/fuzz_vmbus.c`): hypercall inputs (slow
  at any page offset, fast), channel messages, guest memory writes (ring
  headers, ring data), framed packets, signals, polls, a busy SynIC slot,
  reset, the bus off and on; a canned GPADL + open gets it to the rings
  quickly. Beyond ASan and UBSan it checks that vslop's own ring indexes
  stay inside the ring and 8-byte aligned. Seeds in
  `tests/fuzz/corpus/vmbus/`; `tests/test_fuzz_repro.sh vmbus` replays them.
- The vPCI bus in the same test, against the same fake guest: version
  negotiation, the D0 entry's window refused outside the VMBus window,
  unaligned, running past its end or at 2^64 - 4 KB, BUS_RELATIONS2, the
  configuration space read through the window as dxgkrnl reads it
  (vendor/device, class, GUID at 192, version at 208, LUID at 212 after a
  caps write), read-only fields, other slots, resource requirements per
  slot, resources assigned, power states, the three CREATE_INTERRUPT forms
  with hostile vectors, processor counts and CPUs, unknown and short
  messages, 300 messages through the rings, EJECT and its completion, D0
  exit and channel close removing the window. The fuzz target drives
  relid 3 and the window as well (ops 11, 12).
- No KVM guest test (see "KVM").

## The owner's test on Windows (WHP)

Needs: `build\vslop.exe` from this branch, a Windows 11 VM in vslop-manager
(or its vm.cfg), and a console.

1. **Windows 11 with the enlightenments, without the bus** (if not done
   already: docs/HYPERV_ENLIGHTENMENTS.md, bench step 2):

       vslop.exe -config "%USERPROFILE%\vslop VMs\Win11\vm.cfg" -hyperv on

   Pass: the desktop comes up. Look for the line
   `vslop: Hyper-V enlightenments: ... (WHP synthetic features 0x... of 0x...)`.
   If it hangs at the logo, stop here and send the console text: see
   "The hypercall page".

2. **With the bus:**

       set VSLOP_DEBUG=gpup
       vslop.exe -config "%USERPROFILE%\vslop VMs\Win11\vm.cfg" -hyperv on 2> gpup.log

   First, the start line, one of:
   - `vslop: vmbus: on (VSLOP_DEBUG=gpup): hypercall exits, IoSpace at 0x... (1024 MB)`
     means everything was there;
   - `vslop: note: VSLOP_DEBUG=gpup: VMBus off: ...` says what was missing
     (synic, SignalEvents, HypercallExit, the delivery calls).

   Then, if Windows finds the bus (it should, from the ACPI device), in this order:
   - `vslop: vmbus: hypercall 0x5C (HvPostMessage) from CPU n` and later
     `vslop: vmbus: hypercall 0x5D (HvSignalEvent) from CPU n` (the first
     one of each code);
   - maybe once: `vslop: vmbus: extended hypercall 0x8001 (HvExtCallQueryCapabilities) from CPU n: not offered, answered HV_STATUS_INVALID_HYPERCALL_CODE`;
   - `vslop: vmbus: <- INITIATE_CONTACT version 6.0, CPU n, SINT field 0, VTL field 0, feature flags 0x... (40 bytes): messages on SINT 2`, then
     `vslop: vmbus: -> VERSION_RESPONSE 6.0: supported, message connection 4`;
   - if a message cannot be posted: at most three
     `vslop: vmbus: VERSION_RESPONSE to CPU n SINT 2 not delivered (try k): retried from the poll`
     lines, with the first failure's HRESULT
     (`WHvPostVirtualProcessorSynicMessage(CPU n, SINT 2) failed (0x...)`),
     one `vslop: vmbus: CPU n SynIC: SCONTROL 0x... (on|off), SIMP 0x... (on|off), SINT2 0x... (masked|unmasked), ...`
     line, and `... delivered after k tries` once it gets through;
   - `vslop: vmbus: <- REQUESTOFFERS`, two `-> OFFERCHANNEL relid ...`
     lines, `-> ALLOFFERS_DELIVERED`;
   - for each channel Windows binds: `<- GPADL_HEADER ...`,
     `-> GPADL_CREATED ...`, `<- OPENCHANNEL ...`, `-> OPENCHANNEL_RESULT ... status 0`;
   - `vslop: gpup: global #1 ...` or `vslop: gpup: vgpu #1 ...` lines: the
     GPU-PV messages themselves.

   In the guest, Device Manager (View > Devices by connection) should show
   "Microsoft Hyper-V Virtual Machine Bus" under ACPI, and maybe a new
   display device or an unknown device. If it does, run this in an
   administrator PowerShell in the guest:

       pnputil /enum-devices /connected /ids /drivers > C:\gpup-pnp.txt
       Get-PnpDevice -PresentOnly | Where-Object InstanceId -match 'VMBUS|1414' | Format-List InstanceId,HardwareID,CompatibleID,Status,Problem > C:\gpup-vmbus.txt

   Copy the two files to the host (the VM window's Devices > Send files
   works the other way; the agent's `files` or a shared folder works too).

3. **What to send back:** `gpup.log` (the whole file; it contains only
   numbers, message names and hex), the two text files from step 2, and what
   the guest did. Did it reach the desktop, hang, or bug-check (the stop
   code)? A snapshot from the manager is expected to be refused while the
   switch is on.

What each outcome means:

| Seen | Meaning | Next |
|---|---|---|
| no `hypercall 0x5C` line | Windows did not load vmbus.sys, or its HvPostMessage never reached vslop | check Device Manager for the bus. Maybe the ACPI ids, maybe HypercallExit does not cover HvPostMessage |
| INITIATE_CONTACT, all versions refused | Windows asks for a version vslop does not list | add it (the log names it) |
| offers sent, no GPADL_HEADER | no driver binds the GPU-PV class GUIDs directly | U1: the VMBus PCI bus / 1414:008E |
| only the global channel opens | as on Linux, the adapter comes from the PCI device | U1, the same |
| `gpup:` lines | the protocol starts. Each line is a message type in the Windows guest's own form | phase 2: answer QUERYADAPTERINFO, GETINTERNALADAPTERINFO, ... (U4 can be read from the log) |
| bug check in vmbus.sys | a protocol detail Linux's guest did not show | the stop code and the last vmbus lines |

## Phase 1b test on Windows (WHP)

The same commands as step 2 above (`set VSLOP_DEBUG=gpup`, `-hyperv on`,
`2> gpup.log`). Expected in the log, after the offers (now three, the
third `-> OFFERCHANNEL relid 3 vpci {44c4f61d-4444-4400-9d52-802e27ede19f} mmio 0 MB, connection 0x10003`):

    vslop: vmbus: <- GPADL_HEADER relid 3 ...      -> GPADL_CREATED relid 3 ... status 0x0
    vslop: vmbus: <- OPENCHANNEL relid 3 ...       -> OPENCHANNEL_RESULT relid 3 ... status 0x0
    vslop: vpci: PCI bus channel open (relid 3)
    vslop: vpci: <- QUERY_PROTOCOL_VERSION (0x42490013), 8 bytes, ...
    vslop: vpci: protocol 1.x: accepted          (maybe after STATUS_REVISION_MISMATCH for 1.5)
    vslop: vpci: <- QUERY_BUS_RELATIONS ...      -> BUS_RELATIONS2: 1 function, 1414:008E class 038000, slot 0
    vslop: vpci: D0 entry: configuration window at 0x...
    vslop: vpci: slot 0 resource requirements: no BARs
    vslop: vpci: slot 0 resources assigned (n MSI descriptor(s)): taken
    vslop: vpci: config write 0xD0 ... / 0xD4 ...    (if a dxgkrnl-like driver reads the space)

The order of the D0 entry and the relations may differ from Linux's.
Then, if a Windows driver binds the function and opens the DXGK channels:
GPADL/OPENCHANNEL on relid 1 and 2 and `gpup:` lines.

Expected PnP (`pnputil` and the `Get-PnpDevice` line from step 2, with
`'VMBUS|1414|VPCI|PCI\\VEN_1414'`): a new VMBus device for the
`{44C4F61D-...}` class bound to "Microsoft Hyper-V PCI Server" or similar
(vpci.sys), and under it `PCI\VEN_1414&DEV_008E&SUBSYS_008E1414&REV_00`.
Its status says the rest: OK with a Microsoft render driver (U1b
answered, the channels should open), or problem 28 (no in-box driver for
008E: then the guest needs the vendor's driver package, phase 2), or a
problem code from vpci (a protocol detail: send the vpci lines of the log).

### test33: the guest's signals

test33 (9bcd0e1) opened the vPCI channel (34-page GPADL, downstream page
17) and then nothing came: no `hypercall 0x5D` line, no
QUERY_PROTOCOL_VERSION, and Windows' boot slowed (vpci waiting). The
offer is right (monitor_allocated 0, a dedicated interrupt, connection id
0x10003), so the guest signals with HvSignalEvent, and WHP keeps that
hypercall to itself when no port exists for the connection id. Now each
open channel gets a notification port (`WHvCreateNotificationPort`, event
type, its connection id), whose event the poll checks; and the poll looks
at every open ring every 10 ms as a safety net, logging once when it
finds data no signal announced. Expected lines:

    vslop: vmbus: notification port for connection 0x10003: created (0x00000000)
    vslop: vmbus: channel 3 (vpci): guest signals on connection 0x10003 watched (notification port), the ring polled every 10 ms too
    vslop: vmbus: -> OPENCHANNEL_RESULT relid 3 openid 1 status 0x0
    vslop: vpci: PCI bus channel open (relid 3)
    vslop: vmbus: channel 3 (vpci): first guest signal through the notification port
    vslop: vpci: <- QUERY_PROTOCOL_VERSION (0x42490013), 8 bytes, ...

If instead `data found by polling the ring, not by a signal` appears, the
port did not catch the signal (the vPCI exchange still proceeds, at up
to 10 ms a message).

### test34: the relations

test34 (ba4778b): the notification port caught the guest's first signal,
wvpci started (Device Manager: OK), negotiated 1.4 after refusals of 1.6
and 1.5, sent BUS_D0ENTRY with the window at 0x407FFFE000, and then
nothing: Windows does not ask for the bus relations; Hyper-V sends them.
Now every completion is logged, 1.5 is accepted, and BUS_RELATIONS2
follows each D0 entry unsolicited. Expected next:

    vslop: vpci: protocol 1.6: STATUS_REVISION_MISMATCH
    vslop: vpci: protocol 1.5: accepted
    vslop: vpci: -> completion trans 0x...: status 0x0, 4 bytes
    vslop: vpci: <- BUS_D0ENTRY (0x42490007), 16 bytes, trans 0x... (completion asked)
    vslop: vpci: D0 entry: configuration window at 0x407FFFE000
    vslop: vpci: -> completion trans 0x...: status 0x0, 4 bytes
    vslop: vpci: -> BUS_RELATIONS2: 1 function, 1414:008E class 038000, slot 0
    vslop: vpci: <- QUERY_RESOURCE_REQUIREMENTS ...   slot 0 resource requirements: no BARs
    vslop: vpci: <- RESOURCES_ASSIGNED2 ...           slot 0 resources assigned (n MSI descriptor(s)): taken

and in PnP a `PCI\VEN_1414&DEV_008E&SUBSYS_008E1414&REV_00` child of
the Virtual PCI Bus.

### test35: the relations not taken

test35 (e96a6a1): the D0 completion and then BUS_RELATIONS2 went out,
and Windows did nothing more (no child device). Compared with OpenVMM's
vpci server (MIT; facts read 2026-12-29), vslop now: sends the relations
*before* the D0 completion; puts the bus instance's first GUID field as
the function's serial; answers QUERY_PROTOCOL_VERSION with 8 bytes
(status, then the version word 1.3, as OpenVMM); answers
RESOURCES_ASSIGNED(2/3) with the full reply (status, slot, the six memory
resources echoed, the MSI count, each MSI resource remapped to an x86
address/data in the request's element size: 16, 72 or 80 bytes); signals
after the unsolicited relations even if the guest is still reading; and
re-signals from the 10 ms look when host -> guest data sits unread with
interrupts on. Every host -> guest write is logged with the ring state:

    vslop: vmbus: -> ring 3: type 6, 64 bytes, write W -> W', guest read R, interrupt mask M: signalled | not signalled (...)
    vslop: vpci: -> BUS_RELATIONS2: 1 function, 1414:008E class 038000, slot 0
    vslop: vmbus: -> ring 3: signalled again (write W')
    vslop: vmbus: -> ring 3: type 11, 32 bytes, ...
    vslop: vpci: -> completion trans 0x1: status 0x0, 4 bytes

and once, if it happens:
`vmbus: channel 3 (vpci): host -> guest data left unread with interrupts on: signalled again`.

### test36: relations read, no child

test36 (25f587f): BUS_RELATIONS2 went first and was signalled, then the
D0 completion; no re-signal was needed, so the guest read both, and
still no PCI child. Checked against OpenVMM: its vPCI offer leaves
mmio_megabytes at 0, its D0 completion is a bare status, it sends
BUS_RELATIONS2 from 1.3 on and no second relations message, and it
serves configuration space only through the two-page window. So the
next run needs to see whether Windows touches the configuration space
at all. Now logged: the first 64 configuration window reads and writes
after each D0 entry (`vpci: config window read +0x1000 (4 bytes), slot
0: 0x8E1414`), and when the guest has read everything after an unasked
packet (`vmbus: <- ring 3: the guest has read everything (read N,
interrupt mask M)`). One change to try: the relations are sent once more
after the D0 completion (`vpci: relations again, after the D0
completion`); a bus driver compares relations with those it has, so a
repeat should change nothing if the first was taken.

Reading the next log: no config window lines means vpci never created
the child (the relations themselves were refused, or something before
them); config reads at +0x1000 returning 0x008E1414 and no child means
pci.sys/PnP refused the function after reading it; `unclaimed memory
read at 0x407FFFF000` lines would mean the window trap missed.

### test37: Status first

test37 (82b9a11): after the relations Windows selected slot 0 and read
the 16-bit Status register (configuration offset 6) twice, got 0, and
stopped. The window already served any size at any offset (byte by
byte); Status was really 0. The function now has a capability list:
Status 0x0010, the pointer at 0x34 -> power management (0x40, D0/D3hot)
-> PCI Express (0x50, version 2, endpoint, x16 at 8 GT/s) -> 64-bit MSI
(0x90, one vector), all below the DXGK fields at 192..223. Writes merge
through a per-bit mask (command, cache line, interrupt line, PMCSR
power state, PCIe device/link control, MSI enable, address, data); the
rest is read-only. Every configuration access is logged, up to 256
reads and 256 writes per D0 entry, so the next log shows each field
Windows reads next.

### test38: the Microsoft Virtual Render Driver

test38 (ce05f42): Windows walked the capabilities, created
`PCI\VEN_1414&DEV_008E&SUBSYS_008E1414&REV_00` and loaded its in-box
"Microsoft Virtual Render Driver" (vrd.inf, Display), which failed with
problem 43 (CM_PROB_FAILED_POST_START). On the way: QUERY_RESOURCE_RESOURCES
refused three times, a full configuration dump, RESOURCES_ASSIGNED3 with
one MSI, power D0, MSI programmed and enabled (0xFEE00000, data 0x52),
the DXGK interface version written back (40), then MSI off, D3,
resources released; no GPADL or OPENCHANNEL on relid 1 or 2.

Changes for test39: QUERY_RESOURCE_RESOURCES answered as OpenVMM does
(status, a partial resource list: version 1, revision 1, six empty BAR
descriptors); DXGK-area reads (0xC0..0xFF) logged apart, the general cap
at 1024; MSI enable/disable logged; one MSI raised after the interface
version write (does vrd wait for an interrupt?). Optional:
`VSLOP_DEBUG=gpup,gpupiface` (test40; the default since test41) offers the two DXGK channels with channel
flag 1 (enumerate as a device interface instead of a PnP device), in
case vrd finds its channel through an interface rather than a devnode.

### test39: a hang, then bug check 0x50

test39 (1a1364c), first run: Windows hung after the capability walk;
the log stopped with no further VMBus or vPCI line (a guest that stays in
WHvRunVirtualProcessor never let CPU 0 reach the VMBus poll). Second run:
bug check 0x50 (PAGE_FAULT_IN_NONPAGED_AREA) right after the 132-byte
answer to QUERY_RESOURCE_RESOURCES, so Windows does not read OpenVMM's
layout the way vslop sent it.

Changes for test40: QUERY_RESOURCE_RESOURCES refused again
(STATUS_NOT_SUPPORTED, as in test38); the VMBus poll also runs every
10 ms from the host timer thread; a line at most once a second per
channel while guest data sits unread (found by the look with no signal,
or left after a drain), with both rings' indices; the vPCI channel's ring
indices 2 s after the last configuration access when no message came;
HV status 0x19 named (HV_STATUS_OBJECT_IN_USE: the guest's message slot
still full, retried).

### test40: vrd speaks DXGK

test40 (8bc536b) with `VSLOP_DEBUG=gpup,gpupiface` (channel flag 1 on the
DXGK offers): vrd made a GPADL of 514 pages (2 MB rings) for relid 2 and
opened the vGPU channel. Its messages, all with the extension header
(vGPU LUID 4C6F6F73:5D5B0A1C, from the PCI function's configuration
space):

1. OPENADAPTER (14), 56 bytes, completion asked: interface version 0x2C
   (44), then the last compatible version and the guest adapter LUID.
   Answered STATUS_NOT_SUPPORTED (64 bytes; read as the result, that put
   0xC00000BB in the host adapter handle and zeros in the versions).
2. OPENADAPTER again (id 2), the same answer.
3. LOGEVENT (65), 72 bytes, no completion: words 0, 2, 0xC0000001
   (STATUS_UNSUCCESSFUL), zeros.
4. ADAPTERSTOP (30), 40 bytes, completion asked: STATUS_NOT_SUPPORTED.
5. CLOSECHANNEL, GPADL teardown; vPCI MSI off, D3, resources released;
   problem 43.

The global channel (relid 1) was never opened, and its devnode still
showed FAILED_INSTALL with flag 1. Linux's dxgkrnl opens the global
channel itself (process, IoSpace, sync objects across adapters); a
Windows guest's vrd went straight to the vGPU channel the PCI function
names. Whether Windows wants the global channel at all is open: test41
can compare `gpupnoglobal`.

## Phase 1c: the adapter commands (test41)

Still logging only, no D3DKMT and no host GPU. On the vGPU channel the
result layouts are Linux dxgvmbus.h's `*_return` structures (facts only):

- OPENADAPTER: 16 bytes - host adapter handle 0x40000040 (made up),
  STATUS_SUCCESS, interface version min(guest's, 40), last compatible 16.
  The request's versions and guest adapter LUID are logged.
- GETINTERNALADAPTERINFO: its full result, 712 bytes (704 below interface
  version 40), no status: device types, driver store copy mode, DDI
  version and flags all 0; host adapter LUID 4C6F6F73:5D5B0A1D (made up);
  description "vslop GPU-PV (phase 1c)" in UTF-16; instance id empty; host
  vGPU LUID = the vGPU's.
- QUERYADAPTERINFO: query type and private data size logged; answered
  STATUS_NOT_SUPPORTED followed by as many zero bytes as the guest's
  private data size (at most 64 KB; larger gets the 64-byte refusal).
- CLOSEADAPTER, ADAPTERSTOP: STATUS_SUCCESS.
- ISFEATUREENABLED: the feature id logged; STATUS_NOT_SUPPORTED, 64 bytes.
- LOGEVENT: no layout in dxgvmbus.h; its first eight words are logged,
  words that look like an NTSTATUS error named.
- the rest as in phase 1, and every packet's first 96 bytes in hex.

A completion shorter than the result makes Linux's dxgkrnl fail the call
(-EOVERFLOW) and a longer one is cut; the sizes above are exact, so a
wrong guess should fail the call, not overrun a buffer.

### test42: OPENADAPTER accepted, GETINTERNALADAPTERINFO not

test42 (35d21cb): OPENADAPTER (interface 44, last compatible 16, guest
adapter LUID 00000000:00005C8F) took the success answer; vrd then sent
GETINTERNALADAPTERINFO, got the made-up 712 bytes, and logged LOGEVENT
with word 1 = 5 (test40: 2), STATUS_UNSUCCESSFUL; then CLOSEADAPTER,
ADAPTERSTOP, close, problem 43. Word 1 looks like the step vrd failed
at; the log calls it "stage N?" (no source names it).

## Phase 2, step 1: the host adapter (test43)

GETINTERNALADAPTERINFO now describes a real host adapter (src/vslop.c,
whp_gpup_host(), once when the bus comes on). Read-only D3DKMT through
gdi32, looked up at run time, every NTSTATUS logged:
D3DKMTEnumAdapters2, then per adapter D3DKMTQueryAdapterInfo for
ADAPTERTYPE (15), DRIVERVERSION (13, the WDDM version: 3100 = WDDM 3.1),
GETSEGMENTSIZE (3), ADAPTERREGISTRYINFO (8, the adapter name) and
PHYSICALADAPTERPNPKEY (41, the hardware key), then D3DKMTCloseAdapter.
No device is made. The sandbox allows these: no Win32k lockdown, and
dynamic code is not involved.

The adapter: `VSLOP_GPUP_ADAPTER=HI:LO` (the LUID as logged), else the
render adapter (not software) with the most dedicated video memory. Into
the result:
- device types: from ADAPTERTYPE (post device -> bit 0, software -> bit 2,
  indirect display -> bit 8);
- DDI version: the DRIVERVERSION value (a guess: whether vrd wants that or
  a DXGKDDI_INTERFACE_VERSION is open);
- driver store copy mode, flags: 0 (no source names their values);
- host adapter LUID, the name (79 UTF-16 characters), the instance id
  (the hardware key after `\Enum\`); the vGPU LUID as before.
`VSLOP_GPUP_DDI`, `VSLOP_GPUP_TYPES`, `VSLOP_GPUP_COPY` and
`VSLOP_GPUP_FLAGS` (hex) override those four for experiments without a
rebuild. Debug variables, like VSLOP_DEBUG: no option yet.

### test43: the host adapter, still stage 5

test43 (0aac8a9): every D3DKMT query worked under the sandbox
(NTSTATUS 0). Host adapters: NVIDIA's display-only side (no render), an
AMD Radeon, the NVIDIA GeForce RTX 3080 (render and display, 10051 MB,
WDDM 3200) and the software adapter; the RTX 3080 was picked. The
guest's render device is now named "NVIDIA GeForce RTX 3080" (problem
43), but vrd fails at the same point with DDI 0xC80, 0xF003 and 0x10004:
LOGEVENT stage 5, STATUS_UNSUCCESSFUL. The guest's Start menu hung in two
of four runs.

Changes for test44:
- the instance id without the key's trailing `\Device Parameters`;
- the user-mode driver path (KMTQAITYPE_UMDRIVERNAME, D3D12 then D3D11)
  and from it the package's driver store folder, logged per adapter.
  GETINTERNALADAPTERINFO has no field for a path (dxgvmbus.h: device
  types, copy mode, DDI version, flags, LUIDs, description, instance id),
  and Linux's dxgkrnl reads neither driver_store_copy_mode nor the driver
  store: a WSL guest finds the files in /usr/lib/wsl/drivers, put there by
  the host's tooling. GETDRIVERSTOREFILE (53), READDRIVERSTOREFILE (54) and
  GETNEXTHARDLINK (55) exist as vGPU commands without a layout in
  dxgvmbus.h; the folder is kept for them. `VSLOP_GPUP_STOREPATH`
  replaces the folder name;
- LOGEVENT: every word, 16 a line;
- docs/GPUP_SETUP.md and tools/gpup-driverstore.ps1: the HostDriverStore
  copy, the Hyper-V GPU-P way, by hand.

### test45/46: stage 5 whatever the guessed fields

Every run: OPENADAPTER, GETINTERNALADAPTERINFO, LOGEVENT stage 5
(0xC0000001), CLOSEADAPTER, ADAPTERSTOP. Tried: copy mode 1 and 2, types
0x4001, flags 0x40, DDI 0xF003 and 0x10004, `gpupnoglobal` (the unknown
device went away: it was the global channel; vrd does not need it), and
the host's NVIDIA package in the guest's HostDriverStore with its
System32 files.

### The consistency set (test47)

Read again in Linux's dxgkrnl (dxgmodule.c, dxgvmbus.c, dxgkrnl.h), the
values that must agree:

| relation | source | before | now |
|---|---|---|---|
| vGPU channel instance GUID, first 8 bytes = host adapter LUID | dxgkrnl.h guid_to_luid(): "the host sets the lower part of the value to the host adapter LUID" | made up 4C6F6F73:5D5B0A1C | the host adapter's LUID |
| config 192 = the vGPU channel's instance GUID | dxgmodule.c dxg_pci_probe_device(), the adapter is matched to its channel by it | yes | yes |
| GETINTERNALADAPTERINFO host adapter LUID = that LUID | the same adapter | made up 5D5B0A1D | the same |
| config 212 (vGPU LUID) = GETINTERNALADAPTERINFO host vGPU LUID; the ext header's LUID | dxgmodule.c reads 212 into host_vgpu_luid; GETINTERNALADAPTERINFO replaces it; init_message() puts it in every ext header | 0x7032 vs 4C6F6F73:5D5B0A1C | both 00000000:00007032 (`VSLOP_GPUP_VGPU_LUID=HI:LO`) |
| config 208 interface version = OPENADAPTER's answer | dxgmodule.c negotiates at 208; OPENADAPTER carries it | 40, 40 | 40, 40 (`VSLOP_GPUP_IFVER`, e.g. 44) |
| config 220 host caps | dxgk_vmbus_hostcaps: bit 0 map_guest_memory | 0 | 0 (`VSLOP_GPUP_HOSTCAPS`) |

In test40-46 Windows' vrd put 4C6F6F73:5D5B0A1C, the instance GUID's
first 8 bytes, in its ext header, not config 212's 0x7032: each packet's
line now says whether its ext LUID is "the vGPU LUID", "the host adapter
LUID" or "neither".

A guest at interface 44 may expect a longer GETINTERNALADAPTERINFO than
dxgvmbus.h's 712 bytes (Linux stops at 40): `VSLOP_GPUP_GIAI_PAD=N` adds
N zero bytes (4096 at most); Linux's dxgkrnl takes a longer completion and
ignores the rest. The result is logged field by field as sent.

### The real host's values: tools/gpup-wsl-probe.py

WSL2 is a GPU-PV guest of the same host. `sudo python3
tools/gpup-wsl-probe.py > out.txt` inside WSL2 dumps, read-only: the
DXGK VMBus channels and their instance GUIDs (as LUIDs), the vPCI
function's configuration space with the DXGK fields at 192..223, the
adapters /dev/dxg reports (their LUID is the host adapter LUID the real
GETINTERNALADAPTERINFO returned), the host's answers to QUERYADAPTERINFO
for KMTQAITYPE 0-64, dxg kernel log lines and /usr/lib/wsl/drivers.
Linux's dxgkrnl keeps the rest of GETINTERNALADAPTERINFO (device types,
copy mode, DDI version, flags) to itself and logs them only in debug
builds: those stay unknown without a custom kernel. /usr/lib/wsl/drivers
is the host's DriverStore packages mounted into the guest, the WSL
counterpart of HostDriverStore.

## Phase 2: the sequence to serve

The message sequence a Windows guest's vrd sends, as far as the tests
show; each test41+ run extends it:

| step | message | answered (phase 1c) | seen in |
|------|---------|---------------------|---------|
| 1 | vPCI: version, D0 entry, relations, config space walk, RESOURCES_ASSIGNED3, power D0, MSI, DXGK interface version write | as phase 1b | test38 |
| 2 | VMBus: GPADL (514 pages), OPENCHANNEL on the vGPU channel | yes | test40 |
| 3 | OPENADAPTER (interface 44) | success, host handle | test40 (refused) |
| 4 | (on failure) LOGEVENT 2 / STATUS_UNSUCCESSFUL, ADAPTERSTOP, close | success | test40 |
| 5 | GETINTERNALADAPTERINFO | made up (test42, rejected: LOGEVENT stage 5); from the host adapter (test43) | test42 |
| 6 | next: QUERYADAPTERINFO, ... expected from Linux's order | see phase 1c | test43 |

Phase 2 serves each of these from the host's own adapter (D3DKMT on the
Windows host) instead of made-up values, in the order the guest asks.

## Open unknowns after phase 1b

- **U1** (answered): Windows binds neither DXGK channel as a VMBus device.
- **U1b**: which Windows component binds PCI 1414:008E on the VMBus PCI
  bus, and does it open the DXGK channels? Answered by the phase 1b test.
- **The vPCI protocol on Windows**: Windows 11's version, its order of D0
  entry and relations, and whether it wants BARs, a function description
  flag or a resource it does not get. The log shows each message.
- **The hypercall page** on WHP (above). Answered by step 1.
- **HvPostMessage / HvSignalEvent through HypercallExit**: does WHP hand
  them to the VMM when no port exists, or does it answer the guest itself
  (HV_STATUS_INVALID_CONNECTION_ID)? Answered by the first `hypercall
  0x5C` line. If it never comes, the next step is a notification port per
  connection id.
- **The busy SynIC slot**: what `WHvPostVirtualProcessorSynicMessage`
  returns while the guest has not yet sent EOM for the last message. vslop
  retries from the poll. The SintDeliverable exit (`WHvRegisterDeliverabilityNotifications`
  with a SINT bit) is the better way, in phase 2.
- **U2-U5** as in the study. U2 is settled by the probe. U3 is mostly
  settled by whp_gpu_map. U4 and U5 need phase 2.

## Reference: a real host's answers (WSL2 dump, 2026-12-29)

The dump kernel (tools/gpup-wsl-kernel/) ran in real WSL2 on Windows 11
24H2 (build 26100) with two host GPUs: an RTX 3080 (WDDM 3.2) and an AMD
Radeon iGPU. These are the values a real host sends, and vslop's
defaults now follow them (the VSLOP_GPUP_* overrides still apply):

| what | real host | vslop before | vslop now |
|---|---|---|---|
| vGPU channel instance GUID | the vGPU LUID in bytes 0..7, the rest zero (`{94e6d101-0000-0000-0000-000000000000}`) | host adapter LUID + vslop bytes | the vGPU LUID, the rest zero |
| vGPU LUID (config 0xD4, GIAI +704) | its own LUID per vGPU (0:1D1E694, 0:1D1E6FC: allocated in sequence) | 0:7032 | WHP: AllocateLocallyUniqueId; KVM: 0:7032 |
| config 0xD0 / 0xDC | 44 / 1 (map_guest_memory) | 40 / 0 | 44 / 1 |
| config 0xE0..0xFF | zero | zero | zero |
| PCI function | 1414:008E, subsystem 0000:0000, class 0x030200, rev 0, no BARs | subsystem 1414:008E, class 0x038000 | as the real one |
| vGPU offer | flags 0x1, mmio 0, no monitor (255), dedicated interrupt | the same | the same |
| global offer | instance {711DAD3A-73CE-468B-90A9-EDE6906841B2} (fixed: DXGK_PER_VM_VMBUS_CHANNEL_INSTANCE_ID; Linux prints it as 3aad1d71-ce73-8b46-...), flags 0x1, mmio 8192 MB | vslop's own instance, mmio 1024 | the fixed instance (VSLOP_GPUP_GLOBAL_INSTANCE, VSLOP_GPUP_GLOBAL_FLAGS), mmio 8192 (VSLOP_GPUP_IOSPACE_MB) |
| SETIOSPACEREGION completion | 8 zero bytes | 64 bytes | 8 |
| OPENADAPTER reply | handle 0x40000000, status 0, version 44 (to a guest that sent 40), last compatible 16 | 0x40000040, the lower version | 0x40000000, 44 |
| GIAI +0 device types | 0xC03 (NVIDIA, D3DKMT type 0x31B), 0xC00 (AMD, 0x2323) | from post/software bits only | post device -> 0x3, display -> 0xC00 |
| GIAI +4 copy mode | 1 | 0 | 1 |
| GIAI +8 DDI version | 0x11007 for both adapters (the host's, not the driver's WDDM 3200) | WDDM version (0xC80) | 0x11007 |
| GIAI +12 flags | 0x970 (NVIDIA: HW sched capable, state 2, VA-backed, async), 0x60 (AMD) | 0 | 0x60, + 0x110 when D3DKMT WDDM 2.7 caps say HW scheduling is supported |
| GIAI layout | 712 bytes: the fields above, description at +24, instance id at +184, all else zero | the same | the same |
| CREATEPROCESS | handle 0x40000080 (next in the adapters' table), 8 bytes | 4 bytes | 0x40000040 (one adapter), 8 bytes |

The async flag makes the guest send every vGPU command after GIAI on the
global channel. vslop now answers commands by number, whichever channel
they come on. A second adapter's OPENADAPTER also went on the global
channel. The real host sent nothing unsolicited: there are only
completions to the guest's requests.

After CREATEPROCESS, WSL's user mode asked QUERYADAPTERINFO for each
adapter on the global channel with the process handle. The host answered
with the real D3DKMT values. In order: 15 ADAPTERTYPE (0x31B), 31
PHYSICALADAPTERDEVICEIDS, 30 PHYSICALADAPTERCOUNT (1), 61/62 node and
adapter perf data, 18 UMD_DRIVER_VERSION, 17 WDDM_1_2_CAPS, 3
GETSEGMENTSIZE, 56 DRIVERVERSION_RENDER (0xC80 = 3200), 66
DRIVER_DESCRIPTION_RENDER (the name, 8192 bytes), 60 ADAPTER_UNIQUE_GUID,
then 1 UMDRIVERNAME for versions 0..3: STATUS_INVALID_PARAMETER for 0..2,
and the host's DX12 driver path (C:\WINDOWS\System32\DriverStore\...)
for 3. 48 QUERYREGISTRY "DXCoreWSLAttributes" got 0xC0000034, and type 0
UMDRIVERPRIVATE got large blobs. Then CREATEDEVICE (0x40000000),
CREATEPAGINGQUEUE, RESERVEGPUVIRTUALADDRESS, CREATEALLOCATION,
MAPGPUVIRTUALADDRESS, LOCK2/UNLOCK2 and more. Forwarding a fixed list of
these to the host's D3DKMTQueryAdapterInfo is the next step after
Windows' vrd gets past GIAI.

What Windows showed in test50 (its own DxgKrnl ETW trace, captured
around a restart of the 1414:008E device): AddDevice, then
DxgkVmBusCreateChannel for the global channel, then 8 s later "Failed
waiting for VM bus channel to start" (STATUS_TIMEOUT) and "Failed to
create global VM bus channel", 0xC0000001: that is the LOGEVENT "stage
5". Only after that does it open the vGPU channel and send OPENADAPTER and
GIAI. A Windows guest's dxgkrnl opens the global channel as a kernel-mode
VMBus client by type and instance, and the instance is the fixed
DXGK_PER_VM_VMBUS_CHANNEL_INSTANCE_ID (a public MIT header, ProjectMile's
Mile.HyperV.VMBus.h, names it; the WSL2 dump shows the same bytes).
vslop offered its own instance, which nothing opened, so PnP made it an
"Unknown device". Linux opens the channel by type alone, which is why
the bench never saw this.

What Windows' vrd showed in test49: it sends the channel GUID's LUID in
its extension headers until GIAI. vslop's GUID then started with the
host adapter LUID 0:157AF, while GIAI named vGPU LUID 0:7032. vrd
switched to 0:7032 and stopped at stage 5. With the real host's layout
all three places (GUID, config 0xD4, GIAI +704) carry the same vGPU
LUID, which is the leading candidate for the stage-5 refusal.

## test51: past the global channel; QUERYADAPTERINFO

With the fixed global instance, test51 opened the global channel before
the vGPU channel, and OPENADAPTER and GIAI succeeded. Because of the async
flag, the next request came on the global channel: QUERYADAPTERINFO type
30 (PHYSICALADAPTERCOUNT, 4 bytes). vslop refused it, and vrd stopped with
LOGEVENT stage 11, 0xC00000BB. ISFEATUREENABLED_GLOBAL (1022) followed
after the adapter stopped.

vslop now answers QUERYADAPTERINFO for the types and exact sizes the real
host answered (dev_gpupv.c QAI_OK, none with pointers):
- most are forwarded to the host's D3DKMTQueryAdapterInfo on the backing
  adapter, opened by LUID, with any physical adapter index forced to 0;
- PHYSICALADAPTERCOUNT is answered with 1;
- UMDRIVERNAME is answered only for D3D12 (version 3); other versions get
  STATUS_INVALID_PARAMETER, as the real host did;
- QUERYREGISTRY gets STATUS_OBJECT_NAME_NOT_FOUND.

Other types and other sizes stay STATUS_NOT_SUPPORTED. UMDRIVERPRIVATE
(type 0) is not forwarded yet, because its input goes to the host
driver. ISFEATUREENABLED (68 and 1022) gets success with an all-zero
descriptor and result: the feature is not known and not enabled. Each
answer is logged with its type, size, NTSTATUS and first bytes.

## The Linux bench (tests/gpup_linux_bench.sh)

A test bench that needs no Windows run: Microsoft's WSL2 kernel (GPL-2.0,
branch linux-msft-wsl-6.6.y) carries dxgkrnl, the Linux client of the same
protocol, plus hv_vmbus and pci-hyperv. The script builds it once
(tinyconfig plus Hyper-V, PCI_HYPERV and DXGKRNL; ~1.5 GB of source and
~1 GB of objects in `~/.cache/wsl-kernel`, or `$GPUP_BENCH_DIR`), patches
dxgkrnl's `DXG_TRACE()` to printk (locally, not part of vslop), builds a
busybox initramfs with `tests/gpup_dxgprobe.c`, and boots it under the KVM
build with `VSLOP_DEBUG=gpup -hyperv on`. One boot takes about 20 seconds.
It is not part of `make test`.

    sh tests/gpup_linux_bench.sh        # build what is missing, then boot
    sh tests/gpup_linux_bench.sh boot   # boot only; log in build/gpup-bench/boot.log

On KVM the VMBus runs on KVM's own SynIC (`kvm_vmbus_ops` in
src/vslop_kvm.c). KVM reports the SIMP/SIEFP pages (KVM_EXIT_HYPERV_SYNIC)
and passes HvPostMessage/HvSignalEvent to user space
(KVM_EXIT_HYPERV_HCALL). vslop writes messages into the SIMP slot and
raises the SINT through a KVM_IRQ_ROUTING_HV_SINT route that sits in the
same GSI table as the I/O APIC pins. Since there is no host GPU to ask,
`VSLOP_GPUP_ADAPTER`, `VSLOP_GPUP_NAME`, `VSLOP_GPUP_INSTANCE`,
`VSLOP_GPUP_TYPES`, `VSLOP_GPUP_DDI` and `VSLOP_GPUP_KMTTYPE` describe one.
The script defaults them to the owner's RTX 3080 from test43
(`gpupv_env()`).

What Linux's dxgkrnl does against vslop (first runs, 2026-12-29):
hv_vmbus negotiates VMBus 5.3; hv_pci uses vPCI 1.4 (QUERY_RESOURCE_REQUIREMENTS,
BUS_D0ENTRY, RESOURCES_ASSIGNED2) and creates the bus; dxgkrnl reads config
0xC0..0xDC (channel GUID 1d3f0100-0000-0000-..., interface version 40,
vGPU LUID 0:7032) and writes guest caps 1 and version 40. It opens both
channels and sends SETIOSPACEREGION, then OPENADAPTER and
GETINTERNALADAPTERINFO (712 bytes): "Adapter started". Opening /dev/dxg
sends CREATEPROCESS. A null handle there makes the open fail (-131), so
vslop now returns a made-up host process handle. LX_DXENUMADAPTERS2
lists one adapter with LUID 0:13F1D. QUERYADAPTERINFO type 15 (ADAPTERTYPE)
goes to the host with process handle 0x40000100; vslop answers the host
adapter's type 0x31B and dxgkrnl edits it to 0x91 (paravirtualized, no
display). DESTROYPROCESS follows. Linux does not check the content of
GETINTERNALADAPTERINFO beyond its size, so Windows' stage-5 refusal has
to come from something only vrd checks.

## test52: stage 8, the driver store

After QAI 48 (QUERYREGISTRY, 1072 bytes: D3DDDI_QUERYREGISTRY_INFO's 552
and room for a path; query type 3, the driver image path) the guest sent
GETDRIVERSTOREFILE (53) with 8 bytes of arguments (01 00 .. 00); refused,
it logged stage 8 with STATUS_NOT_SUPPORTED and stopped the adapter.
Commands 53/54/55 (GETDRIVERSTOREFILE, READDRIVERSTOREFILE,
GETNEXTHARDLINK) are only numbers in Linux's dxgvmbus.h: no public source
has their layouts. The guest asks for them because GETINTERNALADAPTERINFO
said copy mode 1. Microsoft's "GPU paravirtualization" page (Host
DriverStore for full VMs): the driver store copy to a VM "is disabled in
the released version of the OS"; DriverStoreCopyMode 0 = no copy, and the
UMD's files are expected in the guest's
%windir%\system32\HostDriverStore\FileRepository\<folder> (vslop logs the
folder at start: "driver store folder ..."). So on WHP vslop now says
copy mode 0 (VSLOP_GPUP_COPY=1 for the dump's 1), and QUERYREGISTRY goes
to the host's D3DKMT (query types 0-3 only, the value name terminated,
physical adapter 0, outputs cleared before the call).

## test54: past stage 8; DDIQUERYADAPTERINFO

With copy mode 0 and QUERYREGISTRY from the host (type 3: 184 bytes,
type 2: 158) the guest went on: GETNEXTHARDLINK (55, no arguments) and
GETDRIVERSTOREFILE (53) refused, command 63 (560 bytes: UTF-16
"Classes" in 520 bytes; not in Linux's enum, layout unknown) refused,
LOGEVENT stage 9 with status 0, then DDIQUERYADAPTERINFO (3): 16 bytes
(01 00 00 00, 0, 0x250, 0) and 592 zero bytes; refused, it closed the
adapter. Command 3 is the host KMD's DxgkDdiQueryAdapterInfo; DXGKQAITYPE
1 is DRIVERCAPS, but the public DXGK_DRIVERCAPS is about 160 bytes, not
592: the layout of what the host returns is not known. Linux never sends
command 3 (nothing in the WSL2 dump). vslop now answers it as status +
the output size asked: per type VSLOP_GPUP_DDIQAI_<type> 0 refuse, 1
zeros (type 1's default), 2 (type 0 only, off by default) the host's
KMTQAITYPE_UMDRIVERPRIVATE with the guest's bytes; DDIPATCH_<n> =
TYPE:OFFSET:HEX (TYPE decimal, OFFSET and bytes hex) patches bytes into
an answer. Both are read at each
request: gpup set takes effect at once.

## test55: PAGE_FAULT_IN_NONPAGED_AREA after three refusals

Zeros for DDIQUERYADAPTERINFO type 1 were taken, then the adapter was
closed. Two later boots crashed the guest (0x50, no dump) right after
the refusals of 55, 53 and 63. QUERYREGISTRY's answer layout matches the
real host's (the WSL2 dump's one QAI 48: status, then the structure with
the inputs echoed, ValueType at 528, OutputValueSize 536, Status 540; the
host's paths untranslated, C:\WINDOWS\System32\DriverStore\...). The
suspect now: every refusal was a 64-byte completion, possibly more than
the command's return; a Windows guest that copies a completion by its
length overruns its buffer. Refusals are 8 bytes now
(VSLOP_GPUP_REFUSE_LEN=4..64). Boot-safe switches: VSLOP_GPUP_QAI48=off
(QUERYREGISTRY refused), VSLOP_GPUP_DELAY_OFFER=SECONDS|replug (the three
channels offered that long after start and after every guest reboot, or
only on gpup replug). QUERYREGISTRY answers are logged in full hex.

## test56: the refusals were it; DXGK_DRIVERCAPS

With 8-byte refusals, four replugs in a row ran without a crash (test55
with 64-byte ones: two of three crashed): 8 bytes stays the default.
Each round: 55/53/63 refused, LOGEVENT stage 9 status 0,
DDIQUERYADAPTERINFO type 1 (DXGKQAITYPE_DRIVERCAPS, 592 bytes) answered
with zeros, then the guest closed the adapter.

vslop now answers type 1 with a DXGK_DRIVERCAPS (VSLOP_GPUP_DDIQAI_1:
3 built, the default; 1 zeros; 0 refused). The public layout (the
d3dkmddi page) is 160 bytes; the guest's 592 leave room for later
fields, which stay zero. Offsets for DDIPATCH (type 1):

| offset | field | built value |
| --- | --- | --- |
| 0x00 | HighestAcceptableAddress (8) | 0x0000FFFFFFFFFFFF |
| 0x08 | MaxAllocationListSlotId | 0 |
| 0x10 | ApertureSegmentCommitLimit (8) | 0 |
| 0x18, 0x1C | MaxPointerWidth, MaxPointerHeight | 0 |
| 0x20 | PointerCaps | 0 |
| 0x24, 0x28, 0x2C | InterruptMessageNumber, NumberOfSwizzlingRanges, MaxOverlays | 0 |
| 0x30 | GammaRampCaps / ColorTransformCaps | 0 |
| 0x34 | PresentationCaps | 0 |
| 0x38 | MaxQueuedFlipOnVSync | 0 |
| 0x3C | FlipCaps | 0 |
| 0x40 | SchedulingCaps: bit 0 MultiEngineAware, 1 VSyncPowerSaveAware, 2 PreemptionAware, 3 NoDmaPatching, 4 CancelCommandAware, 5 No64BitAtomics, 6 LowIrqlPreemptCommand, 7-10 HwQueuePacketCap, 11 NativeGpuFence | 0x1D |
| 0x44 | MemoryManagementCaps: bit 5 VirtualAddressingSupported, 6 GpuMmuSupported, 7 IoMmuSupported, 10 ParavirtualizationSupported, 11 IoMmuSecureModeSupported | 0x460 |
| 0x48 | PagingNode | 0 |
| 0x4C | GpuEngineTopology.NbAsymetricProcessingNodes | the host's node count (D3DKMT NODEMETADATA) |
| 0x50 | WDDMVersion (0 from Windows 7 on) | 0 |
| 0x54, 0x58 | reserved (virtual address, DMA buffer caps) | 0 |
| 0x5C, 0x60 | PreemptionCaps: graphics, compute granularity (100 DMA buffer boundary ... 500 shader) | 100, 100 |
| 0x64..0x6B | SupportNonVGA, SmoothRotation, PerEngineTDR, DirectFlip, MultiPlaneOverlay, RuntimePowerManagement, SurpriseRemovalInHibernation, HybridDiscrete (bytes) | PerEngineTDR 1 |
| 0x6C | MaxOverlayPlanes | 0 |
| 0x70 | HybridIntegrated (byte) | 0 |
| 0x78, 0x80 | InternalGpuVirtualAddressRangeStart, End (8 each) | 0 |
| 0x88..0x8B | SupportSurpriseRemoval, MPO immediate flip, cursor scaled with plane 0, hybrid ACPI chaining (bytes) | 0 |
| 0x8C | MaxQueuedMultiPlaneOverlayFlipVSync | 0 |
| 0x90 | MiscCaps: bit 0 ContextlessPresent, 1 Detachable, 2 VirtualGpuOnly, 3 ComputeOnly, 6 DisplayableSupport | 0 |
| 0x94 | MaxHwQueuedFlips | 0 |
| 0x98 | HwQueuedFlipCaps | 0 |

## test57: completion sizes and VMBus padding

The guest's DxgKrnl ETW (test57): command 63 is VmBusGetRegistryKeys
(the host sends registry values the guest writes under the named key;
"Classes" asked; with our 8-byte refusal: "Failed to set value of reg
key ... 0xC000000D", not fatal). DDIQUERYADAPTERINFO failed in
VmbChannelSendSynchronousRequest with 0xC0000023 (buffer too small):
our completion was larger than the guest's receive buffer, so the
DRIVERCAPS contents were never read -> CloseAdapter, Code 43.

VMBus packets carry their length in 8-byte units (offset8/len8): a
receiver sees every completion padded to 8. vslop sent status + 592 =
596 bytes, received as 600. A real host is padded the same way, so the
guest's buffer must be a multiple of 8 below 600: vslop now sends the
output size asked in all (592: the status, then 588 bytes of output).
VSLOP_GPUP_DDIQAI_LEN=N (total bytes) and VSLOP_GPUP_DDIQAI_STATUS=0 (the
output alone, from offset 0) for other layouts; REPLY_LEN_<command>=N
cuts or zero-fills any command's completion. The same padding is why the
64-byte refusals overran. Other replies: QUERYADAPTERINFO sends 4 + the
private data size, padded as the real host's (the WSL2 dump: 556 expected,
560 sent); OPENADAPTER 16, GIAI 712, CREATEPROCESS and SETIOSPACEREGION 8
as the dump; 4-byte statuses arrive as 8, as from a real host.

## test58: the minidump - GETREGISTRYKEYS

The guest's kernel triage dump (bugcheck 0x50) resolved with Microsoft's
public symbols for its dxgkrnl.sys (build 26100, from the symbol server
by timestamp and size): the fault is in
DXG_GUEST_VIRTUALGPU_VMBUS::VmBusSendGetRegistryKeys, called by
DXGADAPTER::CopyRegistryKeys from InitializeParavirtualizedAdapter.
What each guest sender expects of the host's reply (facts read from the
senders, for interoperability; no code taken):

| command | reply |
| --- | --- |
| 63 GETREGISTRYKEYS | buffer 130040 bytes: +0 count, +4 NTSTATUS, then count entries of 3096 bytes (2048 data, subkey path WCHAR[260], value name WCHAR[260], type, size); the guest checks only that a reply came, then trusts the count |
| 53 GETDRIVERSTOREFILE | 584 bytes at least, else failed; +16 NTSTATUS (STATUS_NO_MORE_FILES ends the list), FILE_BASIC_INFORMATION at +24, name WCHAR[260] at +60 |
| 55 GETNEXTHARDLINK | 1052 bytes at least (buffer 1056); +0 NTSTATUS (NO_MORE_FILES ends), +4 type, +8 overwrite, two WCHAR[260] at +12 and +532 |
| 3 DDIQUERYADAPTERINFO | the output alone, no status; buffer min(asked, 592) rounded to 8; at least the size asked, else failed; for DRIVERCAPS it then masks fields at 48, 52, 60, 64, 68, 576 and caps the value at 336 to 0x3200 |

The crash: vslop's refusal of 63 put 0xC00000BB at +0 - read as the
count - and 0 at +4 - read as success; the guest then parsed entries from
its own buffer's stale bytes and ran off the end scanning a name for its
NUL (test56/57 survived on zeroed pool). Now: 63 -> count 0, success
(8 bytes); 53 -> 584 bytes, NO_MORE_FILES at +16; 55 -> 1056 bytes,
NO_MORE_FILES at +0; DDIQUERYADAPTERINFO -> the output alone (DRIVERCAPS
built, the WDDM version at 336 from the host's DRIVERVERSION), a refusal
8 bytes (short, the guest fails it cleanly). ANSWER_<cmd> overrides put
the status at the command's own offset.

## test59: GPUMMUCAPS, the page table levels, the node metadata

test59 reached DDIQUERYADAPTERINFO 15, 39, 47, four ISFEATUREENABLED and
13 (GPUMMUCAPS), which the guest needs: refused or zero, it closes the
adapter. Read from the guest's public symbols (dxgkrnl.sys and
dxgmms2.sys of build 26100, both from the symbol server by timestamp and
size; facts only, no code taken):

- A real host (DXG_HOST_VIRTUALGPU_VMBUS::VmBusDdiQueryAdapterInfo)
  forwards only DXGKQAITYPE 1, 10, 13, 14, 15, 26 and 27 to its KMD and
  refuses the rest: 39 and 47 refused is what the guest sees on Hyper-V
  too. It then masks a few fields by the guest's interface version.
- The request: +0 type, +4 input size, +8 output size, the input at +12.
- 15 PHYSICALADAPTERCAPS (32 bytes): +0 USHORT execution nodes, +2
  USHORT paging node, +8 handle (zeroed by the host), +16 flags. Refused,
  the guest fills it from DRIVERCAPS (nodes at 76, paging node at 72)
  and goes on - vslop's default. Zeros would mean 0 nodes.
- 13 GPUMMUCAPS (24 bytes, input: the physical adapter): +0 flags (bit
  7 wants +12 a nonzero 4 KB multiple), +4 page table update mode 0..2,
  +8 virtual address bits 13..63 (equal on all physical adapters), +16
  levels 2..6, +20 legacy behaviours (1 bit). dxgkrnl asks it only when
  DRIVERCAPS has GpuMmuSupported (VidMmCaps bit 6).
- 14 PAGETABLELEVELDESC, once per level, root first (input: USHORT
  level, USHORT physical adapter; 20 bytes, 16 below DDI 0x5012): +0
  index bits, +4 page table segment, +8 paging process page table segment
  (0 none, at most the segment count), +12 table size (not 0), +16
  alignment (a power of two). dxgmms2 wants the root's bits 1..VA-13 and,
  from 3 levels, all the bits to add up to VA - 12.
- Then per node DDIGETNODEMETADATA (vGPU command 44, input
  NodeOrdinalAndAdapterIndex): 80 bytes, DXGK_NODEMETADATA (74) at +0 and
  the NTSTATUS at +76; a failure ends the adapter's start. +68 flags
  with bits 5..15 set fail it; +72 GpuMmuSupported needs the GpuMmu cap,
  +73 IoMmuSupported the IoMmu cap.
- After that 26 (ADAPTERPERFDATA_CAPS, 28 bytes), 27 (GPUVERSION, 128)
  and 10 (HISTORYBUFFERPRECISION, 4 per node, each 1..31) - their
  failures are logged, not fatal; 38 only for user-mode-submission
  nodes.
- ISFEATUREENABLED: a 16-byte reply (status, the 6-byte descriptor, the
  4-byte result); not enabled is a valid answer (features off).

vslop now: 13 built (VA bits from the host's D3DKMT QUERY_GPUMMU_CAPS,
48 without; flags 0, update mode 0), 14 built (9 index bits per level
under the root, 4 KB tables, segment 0), 15 refused (DDIQAI_15=4 builds
it), DDIGETNODEMETADATA from the host's D3DKMT NODEMETADATA (now 78
bytes: test59's 80 was refused with 0xC000000D, the "0 nodes"), flags
cleared, GpuMmu 1, IoMmu 0. Settings: VABITS, NODES, NODEFLAGS (next
replug); DDIQAI_<type> 4 = built; DDIPATCH's TYPE is decimal now
(test59's "13:..." was read as hex 0x13), OFFSET and bytes hex.

## The object model (phase 2: the object proxy)

test60 finished the adapter-level start (17 nodes, GPUMMUCAPS, levels,
node metadata) and dxgkrnl began making objects: CREATESYNCOBJECT first.
How vslop stands behind them:

- One host D3DKMT device per guest adapter: D3DKMTCreateDevice on the
  backing adapter (opened by LUID), made at the first object that wants
  a host object, destroyed with all of them.
- One table of guest objects (GPV_OBJ_MAX 4096, at most 1024 per guest
  process; the guest's kernel is process 0). Each gets a vslop handle,
  0x40400000 + slot * 0x40 (a shared object's global handle: + 2). The
  host handle, if any, stays in the table: the guest never sees one,
  and a guest handle is looked up by slot and type before use.
- Teardown: CLOSEADAPTER and ADAPTERSTOP drop everything (and the host
  device); the vGPU channel closing (gpup replug, guest unload) the same;
  DESTROYPROCESS that process's objects; vslop's exit frees the host
  device with the process.
- Rules: only object types and flags that are understood are taken,
  everything else refused with a short completion (the guest fails it
  cleanly); every size checked against the layout; no guest pointer or
  guest-supplied handle goes to the host (requests are rebuilt from
  checked fields); host failures fall back to an emulated object where
  the guest cannot tell, else a refusal; each command keeps a switch
  to refuse it (SYNC=off), and everything is logged.

### CREATESYNCOBJECT (vGPU 8) and DESTROYSYNCOBJECT (global 1003)

From the guest's sender (VmBusSendCreateSyncObject, build 26100) and
ADAPTER_RENDER::Initialize, which makes it (facts only):

- The request after the command header: +0 hDevice (0 here: an adapter
  object), +8 D3DDDI_SYNCHRONIZATIONOBJECTINFO2 (+8 type, +12 flags,
  +16 the 64-byte union, +80 shared handle), +88 hSyncObject, +96 the
  client hint (11 here). test60: type 3 (FENCE), flags 1 (shared).
- The reply, 32 bytes at least: +0 the sync object, +4 the global
  handle (a device-less object must have one, else the guest fails it),
  +8 the fence's GPU VA, +16 its storage address in the IoSpace, +24
  the offset (monitored fences only: the guest maps that IoSpace page).
  A failure ends the adapter's start.
- DESTROYSYNCOBJECT comes on the global channel without a completion:
  +0 the handle.

vslop: type 3 with flags bits 0..7 taken, a host fence behind it
(unshared; HOSTSYNC=0: none) or emulated if the host refuses; mutexes,
semaphores, CPU notifications (guest handles in them) and monitored
fences refused. A monitored fence needs host memory in the guest's
IoSpace: the fence's page (the host fence's CPU VA, page aligned) mapped
at an IoSpace GPA with WHvMapGpaRange, its address in the reply, and kept
until the fence goes - the next step when a guest asks one.

### After CREATESYNCOBJECT: what comes next

In ADAPTER_RENDER::Initialize the adapter fence (client hint 11, kept by
the adapter; a failure ends the start) is the last object; then come
DDIQUERYADAPTERINFO 10 (HISTORYBUFFERPRECISION, per physical adapter;
refused = logged, not fatal) and power management set up inside the
guest (no messages). Devices (DXGDEVICE::Initialize -> CREATEDEVICE),
paging queues, contexts (CREATECONTEXTVIRTUAL), allocations and
QUERYVIDEOMEMORYINFO are made by their own callers - the guest's CDD
for a display adapter, the user mode (DWM, D3D runtimes with the
vendor's UMD) for a render one - not by the adapter's start. So the
adapter should reach "started" with the fence alone; the next objects
come from user mode.

Answered now, each with its own refusal switch:

- CREATEDEVICE (vGPU 0): +0 flags (bits 0..3), +4 a CDD flag; the
  guest wants 8 bytes, +0 the device (0 = failed). A device of ours
  (DEVICE=off refuses); its host device comes when a context needs one.
- DESTROYDEVICE (1): +0 the device; its objects go with it; an NTSTATUS.
- SIGNALSYNCOBJECT (26, async once GIAI's async flag is on): +0 object
  count (32 at most), +4 flags, +8 context count, +16 the fence value,
  +24 the device or a guest event, then the handles and contexts. A CPU
  signal of our fences is kept (the fence emulated); GPU (context) and
  event signals are refused.

Still refused (the next steps, in the order user mode will ask them):
CREATEPAGINGQUEUE (9: needs a host device and a fence page in the
IoSpace), CREATECONTEXTVIRTUAL (6: host context on a node, the UMD's
private data checked by size only), CREATEALLOCATION (4: host
allocations, GPADL or IoSpace backing), WAITFORSYNCOBJECTFROMCPU,
QUERYVIDEOMEMORYINFO (forwardable from the host's D3DKMT).

### test61: the adapter stays up; devices, statistics

test61: the fence (a host fence on a host device) kept the adapter up
after the replug; the guest's processes then sent QUERYADAPTERINFO
(778), CREATEDEVICE (157, then answered null), QUERYSTATISTICS (106),
CREATEPROCESS/DESTROYPROCESS. It ended with FLUSHADAPTER (reasons 5,
then 3: ADAPTER_RENDER::FlushScheduler, refused) and CLOSEADAPTER +
ADAPTERSTOP: the guest's ordered stop of the adapter (a PnP stop), not
a failed command - the last refusals before it were CREATEDEVICE (null)
and QUERYADAPTERINFO 76; the Device Manager problem code may come from
the boot's start, before the replug.

Now:
- CREATEDEVICE: a host device behind each guest device (D3DKMTCreate-
  Device on the backing adapter, flags bits 0..2, never a GDI device;
  HOSTDEVICE=0: emulated), owned by the guest process (dropped at
  DESTROYPROCESS, DESTROYDEVICE, CLOSEADAPTER); fences on a device are
  made on its host device.
- QUERYSTATISTICS (48): the request is D3DKMT_QUERYSTATISTICS (0x328:
  +0 type, +4 LUID, +16 process, +24 result, +0x320 the input's
  indices); the guest's sender wants 784 bytes (+0 NTSTATUS, +4
  reserved, +8 the 0x308-byte result). Adapter-level types (0, 3, 5, 7,
  10, 11, 12, 16, 17, 18) from the host's D3DKMTQueryStatistics on the
  backing adapter's LUID with no process; per-process types zeros;
  others refused (8 bytes).
- FLUSHADAPTER (43): +0 adapter, +4 reason, +8 node mask; success.
- QUERYADAPTERINFO 22 (WDDM_1_3_CAPS) and 76 (CROSSADAPTERRESOURCE_
  SUPPORT), 4 bytes each, forwarded.

### test63: contexts

test63: CREATEDEVICE got a host device (the caller: CDD, flags 0); the
next command was CREATECONTEXTVIRTUAL (6), answered with a null handle,
then DESTROYDEVICE, seven rounds. Its layout (dxgvmbus.h, and the
guest's DXG_GUEST_VIRTUALGPU_VMBUS::VmBusSendCreateContextVirtual,
Microsoft public symbols and disassembly, facts only): +0 context, +4
device, +8 node, +12 engine affinity, +16 D3DDDI_CREATECONTEXTFLAGS,
+20 client hint (2: CDD), +24 private data size (the guest's sender:
at most 0x20000), +28 the private data. The answer is the command
itself (header included, the guest wants at least its own size): the
context at +24 of it, the driver's private data at +52.

Now: a host D3DKMTCreateContextVirtual on the device's host device
(node below the host's node count, nonzero affinity, flags bits 0, 1,
3, 4 - never "no GPU timeout" -, private data up to 8 KB, copied),
our handle back, owned by the process (the device must be the same
process's); DESTROYCONTEXT (7, with or without a completion) destroys
it; it goes with its device, process and the adapter. CONTEXT=off
refuses. QUERYADAPTERINFO 25 (NODEMETADATA, 78 bytes) answered as
DDIGETNODEMETADATA: the host's node, flags cleared.

What comes next: work on those contexts. Once the guest submits to a
context and waits on a fence the GPU should signal, the host context
must run the work (or the fence never moves: test63's frozen screen
after a device restart is that kind of wait). CREATEPAGINGQUEUE needs
the fence page mapped in the guest's IO space (SETIOSPACEREGION).

### test64: CDD on the vGPU, the black screen; UMDRIVERPRIVATE

test64: the context worked (a host context behind it). Then CDD (client
hint 2) asked DDIGETSTANDARDALLOCATIONDRIVERDATA (39) for a 1024x768
A8R8G8B8 shared primary (standard allocation type 1), NVIDIA's UMD
asked QUERYADAPTERINFO 0 (UMDRIVERPRIVATE, 50600 bytes), and the
guest's screen went black.

Is the vGPU a display adapter? Facts from the guest's dxgkrnl (public
symbols and disassembly): DXGADAPTER::IsDisplayAdapter is "the
adapter has an ADAPTER_DISPLAY"; ADAPTER_DISPLAY::CreateDisplayCore
makes one only when the kernel driver gave the display DDIs (VidPN,
present, ...), and the vGPU's guest driver is the virtual render
driver (render only). GETINTERNALADAPTERINFO's device types do not
change it: DXGADAPTER::InitializeParavirtualizedAdapter takes only
bits 3 and 4 (soft GPU, WARP) of them; a real host sends its adapter's
own types too (DXGADAPTER::FillInternalAdapterInfo). So the vGPU is
render only already. With a display-only (DOD) display adapter,
Windows composes on a render adapter and presents across adapters:
the new render adapter takes DWM's and CDD's rendering (as on a
Hyper-V GPU-P guest, where the display is the Hyper-V video DOD) -
and the screen waits on work the vGPU does not run yet. The shared
primary's driver data needs the host driver's
DxgkDdiGetStandardAllocationDriverData, which no D3DKMT call offers
to a user-mode host.

Now: CDD's devices (CREATEDEVICE with the CDD flag) are refused by
default, so the display stays where it works; CDD=on takes them.
UMDRIVERPRIVATE (QAI 0, the UMD's private query to its kernel driver,
up to 64 KB, the guest's input copied, the size it asked) is forwarded
to the host driver only with UMDPRIVATE=on (off by default: guest
bytes into the host's kernel driver, the owner's decision).

### The IoSpace page mapper; paging queues; monitored fences

Not run on Windows yet. The guest sets a window of guest-physical
addresses aside for the host (SETIOSPACEREGION, global 1010; test40 on:
0x4040000000, 8 GB) - now taken whether the log is on or not, only
from the global channel, used only if it is page aligned, above the
guest's RAM and inside 46 address bits, and not changed while pages
are mapped. Host pages the guest must read are mapped there read-only
(WHvMapGpaRange, read flag only: the guest's writes exit to the bus),
one 4 KB slot each, a host page once however many objects share it,
at most 1024 slots; an object's page is unmapped before its host
object is destroyed, and all of them at CLOSEADAPTER, ADAPTERSTOP, the
vGPU channel's close, a new attach. The KVM build has no host side:
the objects that need a page are refused there. IOSPACE=off.

- CREATEPAGINGQUEUE (9): the guest's D3DKMT_CREATEPAGINGQUEUE (32
  bytes: +0 device, +4 priority, +24 physical adapter); the return 24
  bytes (+0 queue, +4 its sync object - the guest's sender fails on
  0 -, +8 the fence page in the IoSpace, +16 the offset in it). A host
  D3DKMTCreatePagingQueue on the device's host device (priority -1..1,
  adapter 0), its fence page mapped; the sync object goes with the
  queue (DESTROYSYNCOBJECT ignores it). DESTROYPAGINGQUEUE (10).
  PAGINGQUEUE=off.
- CREATESYNCOBJECT type 5 (monitored fence, on a device of the same
  process with a host device): a host monitored fence (initial value,
  engine affinity), its value page mapped; the return's +8 the host's
  GPU VA, +16 the page, +24 the offset. MONFENCE=off.

A Linux guest's dxgkrnl maps the storage address as a page and uses
it at offset 0; a Windows guest gets the offset. The host's fence page
holds only this vslop's fences (one guest per vslop process).

### Design: allocations, residency, locks, submission, GPU signals

Where guest memory meets the host GPU, and the order to build it.
Facts: dxgvmbus.h (Linux, GPL, facts only), the D3DKMT interfaces
(d3dkmthk.h), the guest's dxgkrnl (public symbols, facts only).

Memory. A guest allocation is either video memory (the host GPU's;
the guest reaches its bytes only through LOCK2) or system memory the
guest owns (its pages). The user-mode route for the second: vslop's
guest RAM is plain memory in vslop's address space (the WHP mapping's
host side), so a host allocation can wrap guest pages directly -
D3DKMTCreateAllocation2 with a standard allocation of type
EXISTINGHEAP (D3DKMT_CREATESTANDARDALLOCATION: a page-aligned pointer
and size, no driver private data) or D3DDDI_ALLOCATIONINFO2.pSystemMem.
dxgkrnl locks the pages for the GPU; vslop takes them from
gpa_ram_span() after checking the guest's page list (guest RAM only,
never device memory or the IoSpace), and the guest's RAM layout never
moves while the VM runs. The GPU then reads and writes exactly those
pages. Video memory allocations need the guest UMD's driver private
data (the same class as UMDRIVERPRIVATE: guest bytes into the host
driver), behind their own switch.

GPU virtual addresses. MAPGPUVIRTUALADDRESS, RESERVE, UPDATE, FREE and
MAKERESIDENT/EVICT go to the host's D3DKMT on the host paging queue;
their paging fence values come back through the queue's fence page
(mapped above). The host GPU VA space is per host process and adapter:
every guest process's objects share vslop's. So one guest process
could reach another's GPU memory by address, and the guest's GPU
commands could reach anything vslop itself has on that GPU. The fix is
a helper process per guest process (or at least one per VM that keeps
nothing else on the GPU): an owner decision before submission.

LOCK2/UNLOCK2: the host's CPU VA of the allocation mapped into the
IoSpace (the same mapper, ranges of pages, a larger budget; read-write
here, unlike the fence pages), unmapped at UNLOCK2 and before the
allocation goes.

Submission. SUBMITCOMMAND / SUBMITCOMMANDTOHWQUEUE: the command buffer
is a GPU VA in that shared space plus the UMD's private data: guest
bytes and guest GPU commands to the host driver and GPU. A guest hang
is a host TDR (the host desktop blinks; GPU-P has the same). Behind
SUBMIT=on, off by default.

Signals and waits. SIGNALSYNCOBJECT from a context (GPU signal) and
WAITFORSYNCOBJECTFROMGPU: the host's D3DKMT with the translated
handles. WAITFORSYNCOBJECTFROMCPU: a host wait with an event on a
waiter thread (the VMBus path must not block), the completion sent
when it fires, a timeout and a cap on outstanding waits per process.
Monitored fences signalled by the GPU show in the guest at once
through their mapped page.

Security. Every guest handle goes through the object table (never a
guest number as a host handle); limits per process on objects, bytes
of allocations, locked pages, outstanding waits; guest private data
(UMDRIVERPRIVATE, allocation and submit private data, ESCAPE) reaches
the host's kernel driver only behind switches the owner turns on - a
malformed blob can bugcheck the host. ESCAPE stays refused.

Order: (1) the helper-process decision; (2) system-memory allocations
over guest pages (EXISTINGHEAP), DESTROYALLOCATION; (3) GPU VA map,
reserve, free, MAKERESIDENT/EVICT on the paging queue; (4) CPU waits
and signals with the waiter thread; (5) LOCK2 with page ranges; (6)
SUBMITCOMMAND behind SUBMIT; (7) video memory allocations with private
data behind ALLOCPRIVATE; (8) OPENRESOURCE and shared objects.

### Owner decisions (2026-12-29); test66/67; allocations

- UMDRIVERPRIVATE: on in tests; the shipped default is open (off).
- Isolation: single process first. Known limitation: every guest
  process's GPU objects live in vslop's process on the host, one GPU
  virtual address space: a guest program can reach another's GPU
  memory, and anything vslop keeps on that GPU. For 1.0 the owner may
  refuse to start a second guest while GPU-P is on; separating the GPU
  work per guest (a helper process) is on the roadmap after 1.0.
- SUBMIT and ALLOCPRIVATE: built, on whenever GPU-P is on (GPU-P is
  opt-in); the switches turn them off.
- Message layouts from Microsoft's public symbols and disassembly:
  facts only, no code copied.

test66 (UMDPRIVATE on): UMDRIVERPRIVATE answered by the host driver;
paging queues and monitored fences worked live. Then NVIDIA's UMD sent
CREATECONTEXTVIRTUAL with 3569 bytes of driver data; the host driver
took part of it as a handle of vslop's process, and the sandbox's
strict handle checks made that an exception: vslop ended. Now strict
handles stay off under GPU-P, and the host calls with guest driver
data run under a vectored handler that turns that exception into
STATUS_INVALID_HANDLE. test67: the host driver accepted those contexts.

CREATEALLOCATION (4) / DESTROYALLOCATION (5): the request and the
return as dxgvmbus.h and the guest's VmBusSendCreateAllocation have
them (the request: 40 bytes, 12 per allocation, the runtime's data,
the resource's driver data, each allocation's; the return: 16 bytes,
72 per allocation, the allocations' driver data, at least what the
guest computed or it fails). A host D3DKMTCreateAllocation2 on the
device's host device, our handles for the resource and allocations
(a resource's allocations go with it). Up to 256 allocations a call,
48 KB of allocation driver data, 64 KB each of runtime and resource
data. Refused: existing system memory and sections (the guest's RAM is
private memory, not a section, so its scattered pages cannot be one
host range without making guest RAM a section - a separate change),
sharing, cross adapter, protected, write watch, primaries. Not known
in user mode, returned 0: the allocation's size, flags and
description, and the driver's changes to its private data (returned
as sent). ALLOCATION=off, ALLOCPRIVATE=off.

### test67: ESCAPE, mutexes, KMD_DRIVER_VERSION

test67: the host driver accepted NVIDIA's contexts. Refused next:
ESCAPE (13, NVIDIA's UMD to its KMD), CREATEALLOCATION with driver data
(now built), CREATESYNCOBJECT type 1 (a mutex), QAI 49.

- ESCAPE: +0 the adapter, +4 device, +8 type, +12 flags, +16 the data
  size, +20 context, +24 the data (the guest's VmBusSendEscape: at most
  128 KB); the answer is the data as the driver left it, exactly its
  size. The host's D3DKMTEscape on the backing adapter, device and
  context translated through the object table (0 or this process's),
  type 0 only, at most 64 KB, under the exception guard, the first 32
  bytes logged. ESCAPE=on only (the owner allows it in tests; off by
  default, as UMDRIVERPRIVATE).
- CREATESYNCOBJECT types 1 (mutex) and 2 (semaphore): host objects,
  numbers only.
- QAI 49 (KMD_DRIVER_VERSION, 8 bytes): forwarded.

### test68: the driver loads; GPU addresses and residency

test68 (UMDPRIVATE and ESCAPE on): Device Manager shows the GeForce
working (CM_PROB_NONE) for the first time; the guest's screen froze
after the replug (DWM on the vGPU, waiting). Each round: CREATEDEVICE,
CREATEPAGINGQUEUE, CREATECONTEXTVIRTUAL, CREATEALLOCATION (taken), then
MAPGPUVIRTUALADDRESS refused. Now (layouts: dxgvmbus.h and the guest's
senders' reply sizes, public symbols, facts only):

- MAPGPUVIRTUALADDRESS (17): request D3DDDI_MAPGPUVIRTUALADDRESS (104
  bytes) and the device (+104); return 24 bytes (address, paging fence,
  NTSTATUS - STATUS_PENDING passed on). The host's D3DKMT with the
  queue and allocation translated (this process's), protection bits
  0..4.
- RESERVEGPUVIRTUALADDRESS (18): the return 16 bytes (address, paging
  fence), a refusal 8; on the backing adapter; sizes page aligned.
- FREEGPUVIRTUALADDRESS (16): only a range this process mapped or
  reserved (each kept as an object: freed with its device, process,
  the adapter).
- MAKERESIDENT (11): return 24 bytes (paging fence, bytes to trim,
  NTSTATUS); EVICT (12): 8 bytes. Up to 4096 allocations, all this
  process's and this device's; priorities normal.
- VA=off, RESIDENCY=off.

All GPU addresses are in vslop's one host address space (single
process, the known limitation above).

### test69: MAKERESIDENT with device 0

test69 (a38f9e2): no crash, the GeForce still working, the screen still
frozen. MAPGPUVIRTUALADDRESS worked (the host's VA, paging fence,
STATUS_PENDING). Then MAKERESIDENT was refused nine times: the guest
sends device 0 with a paging queue, and each refusal ended the round.
Now (2e99bac) device 0 means the paging queue's device (the queue must
be this process's); a nonzero device must still be the queue's; the
allocations must belong to that device. EVICT carries no queue: its
device stays required.

### test70: waits, locks, EVICT flags

test70 (2e99bac): MAKERESIDENT worked. These were refused next, in this
order: WAITFORSYNCOBJECTFROMCPU (22) on the paging fence, LOCK2 (23), and
EVICT with flags 3. Layout facts come from dxgvmbus.h and, from the
public symbols, the guest's senders and the host-side handlers in the
same dxgkrnl.sys (facts only):

- **WAITFORSYNCOBJECTFROMCPU** (22) request:
  - +0 the device, +4 the object count, +8 the flags (bit 0: wait for
    any);
  - +16 the guest's event (a guest kernel pointer: only echoed back,
    never used), +24 whether to dereference it;
  - +32 the handles, then the u64 fence values right after them.
- **Answer:** a real host answers with a 4-byte NTSTATUS at once. When
  the wait is over it sends SIGNALGUESTEVENT (host-to-VM command 0) on
  the global channel, 48 bytes:
  - a 24-byte header with channel type 2 (host to VM);
  - +24 the event, +32 0, +40 the dereference flag.
  The guest ignores the packet when +32 is not 0.
- **What vslop does:**
  - Host objects get a host D3DKMTWaitForSynchronizationObjectFromCpu
    with an event of vslop's, checked from the VMBus poll. That includes
    a paging queue's fence, whose host handle is now kept for waits.
  - Emulated fences are checked against their kept values.
  - Limits: 32 objects a wait, 256 waits, 64 a process.
  - A wait is cancelled without a signal when its device, process or
    objects go.
  - WAIT=off refuses waits.
- **SIGNALSYNCOBJECT from the CPU** on host objects now calls the host's
  D3DKMTSignalSynchronizationObjectFromCpu.
- **LOCK2** (23) request: D3DKMT_LOCK2 (device, allocation, flags), +24
  legacy. Answer: 16 bytes, the NTSTATUS and the guest-physical address
  in the IoSpace.
  - vslop calls the host's D3DKMTLock2. The size comes from VirtualQuery
    of the returned mapping, at most 64 MB.
  - The pages are mapped read-write in consecutive IoSpace slots. The
    window is now up to 64 MB.
  - If the partition cannot map that memory, route B: a copy owned by
    vslop is mapped instead, and written back at the last UNLOCK2 (24).
  - Nested locks are counted. The lock is dropped (unmapped before the
    host object goes) when the allocation, its resource or its device
    goes. Legacy locks are refused. LOCK=off refuses locks.
- **EVICT:** flags bits 0 and 1 (evict only if necessary, not written
  to) are taken. The answer is always 8 bytes (the bytes to trim, 0 when
  refused), as the host handler sends.

Open: the guest maps the lock with the allocation size from the
CREATEALLOCATION return, and we return 0 there because user mode cannot
learn it. test71 will show whether the guest's lock then works.

### test71: D3D11 needs the older UMD names

test71 (ac94620): CPU waits worked (a host wait, then SIGNALGUESTEVENT).
LOCK2 worked too: WHP mapped the host's pages read-write. Right after
that lock the process tore down.

The test program in the guest (tools/d3dspin) showed why:
D3D11CreateDevice on the GeForce failed with DXGI_ERROR_UNSUPPORTED.
D3D11 asks UMDRIVERNAME (QAI 1) for versions 0..2 (D3D9, D3D10, D3D11).
We answered those with STATUS_INVALID_PARAMETER, copying the WSL2 host,
which refuses them to its Linux guest; a Windows guest needs them.

Changes:
- Versions 0..3 now all go to the host's D3DKMT. UMDNAMES=off goes back
  to version 3 only.
- DESTROYSYNCOBJECT (global 1003) also comes with a completion asked:
  it is now answered with an NTSTATUS.

### test72: the UMD loads; the escape with a process id

test72 (220f26a): the UMD now loads. D3D11CreateDevice fails with
E_INVALIDARG instead of UNSUPPORTED. In the test program's sequence, the
only refusal before teardown is NVIDIA's 60-byte escape 0x01000090: the
host returns STATUS_INVALID_PARAMETER, which matches E_INVALIDARG.

The escape's data:
- the NVIDIA header 0x4E564441, version 0x00010002, size 60, "**NV",
  code 0x01000090;
- at +48 the value 2, and at +52 a number that differs per guest
  process: 2332 and 3404, both multiples of 4, like Windows process ids.

The 62-byte escape that succeeds (code 0x01000152) has no such field.
Neither escape contains any of our handles (0x404xxxxx), and neither does
the context private data. So a host-handle passthrough is not indicated
by this data.

The likely cause: the host driver checks the process id against the
caller, which is vslop. ESCPID (on unless "off") puts vslop's process id
at +52 for the host and gives the guest its own value back. Refused
escapes are now logged in full.

### test73: the allocation size, not the escape

test73 (eed881a): even with the process id swapped, the host still
refuses escape 0x01000090. Facts from the public symbols of the host-side
escape handler in dxgkrnl.sys (DXG_HOST_VIRTUALGPU_VMBUS::VmBusEscape):
- it takes escape types 0, 1, 3, 8, 28 and 29;
- it passes the guest's flags through unchanged and adds nothing such as
  VirtualMachineData;
- it calls the escape in the VM worker's process, so the host driver sees
  that process as the caller, not the guest's process id either;
- on failure it returns only the status.
So on Hyper-V too this escape may well fail, and the UMD may cope with
that.

The real lead is the guest's LOCK2 sender (public symbols, facts only).
It maps the returned IoSpace address into the process with the
allocation size from the CREATEALLOCATION return. It allocates virtual
memory of that size and builds a page list of size/4096 entries. We
returned 0 there, so every guest LOCK2 failed, and the test program got
E_INVALIDARG.

Now (ALLOCSIZE, on unless off): after the host creates the allocations,
vslop locks each one, takes the size of the CPU mapping (VirtualQuery,
page aligned), unlocks, and returns that size. An allocation that cannot
be locked keeps size 0. The ESCAPE log line shows both process ids.

### test74: submissions, GPU signals, GPU waits

test74 (a395c2e): ALLOCSIZE worked. D3D now creates and locks dozens of
allocations and submits GPU work. D3D11CreateDevice fails with
D3DERR_OUTOFVIDEOMEMORY. The last refusal before teardown was
FLUSHDEVICE; WDDM_2_0_CAPS and WDDM_3_0_CAPS were also refused.
Layout facts come from dxgvmbus.h (facts only).

- **SUBMITCOMMAND (20).** The guest sends it async, with no completion.
  - The request is the 384-byte D3DKMT_SUBMITCOMMAND, then the history
    buffers' handles, then the private data.
  - vslop calls the host's D3DKMTSubmitCommand. Contexts, written
    primaries and history buffers are translated, and must belong to
    this process and the context's device.
  - The private data goes to the host driver (the owner: "build, default
    on"). Present history tokens are not passed.
  - SUBMIT=off refuses submissions.
- **SIGNALSYNCOBJECT with contexts** (a GPU signal) calls the host's
  D3DKMTSignalSynchronizationObject2 with the fence value at +16, or
  ...FromGpu2 when the packet carries a monitored value per object.
- **WAITFORSYNCOBJECTFROMGPU (25).** The request: +0 context, +4 count,
  +8 legacy, +16 the values, then the handles. vslop calls the host's
  D3DKMT.
- **FLUSHDEVICE (42)** gets success, since submissions go to the host
  at once.
- **QAI 24 (WDDM_2_0_CAPS) and 77 (WDDM_3_0_CAPS)**, 4 bytes each, go to
  the host.

Monitored fence values that the GPU writes show in the guest through the
fence pages already mapped in the IoSpace. The route-B copy hooks around
submissions come with feature/gpup-present.

### test75: D3D11 device made; every submission refused by the host

test75 (98275c4 with route B): D3D11CreateDevice succeeds (feature level
11_1). No frame finishes, because every host D3DKMTSubmitCommand returns
STATUS_INVALID_PARAMETER (0xC000000D). Examples: GPU VA 0x47B6000, 0x1000
bytes, 2452 bytes of private data; GPU VA 0x15330000, 0x8000 bytes, 852
bytes.

What dxgkrnl.sys does with a submission (Microsoft public symbols and
disassembly, facts only, no code copied):

- **The layout is right.** Hyper-V's own handler
  (VmBusSubmitCommand@DXG_HOST_VIRTUALGPU_VMBUS) copies the guest's
  384-byte D3DKMT_SUBMITCOMMAND and sets HistoryBufferArray (+376) and
  pPrivateDriverData (+288) to the data after it. It then calls the same
  DxgkSubmitCommand that NtGdiDdDDISubmitCommand calls for user mode.
  vslop's offsets match.
- **Some of the checks in DxgkSubmitCommand** that give
  INVALID_PARAMETER (the function has about 50 such exits; not all were
  read):
  - the context's creation flags: HwQueueSupported or
    SynchronizationOnly refuse it (the guest's contexts have flags 0:
    passes);
  - the broadcast count 1..64 and at most 16 primaries (passes);
  - the context must be a virtual context (CreateContextVirtual:
    passes);
  - **PrivateDriverDataSize must be at most the context's
    DmaBufferPrivateDataSize**, which the host's kernel-mode driver
    (NVIDIA's) returns in DXGK_CONTEXTINFO when the context is made.
- **The guest never makes this check.** A paravirtual adapter's
  DxgkSubmitCommand goes straight to VmBusSendSubmitCommand, and a
  paravirtual context's DXGK_CONTEXTINFO is never filled. So the guest's
  UMD can send private data of any size; only the host checks it.
- **The host process is the likely difference.** For a guest process,
  the host makes a DXGPROCESSVM. dxgkrnl tells the driver at
  DxgkDdiCreateProcess that it is a virtual machine process (flag from
  DXGPROCESS::IsVmProcessOrVmValidation, bit 0x100 of the process
  flags). vslop's host process is an ordinary process. NVIDIA's driver
  probably reports its native DmaBufferPrivateDataSize to it, which is
  smaller than the guest UMD's paravirtual private data (852 and 2452
  bytes). This has not been proven: no user-mode call reads a context's
  DmaBufferPrivateDataSize. If it is the cause, every submission from
  vslop's process fails the same way, whatever vslop sends.
- **"VM validation"** is a dxgkrnl test mode (a global setting, read in
  IsVmProcessOrVmValidation) that treats ordinary processes as VM
  processes. It is not a product path; it would only confirm the cause
  on a test host.

Also fixed from test75:

- **SETCONTEXTSCHEDULINGPRIORITY (33):** +0 the context, +4 the
  priority, +8 in process. Success for this process's contexts. The
  value is not given to the host: a guest does not set the priority of
  vslop's own GPU work.
- **OPENSYNCOBJECT (global 1002):** +0 the device, +4 the global handle
  (handle + 2), +8 the affinity, +12 the flags. vslop makes a new object
  for this process that shares the opened one's host object, so the
  host object is not destroyed with it. A monitored fence also shares
  the GPU VA and the IoSpace page. The answer is 24 bytes: handle,
  NTSTATUS, GPU VA, guest-physical address.
- **QAI 34 (QUERY_GPUMMU_CAPS, 12 bytes)** goes to the host, with the
  physical adapter index set to 0.

### test77: the submit question, and the owner's options

test77 (35b4b96 with route B). `gpup ctxprobe` worked:

- The host's legacy D3DKMTCreateContext works on nodes 0 and 5:
  CommandBufferSize 12288, AllocationListSize 128, PatchLocationListSize
  165. It also works with the guest's 3569-byte context private data.
- All 33 submissions (852 bytes of private data with 0x8000-byte
  command buffers, 2452 bytes with 0x1000-byte ones) still get
  STATUS_INVALID_PARAMETER from the host.

**What is known** (dxgkrnl.sys, Microsoft public symbols and
disassembly, facts only):

- Our D3DKMT_SUBMITCOMMAND layout matches Hyper-V's own handler, and
  the context checks before the size check pass.
- The first check in the inner submit function refuses private data
  larger than the context's DmaBufferPrivateDataSize. The host driver
  sets that limit when the context is made.
- The private-data copy right after that check runs under an exception
  handler that also returns STATUS_INVALID_PARAMETER. So no submission
  can tell "too large" from "fits" without sending wrong data to
  NVIDIA's driver.
- No user-mode call returns the limit; D3DKMT_CREATECONTEXT has no
  field for it.
- The guest's dxgkrnl never makes this check for a paravirtual adapter.
- The host tells the driver at process creation that a process is a
  virtual machine process only for the process objects that Hyper-V's
  GPU-P service makes in the kernel. In order: VmBusCreateProcess →
  DXGPROCESSVMWP, under a DXGVIRTUALMACHINE that the GPU-P service
  sets up (SetVirtualGpuVmBus / DxgkDdiCreateVirtualGpu) for a Hyper-V
  partition with an assigned GPU.
- No user-mode call promotes an ordinary process such as vslop's, and a
  WHP partition is not known to this path.
- For a GPU-P adapter the guest builds the adapter type itself, with
  Paravirtualized set. vslop cannot change that bit.
- NVIDIA's escape 0x01000090 fails on the host from vslop's process
  (0xC000000D) even with vslop's process id in it. It may be a VM-only
  query.

**Hypothesis (not proven):** to NVIDIA's driver, vslop is an ordinary
process, so the driver gives its contexts a native DmaBufferPrivateDataSize.
That is smaller than the private data the guest's paravirtual-mode UMD
sends. If so, every submission from vslop's process fails the same way,
whatever vslop sends.

**Options for the owner:**

- **(a) Confirm the limit.** On the host, with admin rights, run a
  dxgkrnl ETW trace during one failing submit. dxgkrnl's trace call on
  that refusal gets both numbers (the size sent and the context's
  limit). Decoding it may need trace formats Microsoft does not publish,
  so it may not work. Cheap to try; no product change.
- **(b) Escape and caps answers.** Change vslop's answers to the
  escape 0x01000090 or the caps queries, so that the guest's UMD might
  pick another private-data format. This changes what the guest driver
  thinks it is. Which input the UMD reads is unknown, and finding out
  means reading NVIDIA's binaries.
- **(c) A real Hyper-V GPU-P worker.** Create the VM through the Host
  Compute Service with a GPU partition (WSL2's utility VM gets GPU-PV
  this way). The VM worker would then be Hyper-V's vmwp, not vslop's
  own WHP partition: this needs Hyper-V, is not portable, and changes
  what vslop is.
- **(d) API forwarding (virgl/venus over VirtIO-GPU).** Linux guests
  already ship the drivers in Mesa and the kernel (no driver of our
  own), and the host side is vslop's. Windows guests have no such
  stock driver, so for them this goes against the no-own-drivers rule.
- **(e) Truncate the private data to the limit, once (a) gives the
  number.** This sends the host driver data that is not in the format
  it expects, so it can hang the host GPU and reset its driver.
  Experiment only, and only if the owner allows it.

Also from test77 (no owner decision needed):

- **LOCK2 refused:** "0x85C000 bytes, no room in the IoSpace". The guest
  keeps its allocations locked (no UNLOCK2 in the whole log), and the
  read-write ranges shared the 64 MB of page slots.
  - The ranges now get their own area: from 64 MB into the guest's
    window (8 GB in these tests) up to 4 GB more, at most 4096 ranges,
    first fit.
  - The window checks are unchanged: it must be page aligned, above the
    guest's RAM, and within 46 bits.
- **CREATEALLOCATION flags 0x57:** create_resource, create_shared,
  non_secure, restrict_shared_access and nt_security_sharing. That is a
  shared resource another guest process opens, such as DWM's. It is
  still refused, now with a log line that names the bits. Sharing
  belongs with route B's commands (OPENRESOURCE, CREATENTSHAREDOBJECT on
  feature/gpup-present). It is not existing system memory.
- **DESTROYPAGINGQUEUE "not this process's":** the guest destroys a
  device first (its paging queues go with it), then sends
  DESTROYPAGINGQUEUE for the queue. vslop remembers the queues that
  went with a device (64 at most) and answers that DESTROYPAGINGQUEUE
  once with success. Any other refusal now says whether the queue is
  gone or belongs to another process.
- **UMDRIVERPRIVATE** queries are logged numbered, with the process,
  the size, the NTSTATUS, and the first 32 bytes of the guest's query
  and of the host's answer. The answers are unchanged. The numbering
  shows which queries come just before each CREATECONTEXTVIRTUAL.

### Owner decision: the display path, B first, then A (2026-12-29)

With GPU-P on, Windows composes the desktop on the RTX 3080 (the vGPU,
render only) and presents across adapters to the VirtIO display (a
display-only driver): the frame goes through system memory both
adapters reach. The owner chose:

- **B now:** the host GPU works on host memory that vslop owns (not
  guest RAM); vslop copies between that memory and the guest's pages
  when it must: at present and flush, at LOCK2/UNLOCK2, and on the
  fences that end GPU work. Simple and slower; the goal is the first
  picture.
- **A later:** guest RAM made as a section, only when GPU-P is on
  (other VMs unchanged), so the host GPU uses the guest's pages
  directly (EXISTINGHEAP / pSystemMem over guest RAM), for speed.

### Design: the cross-adapter and shared pieces on route B

Facts: dxgvmbus.h (Linux, GPL, facts only), d3dkmthk.h, the guest's
dxgkrnl (public symbols, facts only). Items marked "to check" are
unverified and come first in the next tests.

**What the guest sends for system memory.** An allocation the guest
backs with its own pages has the existing-sysmem bit in its per-
allocation flags. After CREATEALLOCATION returns, the guest names its
pages: SETEXISTINGSYSMEMPAGES (vGPU 66: device, allocation, page count,
offset in pages, then a u64 PFN per page, in pieces) when the host caps
say map_guest_memory (bit 0 at config 0xDC: we send 1, as a real host
does), otherwise SETEXISTINGSYSMEMSTORE (vGPU 45: device, allocation,
a GPADL). The Linux guest counts the pages from the allocation size in
the CREATEALLOCATION return. We return size 0 (user mode cannot learn
it), so the Windows guest's sender is the first thing to check.

**Host side, B.** For an existing-sysmem allocation:

- vslop allocates its own page-aligned buffer (VirtualAlloc, never
  guest RAM).
- The host allocation goes over that buffer (pSystemMem, or a standard
  EXISTINGHEAP allocation when there is no driver data).
- vslop records the guest's PFN list. Each page is checked as guest RAM,
  never device memory or the IoSpace, with limits per allocation and per
  process. The list is copied once, then used.

The open problem is the size. D3DKMTCreateAllocation2 needs the buffer
when it creates the allocation, but the size is the driver's answer and
is not returned to user mode. Possible answers:

1. A standard allocation (shared primary, staging, shadow) carries
   width, height and pitch, so the size is known.
2. Defer the host allocation until the page list arrives (the
   allocation is pages x 4 KB). This works only if the guest's sender
   does not need our size first: to check.
3. Refuse existing-sysmem with driver data until route A.

**When vslop copies (B).** Each allocation keeps a "newer side" mark:

- **Guest to host:** before the GPU may read the allocation. That means
  at UNLOCK2, at MAKERESIDENT, and before a submission when the guest
  side is newer. A submission's allocation list is not parsed: every
  resident sysmem allocation of the device that is "guest newer" is
  copied.
- **Host to guest:** after GPU work ends. That means when the context's
  fence passes the value of the last submission, at LOCK2, and before a
  present. The guest's dxgkrnl syncs before the display-only driver
  reads the shared surface: CDDSYNCGPUACCESS (vGPU 47), the present
  commands and FLUSHHEAPTRANSITIONS are the places to watch.

Each copy goes page by page through guest_mem (the PFN list), with
byte budgets per call.

**CDD on, the shared primary.** test64 with CDD on asked
DDIGETSTANDARDALLOCATIONDRIVERDATA (39) for a 1024x768 A8R8G8B8 shared
primary. The host driver's DxgkDdiGetStandardAllocationDriverData has no
D3DKMT equivalent. The B route:

- answer 39 with no driver data (both sizes 0, status 0);
- when the allocation comes with no driver data, create it on the host
  as a standard EXISTINGHEAP allocation of pitch x height over vslop's
  buffer.

To check: whether the guest's dxgkrnl accepts zero sizes, and whether
NVIDIA renders into a linear system-memory allocation. Hybrid laptops
present across adapters through exactly that kind of memory, so it is
plausible. CDD stays off by default until a test shows a picture.

**OPENRESOURCE (vGPU 32) and sharing.** The request carries device, NT
sharing flag, global share handle, allocation count and the size of the
driver data. The return is the resource, an NTSTATUS, then the
allocation handles.

- Inside one VM and one vslop process, a share is an entry in our object
  table. Opening it makes new guest handles for the same host
  resource and allocations, refcounted, with the host handles reused
  (they are valid in vslop's process). No host call is needed except
  the driver data query (D3DKMTQueryResourceInfo /
  D3DKMTOpenResource2 on the host's own share, to check).
- NT-handle sharing with the host (SHAREOBJECTWITHHOST 1021, a host NT
  handle back) stays refused.
- The display side never talks to us: the VirtIO display reads the
  guest pages of the cross-adapter surface. Those pages are only right
  if the host-to-guest copy has happened, which is why the copy points
  above matter.

**Order (B):**

1. What follows MAKERESIDENT in test70: waits and signals, then
   SUBMITCOMMAND.
2. Existing-sysmem allocations, with the size question answered from the
   guest's sender.
3. The copy points.
4. 39 with no driver data, behind CDD=on.
5. OPENRESOURCE.
6. The first picture.

Route A then replaces the buffer and the copies by guest pages wrapped
directly.

## Option C: Hyper-V's GPU partition (HCS)

Research of option (c) from test77 (2026-12-29, owner's OK; read-only,
nothing run on Windows yet). The question: can vslop's VM get Hyper-V's own
GPU partition, so that the host side of the vGPU channels is dxgkrnl's
kernel VSP (with a real VM process object, DXGPROCESSVMWP) and not vslop's
emulation, without a host driver and without own guest drivers?

Sources (facts only, no code copied):

- Microsoft's HCS and HDV documentation (learn.microsoft.com/virtualization/
  api/hcs, the same text in MicrosoftDocs/Virtualization-Documentation),
  including the schema reference and the WHP vPCI pages.
- microsoft/WSL (MIT): `src/windows/common/hcs.cpp` (AddMirroredGpu),
  `hcs_schema.h` (GpuConfiguration, FlexibleIoDevice),
  `HcsVirtualMachineBackend.cpp` (the VM document), `DeviceHostProxy.cpp`
  (HDV devices), `Dmesg.cpp` (the COM pipe).
- microsoft/hcsshim `internal/hcs/schema2` (the schema in Go).
- Windows 11 24H2 (10.0.26100.10248) `dxgkrnl.sys` and `vmwp.exe`,
  `gpupvdev.dll` 26100.9818, from Microsoft's symbol server, with public
  symbols; disassembly read for facts only.

### C.1 A WHP partition cannot get the kernel vGPU

- **No WHP call attaches a vGPU.** WinHvPlatform's only device calls are
  the vPCI ones (WHvAllocateVpciResource, WHvCreateVpciDevice, ...). They
  assign a PCI function to the partition through the IOMMU: an SR-IOV
  virtual function (WHV_SRIOV_RESOURCE_DESCRIPTOR), a whole device (DDA),
  or a resource from a registered provider. GPU-PV on a GeForce card such
  as the RTX 3080 is not a PCI function. It is the VMBus vGPU channel that
  dxgkrnl serves. WHP has nothing for that.
- **Who makes the DXGVIRTUALMACHINE** (dxgkrnl.sys, call graph from the
  public symbols):
  - The GPU-P virtual device in the VM worker is `gpupvdev.dll` (a vmwp
    plug-in). Its strings name `IOCTL_GPUP_GET_VALID_PARTITION_COUNTS`,
    `_SET_PARTITION_COUNT`, `_SET_PARTITION_DETAILS`,
    `_SET_PARTITION_VMBUS` and others (migration, dirty bitmaps).
  - dxgkrnl handles them in DpiFdoDispatchIoctl, on the GPU adapter's
    device object. One branch goes to DpiSetPartitionVmbus →
    DxgkDdiSetVirtualGpuVmBus → `DXGK_VIRTUAL_GPU_GPUP::SetVirtualGpuVmBus`
    (also `_PARAV`). Another goes to DxgkDdiCreateVirtualGpu.
  - SetVirtualGpuVmBus takes the calling process (PsGetCurrentProcess),
    makes its DXGPROCESS, and calls `DXGPROCESSVMWP::InitializeVmwpProcess`
    and `DXGVIRTUALMACHINE::InitializeVirtualMachine(handle, ...)`. That
    function makes the global channel
    (`DXG_HOST_GLOBAL_VMBUS::CreateVmBusChannel(handle, DXGPROCESSVMWP*)`)
    on a kernel VMBus server channel (strings
    "VmbServerChannelInitSetVmbusHandle", "EnsureServerVmBusInterface").
    The handle is the VM's kernel VMBus handle, from Hyper-V's own VMBus
    server.
  - vslop's VMBus is emulated in vslop's process. There is no kernel VMBus
    for a WHP partition that the VSP could bind to.
- **Gates on the way:**
  - The IOCTL branch that creates or destroys a vGPU (→
    DxgkDdiCreateVirtualGpu) calls
    DxgkpCheckProcessForVirtualMachineManagementAccess when the request
    comes from user mode (IRP RequestorMode). That check is
    RtlCheckTokenMembership against SeExports' LocalSystem SID. Only
    when dxgkrnl's DRT test setting is on does it also accept the
    Administrators SID. An elevated vslop is not enough.
  - dxgkrnl's own device IOCTL 0x234003 (DxgkDeviceIoctl, the VAIL VM
    object: 16-byte VM GUID in, 8-byte handle out) also makes a
    DXGPROCESSVMWP and a DXGVIRTUALMACHINE. It first calls
    CheckTokenForVMGroupMembership: the token must hold S-1-5-83-0
    (NT VIRTUAL MACHINE\Virtual Machines, the VM worker accounts), or it
    returns STATUS_PRIVILEGE_NOT_HELD. It also refuses a process in that
    group that is "not VMWP or VMMEM".
- **Conclusion for C.1:** a WHP partition cannot get the kernel vGPU. The
  kernel path wants a Hyper-V VM worker, LocalSystem, and a kernel VMBus
  for the partition, and vslop's process has none of the three. Running
  vslop as a SYSTEM service would not help, because the VMBus is still
  vslop's.

### C.2 What an HCS VM gives

HCS (computecore.dll; the vmcompute service) creates Hyper-V VMs from a
JSON document. The worker is Hyper-V's `vmwp.exe`, not the caller. WSL2's
utility VM and Windows Sandbox are made this way, and both get GPU-PV.

- **The GPU, WSL's way.** After HcsStartComputeSystem, WSL sends
  HcsModifyComputeSystem with
  `{"ResourcePath":"VirtualMachine/ComputeTopology/Gpu","RequestType":"Update",
  "Settings":{"AssignmentMode":"Mirror","AllowVendorExtension":true}}`.
  From schema 2.7 and build 22545 it also sends `DisableGdiAcceleration`
  and `DisablePresentation`. WSL uses schema 2.7 on Windows 11 and 2.3 on
  Windows 10.
- **GpuConfiguration** in the schema reference: AssignmentMode `Disabled`,
  `Default` (the POST GPU), `List` (AssignmentRequest maps a GPU device
  interface to a partition id, 0xffff for GPU-PV meaning "find one") or
  `Mirror` (all current and future GPUs). AllowVendorExtension is a bool.
  The documented `Topology` lists only Memory and Processor. `Gpu` is
  there in practice (WSL's path), but undocumented.
- **The VM document** (WSL): Owner, SchemaVersion,
  ShouldTerminateOnLastHandleClosed, VirtualMachine.StopOnReset,
  ComputeTopology (Memory.SizeInMB, AllowOvercommit, Processor.Count),
  Chipset (LinuxKernelDirect, or Uefi with BootThis VmbFs/ScsiDrive/
  Network/File), Devices (ComPorts on named pipes that the caller creates
  and vmwp connects to, Scsi with VHD/VHDX/ISO, VirtioSerial, Plan9,
  VirtualSmb, HvSocket, VideoMonitor, Keyboard, Mouse, FlexibleIov,
  VirtualPci, ...). Files that the VM opens get an ACE for the VM through
  HcsGrantVmAccess, which HcsRevokeVmAccess removes again.

### C.3 vslop's own devices in an HCS VM: the HDV API

HDV ("Host Device Virtualization", vmdevicehost.dll) lets a user-mode
process emulate **PCI devices** for an HCS VM. WSL does this today for its
virtio-net, virtiofs, virtio-pmem and 9p devices, in a separate device-host
process.

- **Declaring the device.** Add a `Devices.FlexibleIov` entry
  `{"<instance GUID>":{"EmulatorId":"<GUID>","HostingModel":"External"}}`
  (documented values Internal/External; WSL uses `ExternalRestricted`
  through HdvProxyDeviceHost). It can be in the create document or added
  later with a Modify.
- **The device host.** HdvInitializeDeviceHost(system) starts the host in
  the caller's process. HdvCreateDeviceInstance(host, HdvDeviceTypePCI,
  class GUID, instance GUID, HDV_PCI_DEVICE_INTERFACE, context) creates a
  device. Which GUID of the FlexibleIov entry is which argument is not
  documented: the tool passes EmulatorId as the class and the key as the
  instance, and the experiment confirms or refutes it.
- **The callbacks:** Initialize, Teardown, SetConfiguration, GetDetails
  (vendor/device/class IDs and the probed sizes of BAR0..5), Start, Stop,
  ReadConfigSpace/WriteConfigSpace (32-bit) and
  ReadInterceptedMemory/WriteInterceptedMemory (BAR index, offset,
  length).
- **Services to the device:**
  - HdvReadGuestMemory/HdvWriteGuestMemory, and
    HdvCreateGuestMemoryAperture (maps guest RAM into the caller, at most
    UINT32 bytes per aperture): this is the DMA path.
  - HdvDeliverGuestInterrupt (MSI address and data).
  - HdvRegisterDoorbell: a guest write to a BAR address sets an event, with
    no round trip.
  - HdvCreateSectionBackedMmioRange: a section mapped into a BAR. This
    gives a framebuffer or rings without intercepts.
- **What HDV does not give** (from the interface, to be confirmed):
  - no I/O-port BARs or legacy ports (the callbacks only take memory BARs);
  - no INTx (only MSI);
  - no ISA or platform devices.
  The devices sit on Hyper-V's virtual PCI bus (vPCI over VMBus). The
  guest needs vpci.sys (inbox in Windows) or pci-hyperv (Linux), as with
  the GPU-P vGPU itself.
- **What that means for vslop's devices:**
  - Devices that work with MMIO and MSI could be ported to HDV callbacks:
    AHCI (ABAR), e1000e (BAR0), xHCI, HDA, virtio-pci, and vslop's
    display with a section-backed framebuffer.
  - The platform could not be ported. CPU, APIC, I/O APIC, PIT, RTC,
    ACPI, firmware, PS/2 and VGA would be Hyper-V's.
  - Every intercepted MMIO access goes from vmwp to vslop's process (IPC).
    Under WHP the exit is handled in vslop's own process. Doorbells and
    section-backed ranges avoid most of that.

### C.4 Firmware, boot disk, display

- **Firmware:** Hyper-V's own UEFI (`Chipset.Uefi`, Secure Boot templates)
  or LinuxKernelDirect. hcsshim's schema has a `Chipset.FirmwareFile` with
  only a `Parameters` byte array, so it is not a way to load a custom
  image. vslop's OVMF and built-in BIOS would not run.
- **Boot disk:** Hyper-V's UEFI boots from its synthetic SCSI (VHD/VHDX/
  ISO), VmbFs, the network, or a file. An HDV AHCI disk would most likely
  not be bootable (Hyper-V's UEFI has no AHCI driver; not checked).
  - vslop's raw/VDI images would need converting.
  - The Win11 test disk would boot as a Hyper-V Gen2 guest. Its drivers
    and hardware IDs would change.
- **Display:**
  - `Devices.VideoMonitor` is Hyper-V's synthetic video. Its
    ConnectionOptions are RDP (AccessSids, NamedPipe). Hyper-V Manager
    and vmconnect do not list HCS VMs, so vslop would need an RDP client
    on that pipe.
  - Or vslop's own display as an HDV PCI device. The guest then needs a
    driver for it: VirtIO-GPU display-only is what vslop's Windows guests
    use today.
  - Or RDP into the guest over an HCN network. That network is another
    host object to create and delete.
- **The guest's GPU driver:**
  - With GPU-P the guest loads the host's NVIDIA UMD through the vGPU
    channel's driver-store commands. The host VSP has its own handlers
    for them (`VmBusGetDriverStoreFile` / `VmBusReadDriverStoreFile` in
    DXG_HOST_VIRTUALGPU_VMBUS).
  - Whether a Win11 guest then needs the usual HostDriverStore copy that
    Hyper-V GPU-P guests get is for the experiment to show.
  - WSL shares the driver folder over Plan9 for Linux.
  - No driver of vslop's is involved either way.

### C.5 Requirements

- **Feature:** HCS (computecore.dll, vmcompute) comes with the "Virtual
  Machine Platform" optional feature, which is what WSL2 needs. That
  feature exists on Home too; the full Hyper-V feature is not needed.
  vmdevicehost.dll is part of the same platform: WSL loads it for its HDV
  devices.
  - Windows Sandbox (Pro and up) is the precedent for a Windows guest with
    GPU-PV through HCS.
- **GPU:** the host driver must support GPU-PV (WDDM 2.9+ for WSL2's).
  The RTX 3080 does: WSL2 runs CUDA/D3D12 on it on this host
  (tools/gpup-wsl-probe.py, "Reference: a real host's answers").
- **Rights:**
  - HCS answers HCS_E_ACCESS_DENIED (0x8037011B) unless the caller is an
    administrator or a member of "Hyper-V Administrators" (HCSHResult
    page). That group is there when Hyper-V's management parts are
    installed; on Home it may not exist.
  - WSL2 does not ask users for admin rights because its VM is created by
    WslService, running as LocalSystem, which users reach through COM.
  - vslop in HCS mode would need an elevated start, the group, or a
    service of its own. The service would be ordinary user-mode code, not
    a driver, but it is installed on the host.
- **Not portable:** this mode exists only on Windows with the platform
  feature. Linux/KVM and plain WHP runs are unaffected.

### C.6 Verdict

- **GPU-P for a VM that HCS creates: feasible.** It is the WSL2/Sandbox
  path, and it gets the real kernel VSP, a DXGPROCESSVMWP, and the native
  DmaBufferPrivateDataSize. If the test77 hypothesis is right, the
  submissions would then succeed.
- **Attaching it to vslop's WHP partition: not possible.** See C.1.
- **vslop as an HCS-mode VMM: feasible only as a second, different
  backend.**
  - Hyper-V runs the CPU, the platform, the firmware and the boot disk.
  - vslop would keep only its PCI devices (through HDV) and its manager
    and UI.
  - That is a large change of what vslop is for this mode. It is still
    driverless and uses no own guest drivers.
- **Unknown until a host run:**
  - whether a VM created by a third-party program gets the GPU with the
    same JSON as WSL (likely: it is a public API, and Sandbox and WSL
    both use it);
  - whether an External HDV device in the caller's own process works on
    client Windows;
  - how the GUIDs map (C.3);
  - what a Windows guest needs for the driver store.

### C.7 The experiment: tools/gpup-hcs/gpup_hcs_probe.c

One C file, MinGW, no SDK: computecore.dll and vmdevicehost.dll are loaded
at run time. Build:

    x86_64-w64-mingw32-gcc -O2 -Wall -o build/gpup_hcs_probe.exe \
        tools/gpup-hcs/gpup_hcs_probe.c -lole32 -ladvapi32

It changes nothing on the host beyond the VM:

- The compute system is made with ShouldTerminateOnLastHandleClosed, so it
  ends with the tool, also on Ctrl+C or a crash.
- In linux mode there is an ACE for the VM on the kernel and initrd files,
  revoked at the end; `--no-grant` skips it.
- The COM pipe admits only SYSTEM, Administrators and S-1-5-83-0.
- Guest text is filtered to printable ASCII.

Steps, in an elevated prompt on the owner's host:

1. `gpup_hcs_probe service`: HCS present and this account allowed. It
   prints the supported schema versions.
2. `gpup_hcs_probe gpu --no-gpu`, then `gpup_hcs_probe gpu`: a 512 MB VM
   (Hyper-V UEFI, nothing to boot), started, then the GPU in Mirror mode.
   - The Modify's HRESULT and result document show whether HCS gives a GPU
     partition to a VM that is not WSL's.
   - Host side: the VM's worker (vmwp.exe) may show up in Task Manager's
     GPU column (not confirmed).
   - Then `gpu --gpu-at-create`, the GPU in the create document.
3. `gpup_hcs_probe linux bzImage initramfs.gz`, with the Linux bench's
   kernel and initramfs (tests/gpup_linux_bench.sh: WSL2 kernel with
   dxgkrnl, hv_vmbus and pci-hyperv; its init lists VMBus and PCI devices
   and runs gpup_dxgprobe). COM1 is printed.
   - Success means the guest's dxgkrnl logs "Adapter started" against the
     **real** VSP, and gpup_dxgprobe lists the RTX 3080's LUID. This is the
     same bench vslop's emulation runs on, now on Hyper-V's host side: the
     two logs can be compared message for message. With
     `dxgkrnl.trace=1` and the dxgdump patch (tools/gpup-wsl-kernel) the
     host's answers are logged.
   - Risk: the bench kernel is built from tinyconfig for vslop's machine.
     If it lacks something Hyper-V's LinuxKernelDirect needs (ACPI, the
     legacy UART), it stays silent. The WSL kernel config is then the
     fallback.
4. The same with `--hdv`. A test PCI device (1b36:0005, class ff, 4 KB
   BAR0) emulated in the tool's own process.
   - HdvInitializeDeviceHost/HdvCreateDeviceInstance succeed or fail with
     a code.
   - The guest's PCI list shows the device.
   - `[hdv]` lines show which config-space offsets vmwp forwards and the
     BAR accesses.
   - This answers whether vslop could bring its own devices into such a
     VM.
5. Only if 2-4 work, and the owner wants to go on: a Windows guest. That
   needs a VHDX copy of the Win11 test disk on Synthetic SCSI, Uefi
   BootThis ScsiDrive, the GPU, and a way to see the screen (C.4). It
   would test that D3D11 submissions succeed on the real VSP, which is the
   test77 question, and that Device Manager shows the RTX 3080. This step
   is not in the tool yet.

What the owner would need on the host:

- the "Virtual Machine Platform" feature (already on, since WSL2 runs);
- an elevated prompt for the tool;
- nothing else for steps 1-4. Step 5 needs a VHDX and, for the screen,
  possibly an HCN network or an RDP client on the VideoMonitor pipe.

### C.8 First host runs (steps 1-2) and step 3

The owner's runs on Windows 11 build 26300 with the RTX 3080, elevated:

- `service`: S_OK, but with a null query the answer is `{}`. The tool then
  fell back to schema 2.1. WSL asks with `{"PropertyTypes":["Basic"]}` and
  reads `SupportedSchemaVersions`; the tool now does the same, and assumes
  2.3 if no versions come back.
- `gpu --no-gpu`: create, start, 60 s Running, terminate: all S_OK.
- `gpu`: create and start S_OK, and **HcsModifyComputeSystem on
  `VirtualMachine/ComputeTopology/Gpu` (Mirror) S_OK**. The state stayed
  Running and terminate was S_OK. So HCS assigns the GPU partition to a VM
  that is not WSL's.
- `gpu --gpu-at-create` at schema 2.1: 0x8037010D "The virtual machine or
  container JSON document is invalid". It is to be repeated with the real
  schema version. WSL only ever adds the GPU after start.

Step 3, the Linux guest (in this branch):

- **Kernel:** `bzImage-dxgdump2` (tools/gpup-wsl-kernel). This is the WSL
  config kernel, with the dxgdump trace patch that logs the messages to
  and from the host in hex (`dxgkrnl.dump=200` is on the tool's default
  command line). It is used instead of the bench's tinyconfig kernel,
  because Hyper-V's direct kernel boot is what WSL's config is made for.
- **initramfs:** `tools/gpup-hcs/make_initramfs.sh`. It holds a static
  busybox, gpup_dxgprobe, cudaprobe and glibc from the build machine. Its
  init:
  1. waits up to 40 s for /dev/dxg and an adapter (the GPU arrives after
     start);
  2. lists the VMBus devices (device and class ids) and PCI devices;
  3. prints dxgkrnl's log;
  4. runs gpup_dxgprobe;
  5. if NVIDIA's libraries are in the image, runs nvidia-smi and cudaprobe,
     with the submission dumps on;
  6. powers off.

  The tool waits for that with HcsWaitForComputeSystemExit. Checked under
  QEMU/KVM: no GPU there, so the steps up to dxgprobe and the
  library/glibc part were tested with a stand-in library.
- **3b, a submission from a VM process to the real host:**
  - A raw /dev/dxg submit with no vendor library is not workable. Creating
    the context (CREATECONTEXTVIRTUAL) and submitting both carry NVIDIA's
    private-data formats, which only NVIDIA's user-mode driver builds.
    Anything else would send the kernel driver data it does not expect
    (option e).
  - So 3b uses NVIDIA's own CUDA library for WSL, as WSL does:
    - `--wsl-libs C:\Windows\System32\lxss\lib` gives /usr/lib/wsl/lib;
    - `--nv-store <the nv_dispi.inf_amd64_* folder of the running driver>`
      gives /usr/lib/wsl/drivers/<name>, the driver-store path the CUDA
      library looks for.
  - The tool appends those files on the host as a second, uncompressed
    cpio archive to a temporary copy of the initrd, so they never leave
    the machine, and deletes the copy at the end.
  - `tools/gpup-hcs/cudaprobe.c` loads libcuda.so.1 with dlopen (public
    driver API only, no toolkit needed). It creates a context and lets the
    GPU fill 1 MB with cuMemsetD32. It then reads the buffer back and
    checks it, and times 1000 more submissions.
  - A correct read-back means the real host side accepts submissions from
    this VM's process. That is the test77 question, answered for Hyper-V's
    own GPU-P from a VM created by our own program.
- `tools/gpup-hcs/hcs-3.cmd` runs 3.0 (schema), 3.1 (GPU at create), 3a
  and 3b. It finds the driver-store folder from Win32_VideoController's
  InstalledDisplayDrivers.

### C.9 hcs-3: the guest ran, but no output reached us; NanaBox

The owner's hcs-3 runs (Windows build 26300):

- **Schema versions:** the Basic query answers
  `SupportedSchemaVersions: [{2,11}]`; the probe used 2.7.
- **GPU at create:** 0x8037010D "JSON document is invalid" at 2.7 too.
  NanaBox's own code notes that the GPU "need to add at runtime" and only
  sends it as a Modify. So `--gpu-at-create` is a dead end; the run-time
  Modify works.
- **3a and 3b:** create, start and Modify(Gpu) all S_OK. The VM then ended
  with `GracefulExit`, `SystemExit: Shutdown, Initiator GuestOS` and
  `WorkerExit: PowerOff`: the kernel booted and the init ran to its
  poweroff. In 3b, 39 files (947 MB) were added to the initrd.
- **But nothing came over COM1** ("ConnectNamedPipe failed: 995", the
  cancel at the end). The tool had made the pipe itself, with at most one
  instance. For a Hyper-V VM's COM port the VM worker is the pipe
  **server**; one connects to it as a client, as with PuTTY. NanaBox
  likewise only names the pipe in the document. So the worker could not
  create its pipe and the guest's output went nowhere.

The fix (this branch):

- The tool no longer creates the pipe. It connects to the worker's pipe as
  a client, retrying every 20 ms from before the start.
- **A second path that does not depend on COM1:** the guest's init pipes
  all its output through `hvlog` (tools/gpup-hcs/hvlog.c). hvlog writes it
  to COM1 and also sends it to the host over an HvSocket (AF_VSOCK, CID 2,
  port 50123; Hyper-V maps that to service id
  `0000c3cb-facb-11e6-bd58-64006a7986d3`). The tool listens on that service
  for the VM's id. The VM document's `Devices.HvSocket.HvSocketConfig`
  lets SYSTEM and Administrators bind and connect, as WSL's does with its
  user's SID.
- Lines are tagged `com1|` and `hv|`.
- Paths under the user profile are printed as `%USERPROFILE%` (the hcs-3b
  log had the user name in the temporary initrd's path). Tool output is not
  committed either way.
- `tools/gpup-hcs/hcs-4.cmd` reruns 3a and 3b.

NanaBox (github.com/M2Team/NanaBox, MIT; read for facts, no code taken)
also shows the pieces for step 5, a Windows guest:

- **The screen:** `VideoMonitor.ConnectionOptions` with
  `NamedPipe: \\.\pipe\<name>.BasicSession` and `AccessSids: [the user's
  SID]`. The RDP ActiveX control connects to that pipe through
  `IRDPENCNamedPipeDirectConnector`.
- **The host driver store for the guest:**
  - Plan9 shares on port 50001: `HostDriverStore` = System32\DriverStore,
    `NanaBox.HostDrivers` = DriverStore\FileRepository,
    `NanaBox.HostLxssLib` = System32\lxss\lib;
  - or VirtualSmb shares with the same names.

### C.10 hcs-4: real GPU-P in our own HCS VM; the NVIDIA libraries do not start

hcs-4 (both output paths worked):

- **The guest gets Hyper-V's real GPU-P.**
  - The vGPU channels are offered. OPENADAPTER returns handle 0x40000000,
    version 44.
  - GETINTERNALADAPTERINFO reports "NVIDIA GeForce RTX 3080": device types
    0xc03, copy mode 1, DDI 0x11007, flags 0x970.
  - The AMD iGPU is a second adapter, because Mirror assigns every GPU.
  - gpup_dxgprobe lists 2 adapters, ADAPTERTYPE 0x91 and 0x20A1.
  - These answers come from the real host side, and the dxgdump kernel
    logged them in hex for comparison with vslop's.
- **The NVIDIA libraries do not start.** nvidia-smi: "Failed to initialize
  NVML: GPU access blocked by the operating system". cudaprobe: cuInit
  304 (CUDA_ERROR_OPERATING_SYSTEM). The kernel log shows no
  /dev/dxg traffic at all after gpup_dxgprobe's: no CREATEPROCESS for
  nvidia-smi or cudaprobe. So the libraries fail before they open the
  adapter: a library that does not load, or a file or path they look for.
- **The driver-store folder** taken from Win32_VideoController was
  `nvmd.inf_amd64_<hash>`. Whether that is the folder that holds the Linux
  user-mode files (libcuda.so.1.1, ...) was not checked.

hcs-5 (this branch):

- `hcs-5.cmd` lists the folders that InstalledDisplayDrivers names, every
  FileRepository folder that has `libcuda.so.1.1`, and the files of
  lxss\lib. It takes the folder that has libcuda.so.1.1.
- The init lists /usr/lib/wsl/lib and /usr/lib/wsl/drivers. It reports
  every library there with a dependency the loader cannot resolve
  (`ld-linux --list`).
- It runs nvidia-smi and cudaprobe under strace (the build machine's
  strace and its libraries are in the image) and prints the file and ioctl
  calls that fail or touch dxg/wsl.
- dxgdump: all messages are dumped for nvidia-smi (dump_sel=0, dump=400).
  For cudaprobe only the context and submission messages are dumped
  (dump_sel=1, dump_sum=5000, dump=400).

### C.11 hcs-5: Microsoft's libdxcore was missing

hcs-5:

- **The driver-store folder was right.** `nvmd.inf_amd64_<hash>` holds
  libcuda.so.1.1, and it appears at /usr/lib/wsl/drivers/<that name>.
- **libdxcore.so was missing.** The loader reports "libdxcore.so: cannot
  open shared object file" for NVIDIA's libraries, and strace shows about
  100 failed lookups of it. NVML's "GPU access blocked" and cuInit 304
  follow from that.
- **Why it was missing:** on this host, System32\lxss\lib holds only
  NVIDIA's files. WSL (microsoft/WSL, WslCoreVm.cpp) shares two folders
  for /usr/lib/wsl/lib:
  - the inbox `%SystemRoot%\System32\lxss\lib`;
  - the packaged `<WSL install path>\lib` (WSL_GPU_LIB_PATH, normally
    `C:\Program Files\WSL\lib`), where Microsoft's libdxcore.so,
    libd3d12.so and libd3d12core.so live now.

  The guest overlays the packaged folder on the inbox one, so the packaged
  files win.

hcs-6 (this branch):

- `--wsl-libs` may be given up to 4 times. Later folders replace earlier
  files of the same name; checked under QEMU.
- `hcs-find.ps1` gives the inbox folder first, then the packaged folder
  that has libdxcore.so. It looks in Program Files\WSL\lib, then
  WindowsApps\MicrosoftCorporationII.WindowsSubsystemForLinux_*\lib. It
  also gives the NVIDIA driver-store folder, and writes a report of what
  is where.
- `hcs-6.cmd` runs it.
- The image also gets glibc's libutil.so.1 (libcudadebugger wants it).
- strace and the dxgdump settings are as in hcs-5.

### C.12 hcs-6: nvidia-smi works; cuInit crashes without nvcubins.bin

hcs-6:

- **nvidia-smi works in our own HCS VM.** It reports driver 610.57.01
  (KMD 610.88, CUDA UMD 13.3), the RTX 3080 with 10240 MiB, and live
  usage. So a plain Linux guest in a non-WSL HCS VM gets the full
  GPU-P path: the adapters, the driver store queries and NVML.
- **cudaprobe died inside cuInit with SIGSEGV** and printed nothing
  (the shell's "Segmentation fault" came before the strace lines). The
  trace before the crash:
  - libcuda.so.1, libdxcore.so and /dev/dxg are opened, then the
    driver store's libcuda.so.1.1 and libnvdxgdmal.so.1;
  - /dev/nvidia-uvm is missing, as in WSL;
  - CREATEDEVICE, CREATEPAGINGQUEUE (0x07), CREATESYNCHRONIZATIONOBJECT
    (0x10), ESCAPE (0x0d) all return 0, and so does CREATECONTEXTVIRTUAL
    (ctx 0x40000040, node 0, private data 3569 bytes);
  - libcuda then opens `<driver store>/nvcubins.bin`: ENOENT;
  - DESTROYPAGINGQUEUE (0x1c), DESTROYSYNCHRONIZATIONOBJECT (0x1d) and
    DESTROYDEVICE (0x19) follow, and then the crash. No submission was
    made, so dump_sel saw none (it already covers CREATEHWQUEUE and
    SUBMITCOMMANDTOHWQUEUE).
- **Why nvcubins.bin was missing:** `--nv-store` copied only the *.so*
  files and the files without an extension. WSL shares the whole folder.

hcs-7 (this branch):

- `--nv-store` also copies *.bin files (nvcubins.bin). The Windows DLLs
  and .sys files are still left out (`--nv-all` takes everything).
- cudaprobe's stdout is unbuffered. It prints a line before cuInit, and
  on a fatal signal it prints the faulting module+offset and a short
  frame-pointer walk.
- The init runs cudaprobe once alone (`timeout 60`, exit code printed),
  prints the `dxgdump: NAME` summary lines, then runs it under
  `strace -f` with the exit/signal lines and the trace's tail kept.
- `hcs-7.cmd` runs it, writing hcs-7-libs.txt and hcs-7b-cuda.txt.


### C.13 hcs-7: real CUDA work in our own HCS VM (option C proven)

hcs-7, the RTX 3080 host, elevated:

```
cudaprobe: cuInit ok; RTX 3080, 10239 MB
cudaprobe: cuCtxCreate, cuMemAlloc, cuMemsetD32, cuCtxSynchronize, cuMemcpyDtoH ok
cudaprobe: read back 262144 words, 0 wrong: GPU WORK OK
cudaprobe: 1000 submissions in 0.184 s
```

- The dxgdump kernel logged 1236 `SUBMITCOMMAND` lines (private data 860
  and 916 bytes, async messages) and 16 contexts on nodes 0, 4, 5, 10, 14,
  15 and 16.
- **The missing piece was nvcubins.bin** from the driver store folder
  (C.12). With it, cuInit gets past its teardown path.
- **What this proves:** a VM that vslop's tool creates through HCS, with a
  plain Linux kernel and initramfs (not WSL), gets Hyper-V's full GPU-P:
  - adapters, driver store queries, NVML;
  - contexts and GPU submissions that the host accepts and runs;
  - read-backs that are correct.

  No driver of ours is involved, on the host or in the guest. It is the
  test77 question answered on the real host side: submissions from a VM's
  processes work when Hyper-V's vmwp/VSP drive the partition.
- About 5.4 µs per cuMemsetD32 submission through the whole stack.

## Option C, step 5: a Windows 11 guest in an HCS VM (plan)

Goal: the owner's first picture of a Windows 11 guest running on Hyper-V's
GPU-P, created by our tool. The picture should show:

- the desktop;
- Device Manager with the RTX 3080 working (no yellow mark);
- a D3D11 program spinning, with its FPS and adapter name.

Smallest viable path, no host changes to vslop itself. Nothing in this
section is built yet.

### 5.1 The boot disk

**The disk.** We use a COPY of the Win11 test VM's disk: the VDI in the
owner's `Windows11` VM folder, with the VM shut down. DEV.vdi and every
other disk stay untouched. The tool only reads the source.

Facts about that guest (docs/STATE.md, AGENTS.md):

- Windows 11 Home 23H2, installed under vslop's OVMF, so the disk is GPT
  with an ESP.
- `-tpm` (state encrypted for the Windows user), `-hyperv on`, e1000e.
- BitLocker off, autologon as administrator, UAC without a prompt.

**The conversion tool.** Options that run on the host without installs:

- `Convert-VHD`: needs the Hyper-V PowerShell module, which comes with the
  Hyper-V feature. The host has only Virtual Machine Platform, so it is
  most likely absent.
- qemu-img for Windows: a download, so it does not qualify.
- VBoxManage clonemedium: only if VirtualBox is installed.
- vslop: reads VDI, but writes only raw/VDI (and OVA's VMDK).
- **Chosen: a `vdi2vhd` mode in gpup_hcs_probe**, writing a *dynamic VHD*.
  - HCS's `VirtualDisk` attachment takes .vhd as well as .vhdx (vhdmp
    goes by the file).
  - Dynamic VHD is about 150 lines: footer, dynamic header, BAT, 2 MB
    blocks each with a sector bitmap. VHDX needs CRC32C headers, a region
    table, metadata and a BAT with chunk bitmaps, which is about 3 times
    the code for nothing we need.
  - VHD's limit is 2040 GB.
  - Blocks that are all zero are not written.
  - The file is an ordinary one: Hyper-V refuses a virtual disk whose file
    is sparse, compressed or encrypted.
  - Checked on Linux before it goes to the owner: `qemu-img check` and
    `qemu-img compare` against the VDI, with VDIs made by qemu-img and
    vslop.
  - **Snapshots:** if the VM has any, the current state is an overlay VDI
    on its parents. `vdi2vhd OUT.vhd TOP.vdi [PARENT.vdi ...]` reads each
    1 MB block from the first image that has it:
    - an unallocated entry (0xFFFFFFFF) means "ask the parent";
    - a zero entry (0xFFFFFFFE) means zeros.

    Each image's UUID is checked against its child's parent UUID.
  - **Alternative with only inbox code** (kept in reserve):
    CreateVirtualDisk for a VHDX, AttachVirtualDisk, then raw writes to
    `\\.\PhysicalDriveN`. It needs admin and races with volume mounting,
    so it is not the first choice.

**AHCI → Hyper-V SCSI.** Under vslop, Windows boots from AHCI (storahci).
Under Hyper-V Gen2 it boots from storvsc on vmbus. Both drivers are
inbox. Windows 8 and later converted with disk2vhd boot on Gen2 as they
are, because vmbus and storvsc are boot-start on client SKUs. That is
expected, not checked, on this image.

- The prep script (5.5) reads `HKLM\SYSTEM\CurrentControlSet\Services\{vmbus,storvsc}\Start`
  while the VM still runs under vslop.
- If either is not 0, it sets 0 and clears `StartOverride`.
- No offline registry edit and no fallback boot are needed.

**Firmware.**

- HCS `Chipset.Uefi` without `BootThis`. Hyper-V's UEFI has fresh
  variables, finds no "Windows Boot Manager" entry, and falls back to
  `\EFI\BOOT\BOOTX64.EFI` on the ESP, which Windows setup writes.
  AppSandbox (MIT, read for facts) also leaves BootThis out.
- **Secure Boot:** `ApplySecureBootTemplate: Skip` at first. The image
  boots with Secure Boot on and off under vslop. Later: `Apply` with the
  Microsoft Windows template `1734c6e8-3154-4dda-ba5f-a874cc483422`.
- **TPM:** none at first.
  - Windows 11 checks for a TPM only in setup and feature updates.
  - BitLocker is off, so there is no recovery prompt.
  - TPM-bound secrets (a Windows Hello PIN) stop working. The password
    autologon does not use them.
  - Later, as AppSandbox does: `SecuritySettings: {EnableTpm: true,
    Isolation: {IsolationType: GuestStateOnly}}` plus a guest state file
    from `HcsCreateEmptyGuestStateFile`. That is a new vTPM, not vslop's
    TPM state.
- **Activation:** the hardware changes (new SMBIOS, new disk controller),
  so Windows may report itself as not activated. That does not matter for
  the test.
- **The disk's identity:** the GPT disk and partition GUIDs are copied
  bit for bit, so the BCD's references still match.

### 5.2 The NVIDIA driver files in the guest

**What a Windows GPU-P guest needs.** AppSandbox does this with Plan9
shares and its guest agent copying to `HostDriverStore`; Easy-GPU-PV
(no licence, facts only) does it from the host. Both deliver the same:

- the host's driver package folder, copied to the guest's
  `C:\Windows\System32\HostDriverStore\FileRepository\<package>`. On
  this host that is `nvmd.inf_amd64_<hash>`, driver 610.88. The folder
  name changes with every driver update.
- the files the package puts directly in System32 (nvapi64.dll and
  others) and SysWOW64, copied to the same places in the guest.

The guest's kernel-mode side is the Hyper-V vGPU; no NVIDIA kernel
driver runs in the guest. docs/GPUP_SETUP.md and tools/gpup-driverstore.ps1
already describe this copy for vslop's own GPU-P (test45). It is not
known whether it was done in the test VM, so the prep script checks.

**Delivery.** This is done *before* the conversion, while the VM runs
under vslop, and we can do it hands-off:

- The host folder goes into the test share with a non-elevated copy
  (hcs-find.ps1 already finds the folder).
- vslop's guest agent copies it into place (`agent-files`, or the prep
  script from the share as administrator).
- No VHD mounting on the host is needed.

**Fallback.** `Mount-DiskImage` on the VHD (Storage module, inbox, admin),
then robocopy and `reg load` for anything missed, then `Dismount-DiskImage`.

### 5.3 The screen

**What HCS offers:** `Devices.VideoMonitor`, Hyper-V's synthetic video. A
Windows guest has the inbox driver for it ("Microsoft Hyper-V Video").

- AppSandbox notes that vmwp crashes (0xC0000005) for Windows guests
  without a VideoMonitor, so it is always in the document.
- `ConnectionOptions {NamedPipe, AccessSids}` serves Hyper-V's "basic
  session" RDP on a pipe; NanaBox connects the inbox mstscax control to it
  (C.9).
- `Keyboard` and `Mouse` are synthetic devices, also inbox.

The desktop is drawn on the synthetic display. D3D11 renders on the GPU-P
adapter and is copied across to it, as in every Easy-GPU-PV VM.

Choices, simplest first:

- **(a) Screenshots from inside the guest over an HvSocket. Chosen for
  the first picture.**
  - A small MinGW program, `hvshot.exe`, runs in the autologon session
    from the HKLM Run key.
  - Every 2 s it BitBlts the desktop and sends a BMP (or PNG through WIC,
    which is inbox) to the host over AF_HYPERV. That is the same socket
    as hvlog, on another port.
  - The probe tool writes `shot-NNN.png` next to its log.
  - No driver, no network, no RDP code.
  - The guest's HvSocket service needs no registration: HCS's
    `HvSocket.HvSocketConfig.ServiceTable` covers the host side.
  - AppSandbox sends frames the same way, but from its own Indirect
    Display Driver; we only capture GDI.
- **(b) An RDP viewer on the VideoMonitor pipe** (mstscax with
  `IRDPENCNamedPipeDirectConnector`, all inbox).
  - Live and interactive, so the owner can use the guest.
  - About 300-500 lines of COM in C.
  - Step 5b, after the first picture.
- (c) RDP into the guest over an HCN network: another host object to
  create and delete, and the guest's RDP server (Home has none). Not
  chosen.
- (d) AppSandbox's IDD: a guest display driver of our own, which the
  owner's rules forbid. Not chosen.

### 5.4 Driving the guest

- **COM1.** HCS `ComPorts` works for Windows guests too; AppSandbox leaves
  it out only because it does not need it.
  - The test VM had EMS/SAC on COM1 under vslop (the agent was started
    from SAC).
  - The probe tool's COM reader gets a writer, so SAC's `cmd` channel can
    run commands: a driving channel with no network and no agent.
- **HvSocket log.** The prep script's logon task writes its results over
  the same HvSocket path: dxdiag /t, `pnputil /enum-devices /class
  Display`, the Windows nvidia-smi.exe from HostDriverStore,
  Get-PnpDevice status.
- **vslop's guest agent** speaks virtio-serial, which this VM does not
  have. An AF_HYPERV transport for vslop-agent is later work, and only
  if option C becomes a backend.
- **Network:** none for step 5.

### 5.5 Additions to gpup_hcs_probe

- **`vdi2vhd OUT.vhd TOP.vdi [PARENT.vdi ...]`** (5.1). No admin needed.
- **`windows VHD [--seconds N] [--secure-boot] [--tpm] [--gpu mirror|list]`:**
  - schema 2.7 as before;
  - `Chipset.Uefi {Console: Default}` with the Secure Boot setting;
  - Memory 8192 MB, 2 processors;
  - `Scsi.Primary.Attachments.0 {Type: VirtualDisk, Path}`, with
    HcsGrantVmAccess on the VHD;
  - `VideoMonitor {1024x768}`, `Keyboard {}`, `Mouse {}`;
  - `ComPorts.0` on the pipe;
  - `HvSocket` with the log and shot ports;
  - start the VM, then add the GPU.
- **The GPU:** `Mirror` as now, or `List` with `AssignmentRequest {"<the
  RTX 3080's GPU-partition interface path>": 65535}`, so the AMD iGPU
  stays out.
  - The path comes from SetupDiGetClassDevs on the GPU-partition adapter
    interface `{064092b3-625e-43bf-9eb5-dc845897dd59}`, read in AppSandbox.
  - The tool lists those paths in `service` mode.
- **Running:** the VM runs until `--seconds` or Ctrl+C, then the tool
  shuts it down (HcsShutDownComputeSystem, then terminate).
- **Output:** the COM1 writer (stdin lines to the pipe) and the shot
  receiver, which writes PNG files.
- **Guest programs**, in tools/gpup-hcs/win/, built with MinGW:
  - `hvshot.exe`;
  - `d3dspin.exe`: a D3D11 rotating cube on the adapter with vendor
    0x10DE, chosen with DXGI's EnumAdapters. The adapter name, FPS and
    frame count go in the window title and once a second to the HvSocket
    log.
- **The prep script `gpup-win-prep.ps1`**, run in the test VM under vslop
  as administrator:
  - checks for and copies HostDriverStore and the System32 extras;
  - checks the vmbus/storvsc start types;
  - reports `manage-bde -status`;
  - copies hvshot/d3dspin to C:\vslop-gpup;
  - sets HKLM Run entries for `hvshot`, `d3dspin` and
    `mmc devmgmt.msc` (the shot shows the Display adapters entry);
  - writes the report.
  - The Run entries do nothing under vslop: the HvSocket connect fails
    and hvshot exits.

### 5.6 Who does what

We automate, hands-off:

- build vdi2vhd, the windows mode and the guest programs, and check them
  on Linux, Wine and QEMU;
- through vslop_mgr: start the test VM, run the prep script with the
  agent, shut it down cleanly.

The owner:

1. Once, non-elevated: copy the NVIDIA driver package folder into the
   share for the prep step (`hcs-w0.cmd`, using hcs-find.ps1). If vslop_mgr
   can read the driver store directly, this step goes away.
2. With the test VM shut down, in an elevated prompt: `hcs-w1.cmd`.
   - It converts the copy (`vdi2vhd`, minutes for some tens of GB; the
     copy takes as much room as the guest's data).
   - It boots the copy with the GPU for 10 minutes, saving screenshots and
     the log.
3. Look at the shots, or send them.
4. After a host driver update: rerun the prep step. The HostDriverStore
   folder name changes.

### 5.7 Effort

| Part | Agent time |
|---|---|
| vdi2vhd and its Linux checks | 0.5-1 day |
| windows mode, GPU List, COM1 writer, shot receiver | 0.5-1 day |
| hvshot, d3dspin, prep script | 1 day |
| first host run, fixes | 0.5-1 day (2-3 owner runs) |
| **First picture** | **about 3 days** |
| RDP pipe viewer (5b, optional) | 1-2 days |

Risks, most likely first:

- the first boot on storvsc (INACCESSIBLE_BOOT_DEVICE): the prep check
  covers it;
- vmwp's Windows-guest needs beyond AppSandbox's document;
- HostDriverStore mismatches: yellow mark, code 43;
- the screenshot task starting before the desktop is ready: it retries.


### 5.8 Built (first version, not yet run on the host)

The owner decided to keep both backends: vslop's WHP stays the default,
and HCS becomes an optional GPU-P mode for Windows guests on Windows
hosts. The pieces of 5.5, on research/gpup-hcs:

- **`tools/gpup-hcs/vdi2vhd.c`**, used by the probe's `vdi2vhd` mode and
  also built on Linux for tests.
  - Checked against VDIs made by qemu-img and by vslop `-create`, and
    against a hand-made differencing VDI on its base: `qemu-img compare`
    finds the raw contents and the VHD identical.
  - The test VDI has an odd size (103.5 MB), allocated, zero and
    unallocated blocks, and a block of zeros over an allocated parent
    block.
  - The footer's creator is "win ", so readers take the size from the
    footer as Hyper-V does; qemu-img reports the exact byte size.
  - The checks also covered: a differencing image given alone, chain order
    and UUID mismatches. Only base file names are printed.
- **`gpup_hcs_probe windows VHD`**:
  - the create document of 5.5, with StopOnReset false (Windows may
    restart once on new hardware);
  - the VHD granted to the VM and revoked at the end;
  - GPU `List` with the GPU partition interface path that contains
    VEN_10DE (two tries), else Mirror. `service` lists the paths.
  - `--out`: the HvSocket item receiver (5000 items, 32 MB each, 2 GB in
    all, a 30 s receive limit; host-chosen file names);
  - `--com-in FILE`: lines go to COM1 with CR, and `!stop` asks the guest
    to shut down (60 s), then terminates. The COM1 handle is now
    overlapped, read and written at once.

  Checked under Wine against a stub computecore.dll that logs the calls:
  the document parses as JSON, and the order is grant, create, start,
  GPU, wait, terminate, revoke.
- **`tools/gpup-hcs/win/hvshot.c`**: probe, text, shots with
  `-watch FILE`, and save (checked under Wine: a PNG of the screen).
- **d3dspin**: built from `origin/tools/d3d-spin` (a51dd32), unchanged.
  It renders on the first hardware adapter.
- **`win/gpup-win-prep.cmd`** and **`.ps1`**, **`win/gpup-logon.ps1`**:
  - The prep copies itself to C:\vslop-gpup, then runs elevated.
  - The logon task runs elevated in the user's session. That is needed
    to place Device Manager's window, which auto-elevates.
  - The logon script exits at once unless the host's service answers.
- **`hcs-w0.cmd`/`.ps1`** (host, not elevated) and **`hcs-w1.cmd`** (host,
  elevated). hcs-w1.cmd refuses a VDI next to snapshots.cfg or a
  Snapshots folder.

The PowerShell scripts parse without errors (pwsh 7.4); they have not run
on Windows yet.

Run order:

1. Host, not elevated: `hcs-w0.cmd` fills `win11-out\share\gpup-win`.
2. In the test VM under vslop: Win+R `Z:\gpup-win\gpup-win-prep.cmd`. The
   report lands next to it. Then shut the VM down from Start.
3. Host, elevated: `hcs-w1.cmd <the VM's disk.vdi>` converts the disk and
   boots it for up to 15 minutes. Screenshots go to `hcs-w1-out\`.


### 5.9 Runs 1-2 and run 3

**Run 1** (`--gpu list`, only the RTX 3080's GPU partition interface path):

- HCS accepted the Modify (hr 0), but the guest got no vGPU.
  - Device Manager listed only phantom RTX 3080 entries left from earlier
    installs.
  - d3dspin saw only the Basic Render Driver.
  - nvidia-smi could not communicate with the driver.
- The document matches the schema ("In GPU-PV, string is GPU device
  interface, and uint16 is 0xffff") and AppSandbox's and NanaBox's. Why
  it fails is open.
- **Mirror is now the default; List stays an option.**
- `HcsShutDownComputeSystem` answered 0x80070032 (ERROR_NOT_SUPPORTED): the
  VM had no Shutdown integration service. So `!stop` ended in a forced
  terminate.

**Run 2** (`--gpu mirror`, the coordinator's hcs-w2.cmd):

- **Device Manager: "NVIDIA GeForce RTX 3080", working.**
- The AMD iGPU is listed with CM_PROB_FAILED_POST_START. That is expected:
  its driver package is not in the guest.
- nvidia-smi in the guest works (610.88, WDDM).
- d3dspin chose the RTX 3080 (feature level 11_1), but
  `CreateSwapChainForHwnd` with flip discard failed with E_INVALIDARG.
  The window lives on Hyper-V's synthetic display, and the vGPU is
  render-only.

**Changes for run 3:**

- **d3dspin** (branch tools/d3d-spin, 9f8e8e5):
  - The swap chain is made by the render adapter's own factory.
  - It falls back flip discard → flip sequential → discard (blt) → GDI
    (offscreen render, read-back, SetDIBitsToDevice). A failing Present
    also falls to the next mode.
  - `-present MODE` starts the chain at a given mode.
- **The probe:**
  - `VirtualMachine.Services {Shutdown, Heartbeat}`.
  - HcsShutDownComputeSystem, retried with `{"Mechanism":
    "IntegrationService","Type":"Shutdown"}`.
  - A fallback: a type 3 "cmd" request that `hvshot shots` makes every
    round, answered "shutdown" once the host wants the guest down. hvshot
    then runs `shutdown /s /t 5 /f`.
  - `--in DIR`: a type 3 "files" request serves DIR's plain-named files
    (32 files, 32 MB each, 128 MB in all).
  - Checked under Wine, with a TCP stand-in for the HvSocket
    (`VSLOP_HV_TCP`, test only) and the stub computecore: fetch, shots,
    and the shutdown command all worked.
- **gpup-logon.ps1:** first `hvshot fetch`. The served files replace
  C:\vslop-gpup's, and a changed gpup-logon.ps1 restarts itself once. New
  guest programs then reach the VHD at the next boot without mounting it.
- **hcs-vhd-put.ps1:** puts these files into the VHD once (Mount-DiskImage,
  elevated), because the converted disk still has the old logon script.
- **hcs-w3.cmd:** the one-time put, then Mirror with `--in hcs-w3-in`.

**Run 3** (hcs-w3.cmd, Mirror):

- Windows 11 booted in our HCS VM; Device Manager showed the RTX 3080
  working, and d3dspin rendered on it.
- Presenting: flip discard, flip sequential and discard all failed with
  0x80070057, because the window is on the synthetic video. **The GDI
  fallback worked.**
- Headless d3dspin (no window, 800x600): **12,600 fps average in the
  guest, against about 8,000 on the host.** That does not make the guest
  faster at the GPU. A headless frame is a few microseconds of GPU work;
  the rate mostly measures the CPU-side submission and the query round
  trip. On the host, the same GPU also composes the host's desktop, and
  the host CPU runs everything else. The guest's two vCPUs run little
  besides d3dspin.
- **But the guest shows regular stalls of about 100 ms worst case per
  second (host: 3-4 ms).** Step 5b measures whether they are periodic.
- The coordinator's edits are in the branch: hcs-w3.cmd takes disk.vdi and
  boots the converted copy w11-gpup.vhd next to it (HCS refused the .vdi
  as corrupted), and gpup-logon.ps1 runs `d3dspin -headless -seconds 20`
  before the window test.

### 5.10 Step 5b: a live window (built, not yet run on the host)

The owner asked "how do we get live display". The goal: a host window
that shows the VM's screen live and passes keyboard and mouse, with no
guest software, and works on Windows 11 Home guests. So no RDP server in
the guest and no enhanced session.

**How:** 5.3 (b), Hyper-V's basic session.

- `VideoMonitor.ConnectionOptions {NamedPipe, AccessSids}` (schema
  `RdpConnectionOptions`, in the schema since 2.1) makes the VM worker
  serve the synthetic video, keyboard and mouse as RDP on a named pipe.
- That is the same session a Hyper-V console window shows before logon.
  It comes from the worker, not the guest. It needs no guest software and
  works for any guest, Home included.
- The client is Windows' own RDP ActiveX control (mstscax.dll). RdpBase.dll's
  named-pipe connector gives it the stream: create
  `CLSID_RDPRuntimeSTAContext` (IRDPENCPlatformContext) and then
  `CLSID_RDPENCNamedPipeDirectConnector` through `RDPBASE_CreateInstance`,
  then call StartConnect on the pipe.
- On OnConnectionCompleted, the stream goes to
  `IMsRdpClientAdvancedSettings::put_ConnectWithEndpoint`, then
  `Connect()`.
- Client settings: AuthenticationLevel 0, EnableCredSspSupport false,
  NegotiateSecurityLayer true.
- These facts come from NanaBox (MIT): RdpBase.h, MainWindow.cpp,
  ConfigurationManager.cpp. No code was taken; ours is written fresh in C.

**Built:**

- **gpup_hcs_probe windows:**
  - Always adds `ConnectionOptions` with the pipe
    `\\.\pipe\vslop-hcs-<VM id>.BasicSession`. AccessSids holds only the
    running user's SID (from the process token; an elevated prompt has
    the same user SID).
  - If HCS refuses the document, it creates the VM again without the
    pipe.
  - Logs the pipe name.
  - `--view` starts `gpup_hcs_view.exe` from its own folder once the VM
    runs, with `--parent <its pid>` and
    `--measure <out>\view-measure.txt`.
- **gpup_hcs_view.exe** (tools/gpup-hcs/gpup_hcs_view.c, about 700 lines,
  no SDK headers):
  - The window and control:
    - A resizable Win32 window titled "VirtualSlop — <vm> (engine:
      Hyper-V HCS)".
    - It hosts MsRdpClient10NotSafeForScripting in system atl.dll's
      "AtlAxWin" window (AtlAxWinInit and AtlAxAttachControl, loaded at
      run time).
    - SmartSizing scales the picture to the window.
    - KeyboardHookMode 1: Win and Alt+Tab go to the VM.
    - Simple properties are set through IDispatch by name. The pipe
      connector and put_ConnectWithEndpoint are called through their
      vtables.
  - Connection handling:
    - It retries every 2 s until the pipe answers (the VM still starting).
    - After a disconnect, such as the guest restarting, it reconnects
      with a fresh control.
    - It closes when the probe ends. Closing it does not stop the VM.
  - `--measure FILE`:
    - Every 5 ms, a thread copies the window's area from the screen and
      hashes it.
    - Once a second it writes the number of picture changes and the
      longest gap between changes.
    - It logs every gap over 50 ms with a timestamp.
    - So it measures what the host user sees: the guest's rendering, RDP
      and the host's composition together.
- **d3dspin** (tools/d3d-spin, a5330a5):
  - `-heavy N` draws N thousand small instanced cubes per frame, so the
    GPU's time dominates.
  - Every frame over 50 ms is logged with the time of day and the time
    since the previous slow frame.
  - The summary counts the frames over 50 ms.
- **gpup-logon.ps1:** after the plain headless run, `d3dspin -headless
  -heavy 5 -seconds 20` writes reports\headless-heavy.txt.
- **hcs-w4.cmd:** an elevated run like hcs-w3 with `--view`, output in
  hcs-w4-out\. The guest already has the self-updating logon script
  from run 3, so no VHD put is needed.
- The screenshot path (hvshot shots) stays as the fallback and as the
  guest-side record.

**Checked here:**

- Under Wine with the stub computecore:
  - The create document has the ConnectionOptions with the pipe and a
    SID.
  - The retry without the pipe works when the stub refuses it.
  - The probe starts the viewer with the right arguments.
- What Wine cannot check:
  - Wine has neither rdpbase.dll nor mstscax, so the viewer's RDP path is
    untested until the host run. It stops with a message box naming the
    failed step.
  - d3dcompiler under Wine cannot compile d3dspin's shaders, so `-heavy`
    is also untested here.

**What run 4 measures:**

1. Does the live window show the desktop, and do keyboard and mouse work
   in it? (The owner can use the guest.)
2. view-measure.txt:
   - picture changes per second while d3dspin (GDI mode) spins: the fps
     as seen through the viewer;
   - whether gaps over 50 ms show, and how often.
3. headless.txt and headless-heavy.txt: the slow-frame lines with their
   spacing. A steady spacing means a periodic stall, perhaps a host-side
   timer or poll in the GPU-P path. Scattered values mean contention.
   Compare with the host: run `d3dspin -headless -heavy 5 -seconds 20`
   there too.
4. d3dspin.log of the window run: whether the same stalls show while
   presenting through GDI.

Expected limits of the basic session: it is the synthetic video's frame
buffer sent over RDP's basic codecs, so the rate through the viewer will
likely be well under the guest's render rate (tens of fps, not
thousands). A faster path (the vGPU's frames straight to the host) would
need a guest display driver, which the owner's rules forbid (5.3 (d)).

### 5.11 Run 4 (the live window) and the changes for run 5

**Run 4** (hcs-w4.cmd):

- The VM and guest worked, and the shutdown was graceful.
- **The live window showed the guest.** view-measure.txt: pipe connected,
  ConnectWithEndpoint 0, Connect 0. Then 47-51 picture changes per second,
  with the longest gap 31-46 ms. **So the basic session is live at about
  48 fps.**
- But the viewer's status poll of the control's `Connected` property read
  -1 and later 0 while the picture was live.
  - Each time it tore the session down and reconnected: 25 times in 2.5
    minutes, every 4-9 s.
  - Then the window vanished. The log has no exit or error line, so the
    process probably crashed.
- **Guest d3dspin:**
  - The ~103 ms slow frames came exactly 1.000 s apart (sometimes 2 or
    3 s). That is d3dspin's once-a-second pixel read-back (CopySubresource
    plus a staging Map). In the GPU-P guest, that round trip sometimes
    takes ~100 ms.
  - Headless: 3,331 fps with the viewer connected, against 12,600 in
    run 3.
  - `-heavy 5`: 2,230 fps, 19 slow frames.

**Changes for run 5:**

- **gpup_hcs_view:**
  - The session state now comes only from the control's IMsTscAxEvents
    (connection point): connecting, connected, login complete,
    disconnected (reason), fatal error, warning, logon error and remote
    desktop size. The `Connected` property is no longer polled.
  - On OnDisconnected it logs the reason, the ExtendedDisconnectReason and
    GetErrorDescription's text. The same control then reconnects over a
    new pipe connector after 2 s, as NanaBox does; the control is no
    longer re-created. Events are only posted from the sink, so the
    control is never torn down inside its own call.
  - An unhandled exception writes a `CRASH:` line: the code, the address,
    and the module base name plus offset.
  - Every exit writes its reason (closed by the user, the VM's process
    ended).
- **gpup_hcs_probe:** while the VM runs, it logs when the live window's
  process ends, with its exit code, and starts it once more
  (view-measure-2.txt). Checked under Wine with a stand-in that exits
  with 0xC0000005.
- **d3dspin** (tools/d3d-spin, 72a91ca):
  - A slow frame that contained the pixel check says how long the check
    took, and the summary counts those frames.
  - `-nocheck` skips the read-back.
- **gpup-logon.ps1:** adds `d3dspin -headless -nocheck -seconds 20`,
  written to reports\headless-nocheck.txt.
- **hcs-w5.cmd:** the same as hcs-w4 with these files.

### 5.12 Run 5 and the changes for run 6

**Run 5:**

- **The live window stayed white.** Every attempt (27, one every ~2.5 s)
  went the same way:
  - pipe connected, ConnectWithEndpoint 0, Connect 0;
  - "remote desktop 1600x900" (first attempt only), then "connecting";
  - 2-13 ms later: disconnected, reason 4, extended 0, "An internal error
    has occurred."
- Run 4 made a new control for each attempt and got a live picture. Run 5
  added the event sink and reused the control.
- My reading: the first attempt can fail while the VM is still starting
  (run 4 could not have shown that: it had no events). A reused control
  then never connects again. NanaBox does reuse its control, but this
  host did not allow it.
- The event sink's Invoke returns S_OK for every DISPID and does nothing
  but post. Still, it is the other change from run 4, so it is now
  switchable.
- **d3dspin:** the ~100 ms slow frames keep a whole-second spacing also
  with `-nocheck`, and the pixel check itself took 0.3-0.9 ms. **The
  pixel check is not the cause.**

**Changes for run 6:**

- **gpup_hcs_view** has two switches:
  - `--events on|off`: on (default) logs the events; off uses no sink, as
    run 4 did.
  - `--reuse on|off`: off (default) makes a new control for every
    attempt.
  - With either setting, an attempt is dropped and made again when the
    window shows no change in the 10 s after Connect.
- **gpup_hcs_probe** passes the environment variable `VSLOP_VIEW_FLAGS`
  (letters, digits, spaces and dashes only) to the viewer.
  `hcs-w6-noevents.cmd` sets `--events off --reuse off`.
- **d3dspin** (tools/d3d-spin, d18483a):
  - Each slow-frame line says when the frame began relative to the
    per-second line.
  - `-quiet` writes nothing while running (no per-second line, no window
    title) and lists the slow frames after the run.
- **gpup-logon.ps1:** the headless runs are now plain,
  `-quiet -nocheck` (reports\headless-quiet.txt) and `-heavy 5`.
  - If the stalls stay in the quiet run, they are not d3dspin's own
    once-a-second work.
  - What remains is the guest (a timer, hvshot's 3 s shots, the vGPU's
    periodic work) or the GPU scheduling of the GPU-P partition.

### 5.13 Run 6 and the changes for run 7

**Run 6:**

- With the event sink and a new control for each attempt, every attempt
  still ended at once with reason 4. **So reusing the control was not the
  cause; the event sink was.**
- Without the sink (`--events off`): no reconnects, and `Connected` read 1
  from the guest's boot on.
  - The window measured a steady 10-13 changes/s with 94-110 ms gaps.
  - **But the window was all white except its title bar** for the whole
    run, even after Windows had logged on.
  - So the "48 changes/s" in run 4 was most likely flicker too. We have
    not yet seen the VM's screen through the viewer.

**Compared with NanaBox (facts only):**

- **Hosting is the same:** system atl.dll's AtlAxWin with
  AtlAxAttachControl, which handles the in-place activation (site, frame,
  DoVerb). Suspect (A), wrong hosting, is less likely.
- **Settings we did not send:**
  - extended properties (IMsRdpExtendedSettings::put_Property):
    `EnableFrameBufferRedirection`, `EnableHardwareMode`,
    `AllowAxToContainerEvents`, `AllowRelativeMouseMode`;
  - `ContainerHandledFullScreen` and `PerformanceFlags` (enhanced
    graphics, font smoothing, desktop composition).
  - The frame-buffer redirection is the likely reason for the white
    window (suspect B).
- **Settings we sent that NanaBox does not:** `DesktopWidth`/`Height` and
  `ColorDepth`. NanaBox sets them only for enhanced sessions; a basic
  session takes the VM's own mode.
- **The event sink:** NanaBox's is a C++/WinRT object, which is agile
  (IAgileObject and the free-threaded marshaler). It is advised before the
  control is attached to its window. Ours was neither agile nor advised
  first. If the control calls the sink from its own thread, a non-agile
  sink must be marshaled, which would fit a connection that fails at
  once.

**Changes for run 7:**

- **gpup_hcs_view:**
  - Sends the NanaBox settings above, and no longer sends the desktop
    size or colour depth.
  - The event sink is agile and advised before attaching, but is off by
    default.
  - Our frame does not erase its background.
  - `--diag`, once a second:
    - the control's own window (IOleWindow::GetWindow): handle, rect,
      visibility;
    - the white share and checksum of PrintWindow(control), of the screen
      under it, and of the AtlAxWin on screen;
    - every 10 s, our child windows.
    - With `--events on --diag`, the sink also logs every interface the
      control asks it for and does not get.
- **hcs-w7.cmd** runs with `--diag` and no event sink. **hcs-w7-events.cmd**
  runs `--events on --diag`.

### 5.14 Run 7: the session never starts; the VM worker's certificate

**Run 7** (no event sink, `--diag`):

- The control's own window was visible at 1600x900, but PrintWindow of it
  was 99% white with a constant checksum.
- All its children stayed hidden: UIMainClass, UIContainerClass,
  IHWindowClass, OPContainerClass, OPWindowClass.
- So the session never came up. Without events, `Connected`=1 only meant
  "connecting". The runs with events showed the real outcome:
  **disconnect reason 4 ("internal error") within 2-13 ms of
  "connecting", every time**, also long after the guest was up.

**Cause (most likely), from NanaBox (MIT, facts only: MainWindow.cpp
RdpClientOnDisconnected, VmmsCertificate.cpp):**

- NanaBox treats exactly this, reason 4 on a VM that never connected, as
  "the VMMS certificate is missing". It creates the certificate and
  connects again.
- The VM worker serves the basic session as RDP over TLS with a
  certificate that must be:
  - in LocalMachine\My;
  - carrying the extension 1.3.6.1.4.1.311.62.1.1.1 (value INTEGER 4);
  - for server authentication, with key and data encipherment;
  - backed by an RSA key in a machine container of the Schannel provider;
  - with that key readable by "NT VIRTUAL MACHINE\Virtual Machines"
    (S-1-5-83-0).
- Hyper-V's management service (vmms) creates one. A host that runs VMs
  only through HCS may have none, so the worker drops every connection
  at once.

**The pipe:** we never open it. RdpBase.dll's named-pipe connector opens
it and hands the control a stream, as in NanaBox, so the handle's flags
are not ours to choose. A `--pipe-mode` switch would have nothing to
switch. The ConnectionOptions we send match NanaBox's: the pipe name
format `\\.\pipe\<name>.BasicSession` and AccessSids with the user's SID.

**Built (tools/gpup-hcs/vmms_cert.c, written fresh):**

- `gpup_hcs_probe vmms-cert check|create|remove`:
  - `check` is read only: it lists the certificates with that extension,
    their expiry and whether the private key is present. The probe runs it
    at the start of `windows --view`.
  - `create` adds a certificate that meets the list above: subject
    CN=<computer name>, valid 10 years, friendly name "VirtualSlop HCS
    basic session". **This is a persistent change to the host, so it runs
    only on request (hcs-cert.cmd create).**
  - `remove` deletes the certificates with our friendly name and their
    keys.
- Under Wine: create, check and remove work, and openssl shows the
  intended extensions. Wine cannot run the ACL step or open an existing
  system store, so those were bypassed in a scratch build.
- gpup_hcs_view's reason-4 line now points at the check.
- **hcs-w8.cmd** prints the check, then boots with `--events on --diag`.

**Run 8: the live window works.**

- With the certificate in place (`hcs-cert.cmd create`, owner-approved),
  the live window showed the VM from the boot screen on.
- It refreshed 45-48 times a second.
- The owner used mouse and keyboard in it, and both worked.
- d3dspin ran at about 1,000-1,200 fps (GDI mode) next to Device Manager.
- So a Windows 11 guest in our own HCS VM, with GPU-P on the RTX 3080
  and a live, interactive window, works with no guest software. That
  includes Windows 11 Home guests.
- The integration of the HCS engine into vslop itself goes on in another
  branch (feature/hcs-engine).

### 5.15 Step 5c: a fast display path without RDP (run 9: works)

**Goal (owner-approved: "guest program, no driver"):** more than the basic
session's ~48 pictures/s, with no driver in the guest or on the host.

**Design: raw changed rectangles over an HvSocket. No encoder in the
first version.**

- **Guest:** `vslop-screen.exe` (tools/gpup-hcs/win/vslop-screen.c, now tools/guest-agent/win), our
  own C, started by the logon task.
  - It captures with DXGI desktop duplication on the output holding the
    desktop (Hyper-V's synthetic video).
  - It copies the frame to a staging texture and sends only the
    rectangles the duplication reports as dirty or moved. With more than
    64 rectangles, or more than 60% of the screen, it sends the whole
    frame.
  - The pointer shape and position go as their own messages.
  - Without duplication (another desktop, or a Wine test) it falls back
    to GDI: BitBlt, changed 64x64 tiles, the cursor drawn in.
  - Input from the host is replayed with SendInput: absolute mouse,
    buttons, wheel, and scan-code keys.
  - It reconnects every 2 s, logs a line per second (vslop-screen.log)
    and sends that line to the host.
- **Host:** `gpup_hcs_fastview.exe` (tools/gpup-hcs/gpup_hcs_fastview.c).
  - It listens on HvSocket port 50125 for the VM (the probe adds the port
    to the ServiceTable; `--fast-view` starts it with the VM id).
  - It keeps a BGRA frame buffer and draws it scaled (StretchDIBits).
  - The guest's pointer shape becomes the window's own cursor, so the
    pointer has no latency.
  - Mouse and keyboard go back on the socket.
  - The guest is untrusted: every length and rectangle is checked
    against the size it announced, and a bad message drops the
    connection.
- **Measurements:**
  - fastview-measure.txt: frames/s, MB/s, rectangles per frame, paints/s,
    and gaps over 50 ms.
  - Latency from the guest's present (the duplication's LastPresentTime)
    to arrival on the host. The guest's QPC is mapped onto the host's
    with ping/pong every 250 ms, keeping the shortest round trip.
  - The guest's own line: frames/s, MB/s, capture and copy time.
- **The protocol** is in tools/gpup-hcs/fastview_proto.h (now src/core/fastview_proto.h).

**Why no H.264/HEVC yet:**

- Host and guest are the same machine. A 1600x900 full frame is 5.8 MB,
  and the socket carries several hundred MB/s.
- A desktop mostly changes in small rectangles, so raw pixels cost no
  encode or decode time and no extra latency.
- If run 9 shows the socket is the limit (full-screen motion), the next
  step is an encoder:
  - NVENC through nvEncodeAPI64.dll (the driver copy has it). The header
    is believed MIT-licensed, as in FFmpeg's nv-codec-headers; that is to
    be confirmed before any use.
  - Or Media Foundation's H.264 encoder MFT.
  - Each would need a cross-adapter copy to the NVIDIA adapter, and a
    Media Foundation/DXVA decode on the host.

**The RDP window stays:**

- It shows the boot screen, UAC and the logon screen. The guest's
  user-mode capture cannot reach the secure desktop.
- hcs-w9.cmd opens both windows.

**Checked here** (Wine, the TCP stand-in `--tcp` / `VSLOP_FV_TCP`):

- The guest's GDI path to the host's window works end to end.
- Wine has no desktop duplication (0x80004001), so the fallback ran.
  Wine's BitBlt took ~120 ms, which set the latency in that test.
- The clock alignment and per-second lines worked.
- The probe's ServiceTable now has ports 50124 and 50125, and
  `--fast-view` starts the window with the VM id.
- Not checked: desktop duplication itself, and SendInput.

### 5.16 Run 9 results; run 10: input to picture

Run 9 worked first time: the fast view gave 59-64 frames/s, ~150 MB/s raw,
present-to-arrival latency avg ~8 ms (max ~20 ms) and 0 gaps; the guest's
duplication takes ~2 ms capture+copy per frame. Mouse and keyboard work.
The owner: smoothness is hard to tell apart from the RDP window, but the
fast view has a "very slight delay compared to rdp" in input feel. Run 9's
latency only covers guest present -> host arrival, not input -> picture.

Run 10 measures input to picture and removes the delay sources found:

- **Marks** (fastview_proto.h FV_MARK 13 / FV_MARKACK 7, fv_frame.mark): after
  each click or key press the window sends a mark right behind the input
  message. The guest's input thread handles messages in order, so when the
  mark comes in, SendInput has returned; it answers with its QPC time and
  tags the first duplicated frame whose LastPresentTime is after it.
  fastview-measure.txt has per second "input -> picture": replayed in the
  guest (avg), frame arrived and presented (min/avg/max), and how many marks
  led to a change on screen. `--automark MS` also sends a mark every MS ms
  without input (hcs-w10 default 500); with something moving in the guest
  that gives mark -> next frame without anyone at the keyboard.
- **Painting**: run 9 painted with StretchDIBits in WM_PAINT after
  InvalidateRect, which waits for the UI thread and for DWM's composition
  of a GDI window. Run 10 presents on the receiving thread the moment a
  frame is in: a D3D11 flip-discard swap chain of the guest's size (DXGI
  stretches it to the window), 2 buffers, frame latency 1 (waitable),
  `DXGI_PRESENT_ALLOW_TEARING` when the system has it, so DWM can show it
  without a composition step (independent flip). `--present gdi` keeps
  run 9's way; if the swap chain cannot be made it falls back by itself.
- **Already right in run 9**, checked: every WM_MOUSEMOVE/button/key goes out
  at once (no timer, no coalescing besides Windows' own for mouse moves);
  input has its own thread in the guest, not behind AcquireNextFrame;
  messages are small single send() calls (TCP test mode sets TCP_NODELAY;
  HvSocket has no Nagle). The pointer is drawn by the host, so moves show
  no delay; what can lag is clicks, drags and typing - which is what the
  marks measure.
- **RDP comparison**: the RDP control gives no per-input timing, so the
  comparison stays by feel (and the RDP window's own frame timing in
  view-measure.txt). RDP stays the fallback and the only view before logon.

### 5.17 Run 11: a game on the GPU-P adapter needs a display on it

The owner's test game (Fairwind, a Go program) ran slowly in the guest:
DXGI adapter [0] there is Microsoft Basic Render Driver (software), because
the primary display is Hyper-V Video's. Forced to the RTX 3080 with
UserGpuPreferences GpuPreference=2, it fails with 0x80070057 from
CreateSwapChainForHwnd, the same error d3dspin got: a render-only GPU-P
adapter can't present to a window on Hyper-V Video, which is also fixed at
64 Hz. The owner allowed a guest display driver ("anything on guest is
fine"); without our own signing, an existing signed one: option B of the
survey, the Virtual Display Driver.

### 5.18 Run 12: the Virtual Display Driver's monitor on the NVIDIA adapter

**The driver.** VirtualDrivers/Virtual-Display-Driver release 26.12.3
("IddCx 1.11 Update", 2026-12-03), VirtualDisplayDriver-x64.Driver.Only.zip,
SHA-256 9238068c6288e05445381e7bfb111d71e1a554d44f5f9293d5156d181c83c066
(MttVDD.cat ee3501e3..., MttVDD.dll b0e39e6e..., MttVDD.inf 2cb2bbf7...,
vdd_settings.xml f2d9d56c...). tools/gpup-hcs/fetch-vdd.sh fetches and
checks it; the binaries are not committed.

- Licence: MIT ("Copyright (c) 2024 Virtual Display"), shipped as
  LICENSE-VirtualDisplayDriver.txt next to the files. Driver.cpp keeps
  "Copyright (c) Microsoft Corporation" from Microsoft's IddSampleDriver
  (MS-PL); we ship only their binary, which MS-PL allows under a licence
  that complies with it (MIT does). Our code takes nothing from it.
- Signature: the .cat and the .dll are Authenticode-signed by **SignPath
  Foundation** (GlobalSign GCC R45 CodeSigning CA 2020, root GlobalSign
  Code Signing Root R45), with a timestamp; **no Microsoft (Windows
  Hardware Compatibility Publisher) attestation**. It is a UMDF 2.25 driver
  (IddCx extension; kernel parts are Microsoft's WUDFRd/IndirectKmd), so no
  kernel signature is needed; the project's own silent-install.ps1 puts the
  catalog's publisher certificate into LocalMachine\TrustedPublisher and
  installs with nefcon. Whether Windows takes it without test signing is
  what run 12 shows (vdd.txt); the script never turns test signing on.
- Runtime: imports only Windows DLLs and the Universal CRT
  (api-ms-win-crt-*), no vcruntime140: **no VC++ redistributable needed**
  on Windows 10/11.
- Settings: C:\VirtualDisplayDriver\vdd_settings.xml (or the VDDPATH value
  of HKLM\SOFTWARE\MikeTheTech\VirtualDisplayDriver); `<gpu><friendlyname>`
  is matched against DXGI adapter descriptions (case-insensitive) and given
  to IddCxAdapterSetRenderAdapter; "default" picks the "best" GPU.

**Guest side** (gpup-logon.ps1, run 11's version plus):
1. Writes vdd_settings.xml from the release's template: 1 monitor, the
   NVIDIA adapter's name read at runtime (Win32_VideoController), 1920x1080
   and 1600x900, 60/120/144/160/165 Hz.
2. Imports the catalog's non-CA certificate (SignPath Foundation) into
   LocalMachine\TrustedPublisher.
3. `vslop-vdd install vdd\MttVDD.inf`: our helper program (not a driver)
   creates the root device Root\MttVDD (SetupDiCreateDeviceInfo +
   DIF_REGISTERDEVICE, what devcon/nefcon do) and installs the INF on it
   (UpdateDriverForPlugAndPlayDevices); errors are explained (untrusted
   publisher, no signature, code 52). On later boots it only checks.
4. `vslop-vdd primary 1920 1080`: extends the desktop (SetDisplayConfig),
   makes the virtual monitor primary at (0,0) in its highest 1920x1080 rate
   and moves Hyper-V Video to its right (ChangeDisplaySettingsEx with
   CDS_SET_PRIMARY); logs the displays before and after.
5. Starts vslop-screen, which captures the output at (0,0) on whichever
   adapter has it; it now follows a change of the primary display (checked
   every second) and puts the output's refresh rate into the HELLO (the
   former reserved field), so fastview-measure.txt says "guest: WxH at N Hz".
6. d3dspin in a window for 20 s (default adapter, flip model first), then
   gpu-watch.ps1 (the coordinator's run 11 script) reports per process and
   adapter LUID; Fairwind is started by hand without a GPU preference.

Expected: with the virtual monitor primary, DXGI enumerates the NVIDIA
adapter first, so games choose it without a preference, present with flip
model, and the fast view runs at the monitor's rate (above 64 frames/s).

### 5.19 Run 12 results; run 13: one window, the capture service

**Run 12 worked.** The Virtual Display Driver installed silently with the
SignPath Foundation certificate in TrustedPublisher (no test mode);
DISPLAY2 (the virtual monitor) ran 1920x1080 at 165 Hz as the primary on
the RTX 3080, Hyper-V Video at (1920,0); the RTX 3080 became DXGI adapter
[0]; d3dspin presented with flip discard at 165 fps (vsync), tearing
supported. The owner: Fairwind is faster, "some problems with mouse
input". The fast view peaked at 92 frames/s (raw 1080p). d3dspin's pixel
check failed on the flip path: a flip-model Present unbinds the back
buffer and d3dspin bound it once, so after the first frame only the clear
reached the screen; fixed on tools/d3d-spin (84aaf7c: target and viewport
set every frame).

**One window.** gpup_hcs_fastview with `--rdp-pipe` starts the RDP viewer
as a child (`gpup_hcs_view --embed HWND`, a WS_CHILD of the fast view's
window, closing with it, restarted if it ends) and shows it until the fast
stream is up: connected, a frame seen, and a message (frames or the guest's
once-a-second line) within 3 s; then it hides the child and presents the
fast view; when the stream stops it shows RDP again. The RDP session stays
connected all the time, so the switch is instant both ways. Ctrl+Alt+F (a
low-level keyboard hook, only while the window is in front, so it works
while the RDP child has the keyboard) and the window menu switch by hand
("Automatic" returns to switching by itself). The probe's `--one-window`
starts only this window. Switches go into fastview-measure.txt.

**The capture service.** vslop-screen.exe `-install` registers the service
VSlopScreen (LocalSystem, auto start, recovery: restart, restart, then run
`vslop-vdd disable`; pre-shutdown 15 s). The service:
- owns the virtual monitor: `vslop-vdd enable` when it starts, `disable`
  when it stops or the machine shuts down, so without the service the guest
  has Hyper-V Video only and RDP shows everything (also the third crash);
- every second: starts the capture process (`-agent`) in the active console
  session with its own SYSTEM token moved to that session
  (DuplicateTokenEx + SetTokenInformation(TokenSessionId) +
  CreateProcessAsUser on winsta0\default), restarts it if it ends or the
  console session changes; makes the virtual monitor primary in a session
  once (`vslop-vdd primary`, SYSTEM token) and again with the user's token
  at each logon (WTS_SESSION_LOGON), whose display settings may differ;
- the agent follows the input desktop: every 250 ms and on a lost
  duplication it compares OpenInputDesktop with its thread's desktop and
  moves the capture thread (SetThreadDesktop) after closing the
  duplication; the input thread moves before replaying input. So the logon
  screen, lock screen and UAC prompts (Winlogon desktop) are captured and
  take input. A user-started vslop-screen cannot open Winlogon and stays as
  before.
The logon script installs or updates the service (stopping it before
replacing its files) instead of starting vslop-screen itself.

**Relative mouse.** The agent checks every 100 ms whether the foreground
program clipped the pointer (GetClipCursor smaller than the desktop) or hid
it (GetCursorInfo without CURSOR_SHOWING) while its window covers the whole
output; stable for 300 ms, it sends FV_PTRMODE. The window then captures
the mouse (ClipCursor to the client area, no cursor, raw input) and sends
FV_MOUSEREL with the raw deltas, buttons and wheel; it lets go when the
guest shows the pointer, when the window loses the front, when RDP is shown
or on Ctrl+Alt; a click takes it again. "Hidden" alone does not count for
ordinary windows (Windows hides the pointer while typing). Order: the host
sends all input from its UI thread (each message whole under the send
lock) and the guest replays it on one thread, so moves, buttons and wheel
cannot be reordered.

**Faster frames.** Pixels go as 24-bit BGR (FV_FRAME24, a quarter less;
`-bgra` keeps 32-bit), and a sender thread sends one frame while the next
is packed. Both sides log per-frame time: guest capture+copy, packing,
waiting for the socket, sending; host receiving, into the buffer,
presenting. Run 13's numbers say whether the socket (sending/receiving
dominate) or the copies limit the rate; if it is the socket, the next step
is compression.

### 5.20 Run 13 results; run 14: RDP always live, the capture per desktop

**Run 13.** The service started at boot, enabled the virtual monitor, made
it primary in session 1 with its SYSTEM token and started the capture; the
one window and Ctrl+Alt+F work. The fast view reached 66 frames/s on the
host while the guest's duplication did up to 125 frames/s at 1.1 ms
capture+copy, 0.24 ms packing and almost no wait for the socket: the guest
is no longer the limit. Two problems: (1) the RDP view was "frozen": it
shows Hyper-V Video, which was the secondary display with nothing on it;
(2) after a logoff both views stayed black: the service followed (session
2, virtual monitor primary, capture process started) but the capture
produced nothing, so the logon screen sat on the virtual monitor, which
RDP does not show.

**Run 14.**
- The virtual monitor is on only while a capture stream runs and the host
  has not chosen RDP by hand. The capture process writes a heartbeat (each
  second with the host) and the host's choice (FV_VIEW, sent on each hand
  switch and at connect) into a shared block (Global\VSlopScreenState,
  SYSTEM only); the service checks it twice a second: stream up and no RDP
  wish -> enable and make primary; RDP chosen -> off at once; no stream for
  10 s -> off (the safety net). The service starts with it off, so boot and
  the logon screen are on Hyper-V Video, which RDP shows, until the stream
  is up. Only hand choices go to the guest, so the window's automatic
  fallback cannot start a back-and-forth.
- The capture process moves to the input desktop as its very first step
  (a fresh thread), and when the input desktop changes it exits (code 3)
  and the service starts a new one at once (0.3 s), instead of calling
  SetThreadDesktop on a thread that already used user32 and DXGI, which
  likely failed in run 13 on the Winlogon desktop. Its log is appended,
  one header line per process (session, desktop).
- The service logs every session event (logon, logoff, lock, unlock,
  console connect/disconnect), each capture start and end and each
  virtual monitor change, and sends vslop-service.log and vslop-screen.log
  to the host (hvshot text) on every change; a crash filter logs crashes
  (run 13's second "enable" at 20:59:12 may have been a restart after one).
- hcs-w14.cmd takes the converted disk.vhd directly (the owner renamed
  w11-gpup.vhd), or disk.vdi with disk.vhd / w11-gpup.vhd next to it.

### 5.21 Run 14 results; run 15: "up" means a working capture

**Run 14.** The owner: switching is slow and not automatic; after a logoff
the window stayed on the fast view (the old picture). The window switched
to the fast view by itself at first, later only by hand. Service log: the
user-token "primary" at logon failed (exit code 1); the monitor came on
about 2 s after the stream; after the logoff the capture started in
session 3 ended with 0xC0000142 (DLL init failed: started on a desktop it
could not initialise on, in a session just made) and was restarted; the
window never fell back to RDP and the safety net never fired, because the
connection and its pings counted as "stream up".

**Run 15.**
- The guest sends FV_CAPTURE (up/down, session, desktop name) on every
  change: up = desktop duplication or GDI works and the thread is on the
  input desktop; down at connect, when the input desktop changes (before
  the capture process exits for a fresh one) and when capturing fails. The
  window shows the fast view only while the capture is up and a frame came
  after the last "down"; on a gap it keeps the last picture up to 1.5 s,
  then shows RDP; the first frame of the new capture brings the fast view
  back.
- The service uses the same state: the capture process stamps a shared
  time while it captures the input desktop; the monitor goes on when that
  is fresh (under 1 s) and RDP is not chosen, off after 3 s without it (at
  once for a hand-chosen RDP). Lock, unlock and UAC gaps are shorter than
  3 s and no longer flip the monitor.
- A capture process that ends with 0xC0000142 is restarted 0.7 s later on
  the other desktop (winsta0\winlogon instead of winsta0\default, and
  back); exit codes and lifetimes are logged.
- The user-token "primary" at logon is dropped (the SYSTEM-token one works).
- Speed: `vslop-vdd on` does enable + wait for the monitor (polled every
  100 ms, up to 5 s) + primary in one process in the console session, its
  output and per-step times in vslop-service.log; it extends the desktop
  only when the monitor is not attached yet (that is a mode set), and the
  1.5 s sleep after applying is gone. The capture checks for a new primary
  display every 250 ms (was 1 s).

### 5.22 Run 15 results; run 16: one way, like appsandbox

Run 15 (owner): d3dspin flip-discard with vsync ran 159.8 fps on the 165 Hz
virtual monitor (so the cube now follows the refresh rate; 1000+ fps
earlier was without vsync limits on Hyper-V Video); `vslop-vdd on` took
219 ms. Fault: after a logoff the service started the capture on
winsta0\Default while Winlogon had the input; the capture moved its thread
to Winlogon, reported "capture up", and then lost duplication access every
0.45 s (0x887A0026) without one frame, so the 3 s safety net never fired
and RDP showed only the black, secondary Hyper-V Video ("black screen in
the login screen"). Switching also showed a black picture for seconds.

Owner decision: one way, as appsandbox does (facts from its ui.c and
agent, MIT): RDP from boot until the fast view has a picture, then the fast
view for good.

Run 16:
- Service: the virtual monitor goes on at service start, as the only
  display (`vslop-vdd on` now also detaches the other displays: Hyper-V
  Video's output gets width/height 0, the adapter device stays enabled), and
  stays on through lock, UAC, logoff and logon. Fallback only when needed:
  capture down for 5 s (10 s just after turning on), the host choosing RDP
  by hand, service stop and shutdown: `vslop-vdd off` (new: disable the
  device, attach the Hyper-V Video display again as primary, extend
  topology if nothing is attached), run in the console session; the third
  failure's recovery command is `vslop-vdd off` too. After a fallback it
  turns on again once a capture works for 2 s.
- Capture: "up" only after a frame came from the duplication since it was
  opened; 8 losses in a row without a frame end the process (exit 5). A
  process started on another desktop than the input one exits at once
  (exit 4); on exits 3/4/5 it writes the input desktop into the shared
  state and the service starts the next one there (winsta0\Winlogon or
  winsta0\Default). The output is found by being primary, the monitor by
  its adapter name, never by the DISPLAYn number.
- Host window: one way; a gap stays in the fast view; only a capture or
  stream down for 6 s goes back to RDP. The first fast frame counts only
  when not all black (or after 3 s). A switch keeps the side it leaves,
  dimmed, under a centred band in the system message font ("Switching to
  the fast view...", "Switching to the boot view (RDP)...", "The fast view
  stopped: showing the boot view (RDP)"; "Starting the fast view..." at the
  bottom while booting), until the other side has a picture: the fast view
  with its first non-black frame (10 s at most, then "The fast view has no
  picture yet"), RDP after 2.5 s (by hand) or 1 s (fallback). The title
  says "boot view (RDP)" or "fast view 165 Hz". Ctrl+Alt+F stays as a
  debugging aid.
- Deliverable: hcs-w16.cmd (as run 15), hcs-w16-in.

### 5.23 Run 16 results; run 17: one capture process per session

Run 16 (owner: "works better, but the display freezes after login"). Logs:
- The logon script restarted the service at logon (it stopped it to
  replace vslop-screen.exe, and `-install` stopped and started it at
  every logon); the restarted capture flapped for 3 s, then ran 80-160
  fps (d3dspin), static desktop 0 fps.
- On the Winlogon desktop the virtual monitor's duplication never gave a
  frame (0x887A0026 right after every open, also in a process started on
  winsta0\Winlogon); it worked there only after the 5 s fallback to
  Hyper-V Video, and then the service turned the monitor on again: an
  on/off loop every 10 s (logoff to the logon screen).
- `vslop-vdd on` from winsta0\Default while Winlogon had the input:
  SetDisplayConfig error 5, apply -1, but the monitor was primary anyway;
  the exit code said failure.
- The process that had moved its thread in-process from Winlogon to
  Default never got a frame on the virtual monitor; a fresh one did.

Run 17:
- One capture process per session, a capture thread per input desktop:
  on a desktop change or a lost duplication without frames the thread
  ends, a fresh thread calls SetThreadDesktop(OpenInputDesktop()) as its
  first action and opens D3D and the duplication again on the attached
  primary output (a new DXGI factory each time, never a DISPLAYn number).
  The socket and the input thread stay up. Logged: "desktop change: first
  duplication frame N ms after it" (target under 300 ms). Only a session
  change, or no frame even in a fresh thread, starts a new process.
- Winlogon: after 3 losses without a frame the thread captures with GDI
  ("up" only once a picture is not all black; 3 s of black: down). If the
  capture still fails there, the service notes it and from then on uses
  Hyper-V Video while Winlogon has the input (lock, logon screen, UAC)
  and the virtual monitor on the user's desktop.
- vslop-vdd runs on the desktop that has the input; `on` succeeds when
  the monitor ends up attached and primary.
- Updates: the logon script never stops the service; new service files go
  to staged\, and the service takes them at its start (it also fetches the
  host's files itself then, before the monitor goes on), renaming its
  running exe and starting again through `-restart-service`. `-install`
  leaves a running service with the same exe alone. hcs-w17.cmd puts the
  new service files into the disk before the boot (hcs-vhd-put.ps1).
- Host window: a HELLO of the same size keeps the last picture; gaps keep
  it without a band (the band is only for switches between the views).

### 5.24 Run 17 results; run 18: vslop's menus, keys and a seamless pointer

Run 17 (owner: "some freezes, gone after a few seconds"; "Win+L goes to
the host"; "the mouse shows only after a click"). Logs:
- Turning the virtual monitor on gave seconds of 0x887A0026: each fresh
  duplication got one frame and was lost again (every 0.4 s): reopened
  into a desktop that was still changing.
- At boot `vslop-vdd on` ran on Default while Winlogon had the input:
  refused, the monitor came on only after logon (a mode change then).
- 0x40010004 exits: the system ending the session's processes at logoff;
  the service started the capture again into the dying session.
- "pointer mode: relative (hidden, full screen)" at logon: Windows'
  cursor suppression (no real mouse; injected moves do not lift it).

Run 18:
- Capture: after a loss it waits until the attached displays, their modes
  and the input desktop are the same for 300 ms (3 s at most), logging the
  displays when it is lost again.
- Service: the monitor goes on at service start on the desktop that has
  the input (Winlogon at boot), so logon is no mode change; a capture
  ended with 0x40010004 is started again only after 1.5 s; cursor
  suppression off (EnableCursorSuppression 0); Ctrl+Alt+Del by SendSAS
  (SoftwareSASGeneration allows services); lock by LockWorkStation in the
  capture process, else the console session disconnected.
- Pointer: a suppressed pointer or the Winlogon desktop never means
  relative mode; GDI capture sends the cursor as a shape (drawn on black
  and on white: alpha) instead of drawing it into the picture; the RDP
  view gives its control the focus while the pointer is over it.
- Window (tools/gpup-hcs/hcs_vmwin.h): vslop's menus with its labels and
  order and its host key from src/ui_vmwin.h; the Machine commands go to
  the probe over \\.\pipe\vslop-hcs-<id>.machine (pause, resume,
  shutdown, poweroff); greyed with the reason in the title: Reset (no HCS
  call), save state and snapshots (GPU partition), Devices, recording,
  typing layouts. Screenshots as PNG in the disk's folder\screenshots. In
  the fast view the Windows key, its combinations, Alt+Tab, Alt+Esc and
  Ctrl+Esc go to the guest; Win+L cannot be stopped on the host (host
  key+L locks the guest).

### 5.25 Run 19: Secure Boot for Windows, one probe for both guests

- research/gpup-hcs-linux merged (merge commit): linux-vhd mode,
  --guest-state, --uefi-console, --auto-mok stay as the Linux work made
  them; windows mode uses the same --secure-boot (template "Microsoft
  Windows" 1734c6e8-3154-4dda-ba5f-a874cc483422; linux-vhd: "Microsoft
  UEFI CA" 272e7447-90a4-4563-a4b9-8e4ab00526ce) and --guest-state.
- hcs-w19.cmd: Secure Boot on, guest state kept as disk.vmgs next to the
  disk (made empty on the first run, HcsGrantVmAccess for the VM).
  bootmgfw is Microsoft-signed; the Virtual Display Driver is signed by
  SignPath (a production signature, accepted with Secure Boot); the NVIDIA
  driver comes from the host's driver store. The guest reports
  Confirm-SecureBootUEFI, BitLocker, the TPM and the display devices
  (secureboot.txt).
- No vTPM yet (a later step: HCS "SecuritySettings"/"Tpm" with the guest
  state file; the vTPM's keys live in the .vmgs). A BitLocker volume, a
  Windows Hello PIN or keys protected by the TPM the vslop engine gave this
  guest do not open here (BitLocker asks for its recovery key; Hello falls
  back to the password).
- The machine pipe (\\.\pipe\vslop-hcs-<id>.machine) runs in every UEFI
  mode and also takes, forwarded to the live window
  (\\.\pipe\vslop-hcs-<id>.view in gpup_hcs_view):
  `keys TOKEN...` scan codes through the RDP control's SendKeys ("1c"
  press, "+1c" down, "-1c" up, "e050" an E0 key, unverified), `type TEXT`
  (US layout, \n Enter), `shot PATH` (the view's picture as a BMP).
  Answers "ok ..." or "error ...". For answering shim's MokManager when
  COM1 input does not reach it, and for screen checks.
- Run 18's RDP -> fast view took up to 30 s. Logs: after the virtual
  monitor came on, every duplication was lost (0x887A0026) 0.1-0.5 s after
  it was made, with the display layout unchanged, for 11-12 s (also at
  boot, 22:54:21-22:54:33); the first AcquireNextFrame of each copy counted
  as "capture up", and the service's 10 s fallback (no working capture)
  turned the monitor off just before it would have settled, then on again:
  a loop. Run 19:
  - RDP by hand: `vslop-vdd rdp` (Hyper-V Video primary, the monitor
    detached, its device kept running); back to the fast view, `on` is a
    mode set only (no device start). The fallback still disables it.
  - No fallback after the host chose the fast view by hand (logged once);
    otherwise 20 s after turning on, 8 s later (run 18: 10 s and 5 s).
  - "Capture up" only after a duplication has lasted 0.7 s; quick losses
    are logged with their age and wait longer before the next copy (0.6 s
    after 3, 1 s after 6); the capture process gives up after about 20 s.
  - Every layout call by vslop-vdd (device enable/disable,
    ChangeDisplaySettingsEx, SetDisplayConfig) goes with time and process
    id into vslop-display-calls.log (sent with the other logs); the capture
    process logs WM_DISPLAYCHANGE, device changes, WM_SETTINGCHANGE and DWM
    composition changes. If the losses go on without a logged change, the
    next suspect is the driver itself (its hardware cursor, the swap chain
    on the GPU-P adapter).
- Run 18's other items, by the logs: Lock by the host key worked
  (LockWorkStation ok, session lock/unlock); the pointer stayed absolute
  (no grab) on the desktop; Ctrl+Alt+Del and the menus left no trace in
  the logs (to be confirmed by the owner).

### 5.26 Run 19 results; run 20: GDI through the duplication-loss storms

- Run 19: Confirm-SecureBootUEFI True, C: not encrypted, no TPM; the
  fast view "is fast". But every change of the virtual monitor (turned on,
  made primary again after RDP: a mode set of 141 ms) and the logon and
  lock screens were followed by a storm: each duplication lost ~140 ms
  after it was made, with no layout call (vslop-display-calls.log) and no
  WM_DISPLAYCHANGE or device event, for 10 s (logon, lock: then the
  fallback) or 45 s (after RDP -> fast view by hand, where there is no
  fallback: the owner's "30 s"). The Windows 11 lock screen runs on the
  Default desktop, not on Winlogon.
- Run 20:
  - After 3 quick losses in a row, on any desktop, GDI capture keeps the
    picture (about 20 frames/s); a duplication is tried every 1.5 s (5 s on
    Winlogon) and kept once it lasts 1 s.
  - The fallback uses `vslop-vdd rdp` (device kept running) too.
  - A/B for the cause: the virtual monitor's hardware cursor off
    (HardwareCursor=false, set in the disk by hcs-vhd-put.ps1 -VddSet before
    boot and in the template; vdd.txt shows the value). Next candidates if
    the storms stay: multiplane overlays off for DWM
    (HKLM\SOFTWARE\Microsoft\Windows\Dwm OverlayTestMode=5, needs a
    restart), then the VDD's swap-chain handling on the GPU-P adapter. The
    capture's own path was checked: every acquired frame is released, the
    loss comes on the next AcquireNextFrame.

### 5.27 Run 20 results; run 21: switch polish, input and overlay tests

- Run 20: switching "is fast" (GDI covered the storms); back to the fast
  view a 1 s freeze. HardwareCursor=false did not stop the storms (111
  losses, 125-190 ms after each duplication was made; on Hyper-V Video
  the duplication held at once). The storm after the 23:15:09 switch
  lasted 37 s and ended as the screen went idle: is it the pointer moving
  over the virtual monitor?
- Run 21:
  - Each loss is logged with the host's mouse and key events since the
    duplication was made.
  - Tests: VSLOP_FAST_FLAGS=--mouse-focus (pointer moves only while the
    window is in front), VSLOP_MPO=off (DWM OverlayTestMode=5 from the next
    boot; without it the value is removed again).
  - The hardware cursor back on (the driver's default).
  - Back to the fast view the band (dimmed RDP picture) stays until the
    guest's new capture gives frames (2 frames 0.3 s after its HELLO, or one
    HELLO that lasted 1.2 s), 3 s at most. To RDP the band ends when the
    view reports a new picture (OnRemoteDesktopSizeChange, or its
    PrintWindow picture changed, not near black, steady 150 ms), 2.5 s at
    most.
- Owner on run 20: "mouse is hidden under host mouse" (two pointers): the
  run-20 test HardwareCursor=false made Windows draw the pointer into the
  virtual monitor's picture (duplication and GDI), under the host cursor
  that already takes the guest's shape (FV_SHAPE since run 15). Run 21 has
  the hardware cursor on again, so the picture has no pointer. Run 22
  (prepared): when the guest hides its pointer (typing, games) the fast
  view hides the host cursor too. Ctrl+Alt+Del from the host menu works
  (the host keeps Ctrl+Alt+Del itself); the host key and menus work.

## Option C, step 6: an Ubuntu guest in an HCS VM (plan)
Goal: a full Ubuntu desktop (the owner's vslop VM "ubuntutest", installed
under vslop's OVMF, so its disk has an ESP with shim at
\EFI\BOOT\BOOTX64.EFI) in an HCS VM with GPU-P, then CUDA, then OpenGL
(Mesa d3d12) and Vulkan (dzn) on /dev/dxg. Steps, smallest first:
1. Boot it (`linux-vhd` mode, `hcs-u1.cmd`).
2. dxgkrnl as an out-of-tree module for the guest's installed kernel
   (WSL2-Linux-Kernel drivers/hv/dxgkrnl, GPL-2.0), the WSL/NVIDIA
   libraries in /usr/lib/wsl, nvidia-smi and cudaprobe at boot, logged to
   the host over AF_VSOCK (hv_sock) port 50123.
3. Mesa d3d12 / dzn: glxinfo, glxgears, vkcube on the RDP desktop.
4. Later: a Linux fast view (capture + hvsock), relative mouse.

### 6.1 Step 1: `linux-vhd` mode, hcs-u1.cmd
`gpup_hcs_probe linux-vhd VHD` is windows mode's machine for a Linux disk:
Hyper-V UEFI with Secure Boot off (ApplySecureBootTemplate "Skip"; no
BootThis, so the firmware takes \EFI\BOOT\BOOTX64.EFI: Ubuntu's shim,
whose fbx64.efi adds a boot entry from \EFI\ubuntu\BOOTX64.CSV and resets
once; StopOnReset is false), the VHD on synthetic SCSI (Ubuntu's initramfs
with MODULES=most carries hv_storvsc; fstab names UUIDs, so the move from
vslop's virtio disk changes nothing), synthetic video (hyperv_drm, or
simpledrm on the UEFI framebuffer), synthetic keyboard and mouse, the
Shutdown and Heartbeat services (hv_utils), COM1, HvSocket with hvshot's
port and linux mode's log listener (50123, "hv|" lines), the GPU added
after start with Mirror. `--secure-boot` and the fast view are refused
there. No network (an HCS NIC needs an HCN network).

`hcs-u1.cmd PATH\disk.vdi [FOLDER]` converts the VDI once to
FOLDER\ubuntu-gpup.vhd (default the VDI's folder; refused while
snapshots.cfg or a Snapshots folder is next to the VDI, so a half-merged
state is never converted; the VDI is only read), then boots the copy for
up to 30 minutes with 8 CPUs, 8 GB and the live window. Expected: the
UEFI logo, maybe one reset (fbx64), GRUB, Ubuntu's boot splash and the
GDM login in the window; log in with the keyboard and mouse there.
Ubuntu prints nothing to COM1 without console=ttyS0, so com1| stays
quiet; the run log shows the GPU Modify's answer.

### 6.2 Step 2: dxgkrnl, the libraries, nvidia-smi and CUDA
Run 1 of step 1 worked: Ubuntu reached its desktop in the live window,
HcsModify(Gpu) answered 0 with Mirror (adapters: RTX 3080, AMD Radeon).

Ubuntu's kernel has no dxgkrnl. `tools/guest-tools/linux/gpup/fetch-dxgkrnl.sh OUT`
fetches Microsoft's driver (WSL2-Linux-Kernel linux-msft-wsl-6.6.y,
commit a07f9ea8, each file's SHA-256 pinned; GPL-2.0-only, so it stays out
of git) and makes a DKMS source folder `dxgkrnl-6.6.123.2` from it with
our `linux/dxgkrnl/` Makefile, dxg_compat.h and dkms.conf (GPL-2.0-or-later,
as they are compiled into that module). What a distribution kernel needs:
- the two VMBus channel GUIDs (WSL's hyperv.h only);
- `eventfd_signal()` without its count (6.8);
- `__get_task_comm()` gone (6.14): `strscpy_pad()` of `tsk->comm`;
- `dma_fence_ops` without `fence_value_str`/`timeline_value_str` and
  `__dma_fence_is_later(fence, f1, f2)` (7.0): #ifdefs in dxgsyncfile.c,
  chosen by grepping the kernel's dma-fence.h in the Makefile.
Compiled here without errors against Ubuntu's 6.8.0-163, 6.14.0-37 and
7.0.0-56 headers (the last two only up to objtool, whose binary needs a
newer glibc than this machine has). The module carries the VMBus and PCI
aliases, so udev loads it when the vGPU appears; /dev/dxg is 0666.

Getting it in: the HCS VM has no network, Ubuntu desktop has no compiler,
so the prep runs once in vslop's own engine (network for apt, the shared
folder for the files):
1. host: `hcs-u2-stage.ps1 guest` copies the WSL and NVIDIA libraries
   (hcs-find.ps1's folders, the --nv-store selection) to guest\wsl;
2. Ubuntu under vslop: `sudo sh .../guest/vslop-gpup-prep.sh` installs
   dkms, build-essential, the running kernel's headers, mesa-utils and
   vulkan-tools, builds and installs dxgkrnl through DKMS (rebuilt for
   later kernels), copies the libraries to /usr/lib/wsl/{lib,drivers}
   with ld.wsl.conf, builds cudaprobe, installs vslop-gpup.service;
3. host: `hcs-u2.cmd PATH\disk.vdi` converts again (the VDI is newer than
   the VHD) and boots it. vslop-gpup.service (only with VMBus, so it does
   nothing under vslop) fetches the probe's --in folder (a newer
   vslop-gpup-test.sh there runs instead, so the tests change without a
   new prep), runs the tests (dxgkrnl and /dev/dxg, dmesg, the libraries,
   nvidia-smi, cudaprobe, eglinfo with GALLIUM_DRIVER=d3d12 surfaceless,
   vulkaninfo) with the output as "hv|" lines in the run log (AF_VSOCK
   port 50123, `linux/vslop-hv.py log`) and sends the whole log as a text
   item (port 50124, hvshot's VSH1 protocol) to --out.

### 6.3 Step 2 results; step 3: OpenGL in the desktop session
Run hcs-u2 (Ubuntu 24.04.4, kernel 7.0.0-56-generic, dxgkrnl built by DKMS
in the vslop run): /dev/dxg there, nvidia-smi shows the RTX 3080 (driver
610.88, CUDA 13.3), cudaprobe's memset and read-back right. Mesa
25.2.8: d3d12_dri.so is there (Ubuntu builds the d3d12 gallium driver),
but eglinfo surfaceless failed ("failed to create dri2 screen": no render
node, and surfaceless only takes the software path when forced). Vulkan:
Ubuntu builds no dzn (microsoft-experimental), so only llvmpipe; dzn would
need our own Mesa build (-Dvulkan-drivers=microsoft-experimental).

Step 3 needs no new prep: a new vslop-gpup-test.sh in hcs-u2-in tries
surfaceless EGL forced to the software path with GALLIUM_DRIVER=d3d12,
then waits up to 10 minutes for a login on the live window and runs, as
that user in the session, glxinfo -B (Mesa's own choice, then d3d12 with
LIBGL_DEBUG=verbose), eglinfo -B on Wayland, and glxgears for 20 s each
with Mesa's choice, d3d12 and llvmpipe (vsync off, the FPS compared).
Expected: with no /dev/dri render node, X clients take Mesa's software
DRI path, whose screen tries d3d12 first when libd3d12.so loads (it is in
/usr/lib/wsl/lib through ld.wsl.conf), so GL_RENDERER "D3D12 (NVIDIA
GeForce RTX 3080)", frames copied to the window by the CPU.

### 6.4 Step 3 results; why Mesa's d3d12 does not start
Run 2 of hcs-u2: glxgears showed on the desktop, but on llvmpipe (about
1700 fps). With GALLIUM_DRIVER=d3d12: "screen 0 does not appear to be
DRI3 capable", "glx: failed to create drisw screen", then BadValue on
X_GLXCreateNewContext; Wayland EGL: no driver for fd -1, zink found no
device; surfaceless with d3d12 still failed. No reason logged.

The next test (hcs-u2-in: vslop-gpup-test.sh and linux/d3d12probe.c,
compiled in the guest) separates the D3D12 runtime from Mesa:
- d3d12probe: DXCoreCreateAdapterFactory, the adapters for D3D12 graphics
  and core compute (name, hardware, memory, driver version), and
  D3D12CreateDevice at 11_0 on each and on the default adapter; again
  with LD_DEBUG=libs;
- what Ubuntu's libgallium has (strings: dxcore, libd3d12, DXIL);
- surfaceless EGL and, in the session, glxinfo with the software DRI
  path forced to d3d12 and every Mesa debug switch (D3D12_DEBUG=verbose,
  MESA_DEBUG, MESA_LOG_LEVEL=debug, EGL_LOG_LEVEL, LIBGL_DEBUG), the
  libraries they load (LD_DEBUG=libs) and, with strace, their opens and
  ioctls on /dev/dxg.

Result: d3d12probe did not run (/run is noexec). Ubuntu's libgallium has
DXCoreCreateAdapterFactory, D3D12CreateDevice and libdxcore.so: Mesa's
d3d12 is built with DXCore. Mesa loads libd3d12.so, libdxcore.so and
libd3d12core.so and calls /dev/dxg (44 ioctls), but opens nothing under
/usr/lib/wsl/drivers: the NVIDIA D3D12 user-mode driver (libnvwgf2umx.so)
is never loaded. Next: d3d12probe built in /var/lib/vslop-gpup, every
adapter's attributes and a device per adapter, and strace %file of it and
of eglinfo, showing the failed file calls and every wsl/drivers/
DriverStore path tried (WSL maps the host's FileRepository\<folder> to
/usr/lib/wsl/drivers/<folder>; ours is the folder hcs-find.ps1 picked).
Desktop tests only when d3d12probe makes a device.

Result: the D3D12 runtime works. DXCore lists both partitions Mirror
assigns, "AMD Radeon(TM) Graphics" and "NVIDIA GeForce RTX 3080";
D3D12CreateDevice is S_OK on the 3080 (libnvwgf2umx.so loads from our
drivers folder) and 0x887A0004 (DXGI_ERROR_UNSUPPORTED) on the AMD iGPU
and on the default adapter: its user-mode driver (amdxc64.so in its own
driver store folder) was never staged. Mesa 25.2.8's d3d12 screen
(d3d12_dxcore_screen.cpp, choose_dxcore_adapter) takes
MESA_D3D12_DEFAULT_ADAPTER_NAME if set, else an integrated adapter, else
the first: the AMD iGPU, so the screen fails and the sw path falls back
to llvmpipe; its reasons are debug_printf, silent in a release build.
Next round: MESA_D3D12_DEFAULT_ADAPTER_NAME=NVIDIA for eglinfo, glxinfo
and glxgears. The slow boot (about 4 minutes black): vslop-gpup.service
was Type=oneshot and WantedBy=multi-user.target, which orders the target
after it, and the test waited there for a login; now Type=exec, and the
desktop tests run as their own transient unit (systemd-run) that sends
text-NNNN-linux-desktop.txt. The test installs the new unit from --in.

### 6.5 OpenGL on the RTX 3080; making it the session's choice
Run: glxinfo with GALLIUM_DRIVER=d3d12 and MESA_D3D12_DEFAULT_ADAPTER_NAME=
NVIDIA in the session reports "D3D12 (NVIDIA GeForce RTX 3080)". With the
adapter name alone Mesa stays on llvmpipe: in this Xwayland software-DRI
setup its own order does not reach d3d12. Wayland EGL clients still fail
(no render node). Next round: glxgears windowed and fullscreen on d3d12
and on llvmpipe (no glmark2: the HCS VM has no network), es2gears_x11 if
there, and which Mesa back end gnome-shell has loaded (libLLVM or
libd3d12 in its maps).

Making it permanent, prepared, not on: `linux/90-vslop-d3d12`, a systemd
user-environment generator that prints both variables only with /dev/dxg
in a Hyper-V VM (nothing changes under vslop's engine). The boot test
installs it when the --in folder has d3d12-env-on and 90-vslop-d3d12, and
removes it when it has d3d12-env-off, so a bad session is undone through
--in without vslop. Options:
1. session-wide (the generator): every app, gnome-shell too; gnome-shell
   would then composite through d3d12 too (untested: faster, or a broken
   login that d3d12-env-off undoes at the next boot);
2. apps without gnome-shell: not cleanly possible: GNOME starts apps
   from gnome-shell's own environment, so unsetting the variables for
   gnome-shell's unit unsets them for the apps it starts; only per-program
   wrappers (a script in /usr/local/bin per program) or .desktop overrides;
3. terminal only: both variables in ~/.bashrc behind the same check:
   programs started from a terminal, nothing else.

### 6.6 Option 1 hung the login screen; version 2; the VSlop boot splash
Option 1 (the generator for every session) hung the boot just before the
login screen: GDM's greeter runs its own user session, which got
GALLIUM_DRIVER=d3d12 too, and gnome-shell (mutter: EGL on GBM on
hyperv_drm's card0, software DRI) did not come up with it. d3d12-env-off
removed it; the next round shows why (eglinfo -p gbm with d3d12 as root,
the path mutter takes, killed after 30 s if it hangs).

- vslop-gpup-early.service (Before=display-manager.service, oneshot,
  30 s at most) fetches --in and applies d3d12-env-off before GDM starts;
  the late test also restarts the login screen after removing the setting
  when nobody is logged in.
- Version 2, prepared, off: the generator prints nothing for uids below
  1000 (the greeter's gdm user), and a drop-in for org.gnome.Shell@wayland
  and @x11 (UnsetEnvironment) keeps gnome-shell on Mesa's default. Apps
  that get the user manager's environment get d3d12: programs started
  from a terminal (gnome-terminal-server is a user service), D-Bus and
  systemd activated apps. Apps gnome-shell spawns itself inherit its
  environment and stay on llvmpipe. GTK4 apps use Wayland EGL; whether
  d3d12 works there (or hangs like mutter) is in the next desktop report.
- vslop-gl PROGRAM: one program on d3d12 (Steam: vslop-gl %command%).

Boot splash: vslop-logo.sh (since 2027-01-02 in tools/guest-tools/linux,
and set up by the guest tools' install.sh; before, only the probe ran it)
makes a Plymouth theme "vslop" from Ubuntu's
spinner theme (the two-step module and its images, a dark background,
docs/assets/vslop-icon.png from tools/make_icon.py above the spinner, no
firmware background), sets it with update-alternatives (the previous
choice kept) and rebuilds the initramfs; vslop-logo-on / vslop-logo-off
in --in. The firmware's own logo before GRUB stays: Hyper-V's UEFI draws
it, and HCS's Uefi settings (BootThis, Console, ApplySecureBootTemplate,
SecureBootTemplateId, StopOnBootFailure, EnableDebugger) have nothing for
it. The red bar with an open lock at the top during the firmware is
Hyper-V's UEFI showing that Secure Boot is off (6.7).

Run: the setting was removed and the login screen came up; gnome-shell
stays on llvmpipe. glxgears on d3d12: about 85 fps windowed, 73 full
screen, against llvmpipe's 1650 and 690: every frame is read back from
the GPU through /dev/dxg (about 12 ms) and copied into the X window. The
owner chose no session-wide setting and no wrapper for now; version 2 and
vslop-gl were taken out again, d3d12-env-off stays. Later: a Linux fast
path without the read-back (frames presented from the GPU to the host,
as appsandbox's Linux display agent does).

### 6.7 Secure Boot on, with dxgkrnl enrolled through shim
The red bar with an open lock is Hyper-V's UEFI saying Secure Boot is off.
`--secure-boot` now works in linux-vhd mode with the Microsoft UEFI CA
template (272e7447-90a4-4563-a4b9-8e4ab00526ce; the Windows template is
1734c6e8-...), which signs Ubuntu's shim. dxgkrnl is signed by DKMS with
the guest's own MOK (the prep log: kmodsign, /var/lib/shim-signed/mok/
MOK.der, made by update-secureboot-policy), so under Secure Boot the key
must be in shim's MokList, a UEFI variable. Each probe run made a fresh VM
with in-memory UEFI variables; `--guest-state FILE.vmgs` keeps them
(VirtualMachine.GuestState.GuestStateFilePath, created empty with
HcsCreateEmptyGuestStateFile when missing, HcsGrantVmAccess like the VHD).

hcs-u3.cmd: hcs-u2.cmd with --secure-boot and --guest-state
FOLDER\ubuntu-gpup.vmgs; its --in folder gets hcs-u2-in's files plus
vslop-mok-on. linux/vslop-mok.sh in the guest: when the key is not
enrolled and no request is pending, mokutil --import with the one-time
password vslopvslop and a restart 20 s later; shim's MokManager then shows
in the live window (Enroll MOK, Continue, Yes, the password, Reboot), the
VM restarts in the same run (StopOnReset false) and dxgkrnl loads. Later
runs with the same .vmgs keep the MokList and the boot entries. In
vslop's own engine the key could instead be written from the host into
the OVMF variable store (no prompt): a later vslop feature.

Run hcs-u3: Secure Boot on (the red bar is gone), the VSlop splash shows,
"SecureBoot enabled", dxgkrnl signed by the guest's key and refused by the
kernel ("Key was rejected by service"), as expected before enrollment. The
MOK step did not run: hcs-u3.cmd wrote vslop-mok-on with `echo on>`,
which in cmd switches command echo on and leaves an empty file, and the
--in server skips empty files (11 of 12 served). Now `echo enroll>`.

Next, after one manual enrollment works: vslop types the MokManager
answers itself. The guest's mok step makes a random one-time password
(not the fixed one), runs mokutil --import with it and sends it to the
host before restarting (a "mok" item over HvSocket, from the boot service
only). The host (the probe now, vslop.exe later) types only when that
request came from the guest in the same run: in the live window, through
the RDP control's keyboard input (IMsRdpClientNonScriptable::SendKeys
with scancodes), Enter on "Enroll MOK", "Continue", "Yes", the password,
"Reboot", with pauses, and checks between steps that the picture changed
(MokManager's blue screen; ideally recognised from the view's frames).

Mouse: the Ubuntu runs use the same live window (gpup_hcs_view) as the
Windows runs; the pointer only becomes active in the guest after a click
in the window. The fix for focus on hover is being made in gpup_hcs_view
for the Windows runs (hcs-w18, another branch) and applies here too. To
check afterwards on Linux: hid_hyperv's absolute pointer (the synthetic
mouse; `libinput list-devices` in the guest) and whether GNOME draws its
cursor before the first click.

### 6.8 MokManager answered by the host
The manual round passed: enrolled in MokManager, "MOK.der is already
enrolled", Secure Boot on, dxgkrnl loaded, nvidia-smi and cudaprobe on the
RTX 3080, a D3D12 device; the .vmgs keeps it.

Automatic, without the live window: `--uefi-console com1` puts the
firmware's text console (HCS Uefi.Console "ComPort1") on COM1, so shim's
MokManager draws its menus there as text and reads its keys from there;
the probe already owns that pipe. `--auto-mok` (linux-vhd only, needs
com1): `vslop-mok.sh auto` in the guest makes a random 12-character
one-time password ([a-z0-9]), runs mokutil --import with it, sends it as a
"mok-request" item to the hvshot port and restarts 5 s later (if the send
fails it revokes the request instead). The probe takes one request per
run, 8 to 16 characters of [a-z0-9], neither written to --out nor logged,
and only then starts mok_thread: for each MokManager screen it waits for
its text on COM1 (escape sequences removed, lower case, only text after
the previous step, the last 64 KB kept) and then types: a space at "Press
any key" (shim's 10 s countdown), Down+Enter at "Enroll MOK" (Continue
boot, Enroll MOK), Down+Enter at "View key" (View key 0, Continue),
Down+Enter at "Enroll the key(s)?" (No, Yes), the password at "Password",
Enter at "Reboot". A step whose text does not come in time (5 minutes for
the first, 30 s for the others) stops it; nothing goes anywhere but this
VM's COM1, so a guest faking the screens only types into itself.
hcs-u4.cmd tests it with a fresh FOLDER\ubuntu-gpup-auto.vmgs (the
enrolled ubuntu-gpup.vmgs stays). Unverified: whether Hyper-V's UEFI with
Console ComPort1 gives shim's MokManager a serial ConIn/ConOut, and its
terminal type (the keys sent are VT100).

Run u4: MokManager's "Press any key" showed in the live window and timed
out; COM1 got only the firmware's terminal reset (ESC [2J ESC [=3h) and
no MokManager text: with Console "ComPort1" Hyper-V's UEFI still draws
shim on the video. So the screens now come from the live window's picture
(PrintWindow of the view's window from the probe, a 32x32 grid of
samples; MokManager's background is blue), and the keys still go to COM1:
whether the firmware reads console input from COM1 is what the next run
shows. mok_thread: after the request it waits for the firmware's next
start (the terminal reset on COM1), presses space once shim's blue screen
is there and checks that the picture changes to the menu (again every
3 s, 4 times; blind spaces after 20 s without blue), then each answer
only after the picture changed, saving mok-*.bmp to --out. hcs-u4.cmd
deletes ubuntu-gpup-auto.vmgs at its start, and the guest revokes an
older pending request before asking again (the host knows only a password
sent in its own run). If COM1 input does not reach the firmware, the
fallback is typing through the RDP control (IMsRdpClientNonScriptable::
SendKeys): a "keys" command on gpup_hcs_view's machine pipe.

Run u4 v2: the watcher never started. It waited for the firmware's
terminal reset on COM1, but that comes only at the VM's first start, not
at the guest's restart (the line was printed late, at its newline). Now
the probe watches the live window from the request on (2 minutes), saves
what it sees every 10 s (mok-watch-NN.bmp), and the COM1 detector is gone.

Run u4 v3: the watcher ran, but its 40%-blue test never fired. On
Hyper-V's video MokManager is light text on black, and its 10 s countdown
fell between the 10 s grabs. v4 (built, not run, parked): MokManager is
found by the picture's states. The desktop goes (blank, one colour, or a
firmware logo), then text on black that changes by itself (the countdown)
or stays 5 s. The menu is the picture changing after the key and then
holding still for 2 s. A BMP is saved at every state change and every
second from the restart on. Typing over COM1 was never tested. The owner
then chose to write MokList into the guest state from the host instead
(6.9), so MokManager automation is parked.

### 6.9 MokList written by the host (vmgs-mok)
The owner's choice instead of MokManager automation: vslop makes the
module signing key and writes it straight into the VM's UEFI variables
(HCS: the .vmgs guest state; vslop's own engine later: the OVMF VARS
file), then gives the key to the guest tools.

The format, from reading microsoft/openvmm (MIT; facts only, the C is
written fresh in `tools/gpup-hcs/vmgs_mok.c`):
- A .vmgs is a fixed VHD (data from offset 0, the 512-byte footer at the
  end) with 4096-byte blocks.
- It has two 168-byte headers, at offsets 0 and 512. Each carries
  "GUESTRTS", version 3.0, an IEEE CRC32 over itself with the checksum
  zeroed, a sequence number and the file table's block. The valid header
  whose sequence is the other's plus 1 is the active one.
- The file table is one block of 64 entries of 64 bytes: offset, blocks,
  valid bytes, nonce, tag, attributes.
- File 1 (BIOS_NVRAM) holds the UEFI variables, packed back to back. Each
  is a 48-byte header (type 0, length, attributes, EFI_TIME, vendor GUID,
  name bytes, data bytes), then the UTF-16 name with its NUL, then the
  data. Limits: names 2 KB, data 32 KB, the whole blob 128 KB.
- Without encryption (no key protector, our case) nothing else checks
  the data.
- The format's own writer is crash-safe: new data and a new file table go
  to free blocks, then the inactive header slot gets sequence + 1.
  vmgs-mok writes the same way.
- vmgstool can dump and remove variables but not add them.

`vmgs-mok.exe` (mingw: `x86_64-w64-mingw32-gcc -municode -O2 -Wall -o
build/vmgs-mok.exe tools/gpup-hcs/vmgs_mok.c -lcrypt32 -ladvapi32
-lole32`) has three commands:
- `dump FILE`: read only. Shows the headers, files and variables, with
  the certificates in signature lists (subject, SHA-1).
- `add FILE CERT.der`: the VM off (the file is opened exclusively). It
  appends an EFI_SIGNATURE_LIST of one X.509 entry (owner: shim's GUID,
  as mokutil does) to MokList (605dab50-..., attributes NV|BS; any other
  attributes and it refuses). It removes MokNew and MokAuth (a pending
  MokManager request) and keeps FILE.before-mok. Encrypted files are
  refused, and adding the same certificate twice does nothing.
- `keygen DIR NAME`: MOK.der, a self-signed X.509 with RSA 2048 and
  SHA-256, CN "VirtualSlop MOK NAME", 10 years, the same extensions as
  Ubuntu's DKMS MOK (basicConstraints CA:FALSE, digitalSignature,
  codeSigning plus 1.3.6.1.4.1.2312.16.1.2, a subject key identifier).
  MOK.priv, the PKCS#8 PEM; its DER is written by the tool, because
  crypt32 cannot encode PKCS#8 from a CAPI blob under Wine. The key lives
  in a temporary CAPI container that is deleted afterwards. DIR and
  MOK.priv get a protected DACL for the current user only; DPAPI is the
  other option if the host should keep it encrypted.

Tested under Wine on a synthetic file built from the layout above:
- add, then read back by an independent reader: the certificate's bytes
  are equal;
- the backup equals the original;
- a second add does nothing; a third certificate is appended;
- OpenSSL: the cert's self-signature verifies, the key matches the cert,
  and a SHA-256 signature made with the key verifies.

To check first: that Hyper-V's own UEFI (not OpenHCL) uses this blob for
file 1. `hcs-u5-dump.cmd` dumps the manually enrolled ubuntu-gpup.vmgs,
which should list MokList with the guest's DKMS key.

`hcs-u5.cmd` does the full round:
1. keygen once into FOLDER\ubuntu-gpup-mok\, then add MOK.der to
   ubuntu-gpup-auto.vmgs (created by an earlier boot).
2. hcs-u5-in\ gets the hcs-u2-in files plus MOK.der and MOK.priv, and the
   VM boots with `--secure-boot --guest-state ubuntu-gpup-auto.vmgs`.
3. The guest (vslop-gpup-test.sh) installs the pair 0600 into
   /var/lib/shim-signed/mok/, where Ubuntu's DKMS signs from, and keeps
   the old pair as *.vslop-prev. It shreds the fetched MOK.priv.
4. If dxgkrnl's sig_key is neither the cert's serial nor its SKI, it runs
   `dkms build/install --force`, and the dxgkrnl section's modprobe then
   loads it in the same boot.
5. MOK.priv is deleted from hcs-u5-in\ after the run.

The fetched --in folder is now 0700 with 0600 files (vslop-hv.py), and the
early unit removes its copy. The first boot with an older vslop-hv.py
still fetches with 0644: test.sh chmods at once.

Run u5 (2026-12-29): keygen worked, but ubuntu-gpup-auto.vmgs is a
**VMGS version 1** file. That is what Hyper-V's own worker (not OpenHCL)
writes, and openvmm does not read it (vmgstool takes v1 only as
HvGuestState's JSON export). The layout, learned from the owner's two
files (one enrolled by MokManager, one not):
- The fixed VHD holds a GPT with one partition, type
  700f0c12-1515-4e4d-8d32-53f685bf44af, "Guest Runtime State Partition"
  (LBA 34..8158).
- Partition sectors 0 and 1 hold two 0x60-byte headers: "GUESTRTS", u32
  version 0x00010000, u32 CRC32 (IEEE, over the 0x60 bytes with the
  checksum zeroed), u32 sequence, u32 header size 0x60, u32 entry size
  0x20, u32 active slot, then two slot entries {u64 sector, u64 sectors,
  u64 valid bytes, u64 0}. Sectors are 512 bytes from the partition start;
  the slots are at sectors 2 and 4063, 4061 sectors each. The valid header
  with the higher sequence is current and names the active slot.
- A slot holds the VM's runtime state as UTF-16LE JSON, NUL included:
  `{"Version":..,"Devices":{"ac6b8dc1-...":{"Version":{"Major":8,..},
  "States":{"Nvram":{"Vendors":{"<guid>":{"Variables":{"<name>":
  {"Attributes":N,"Data":[bytes]}}}},"LastUpdateTime":..},
  "SecureBootTemplate":{..}}},..}}`. This is the same tree as
  HvGuestState's export; the variables are not encrypted.
- The worker writes the inactive slot, then the other header with
  sequence + 1. A half-written slot under the old header was seen in the
  file that was never enrolled, so this order is what keeps it
  crash-safe. The GPT and the VHD footer never change.
- The MokList that MokManager wrote: attributes 3, one X.509 list, owner
  shim's GUID. That is the same structure vmgs-mok writes.

`dump` and `add` now handle v1:
- `add` rebuilds only shim's Variables object (it drops MokNew and
  MokAuth, and appends to or creates MokList). The rest of the JSON text
  is kept byte for byte, and the result is parsed again before writing.
- It writes the inactive slot (zero-filled after the data), then the
  other header.

Checked on copies of the two files:
- dump of the enrolled one lists MokList with "x-vslop-PC Secure Boot
  Module Signature key".
- add on the never-enrolled one: MokNew and MokAuth are gone, MokList
  carries exactly our cert, and everything else in the JSON is identical.
  Only header sector 0 and slot 0 changed, and both headers' CRCs are
  valid.
- A second add does nothing; add on the enrolled file appends a second
  list.

Run u5, second try (2026-12-29): PASSED.
- vmgs-mok add wrote the v1 file, and Ubuntu booted with Secure Boot
  without a MokManager screen.
- The report says "MOK: installed the host's key" and "MOK.der is
  already enrolled". DKMS signed dxgkrnl again (sig_key 25D175E5...,
  signer "VirtualSlop MOK ubuntu-gpup").
- /dev/dxg is present, cudaprobe reports GPU work OK, and d3d12probe
  made a D3D12 device on the RTX 3080, all in the same boot.

So MokList written from the host replaces MokManager for HCS VMs.
MOK.priv sits in the share's hcs-u5-in\ while the VM runs; hcs-u5.cmd
deletes it afterwards.

The other way round (option B, not built): the guest makes the pair and
sends only MOK.der; the private key never leaves the guest. It costs one
more boot before MokList takes effect, and a reinstalled guest brings a
new key (the host appends it). The writer is the same.

#### Target product model (owner-approved 2026-12-29; not built)
Plain key files (vmgs-mok keygen, hcs-u5) are for testing only. The
product signs guest drivers on the host, with a key that never leaves the
host's TPM ("option B-host-signs").

- **When.** The key is made when a VM first needs signed guest drivers:
  Secure Boot on and GPU-P (or any other vslop guest driver) enabled.
- **Key.** One per VM, created inside the host TPM with CNG's
  "Microsoft Platform Crypto Provider" (NCrypt). It is a per-user key
  in the owner's profile and cannot be exported. An optional UI policy
  (NCRYPT_UI_POLICY) can ask for Windows Hello or a PIN before it signs.
  - RSA-2048 by default, which every TPM 2.0 and every Ubuntu kernel
    handle.
  - ECDSA P-256 or P-384 could be a later option. The kernel verifies
    ECDSA module signatures since 5.13, but only when CONFIG_CRYPTO_ECDSA
    is built in. Check on the guest with `grep CONFIG_CRYPTO_ECDSA
    /boot/config-$(uname -r)`. TPMs always have P-256; P-384 depends on
    the TPM.
- **Trust.** vslop makes a self-signed X.509 cert for the key (signed by
  the TPM through NCryptSignHash, with the same extensions as keygen).
  vslop writes it into the VM's MokList: on HCS in the guest state file,
  on vslop's own engine in the OVMF VARS file. shim mirrors MokList to
  MokListRT, and the kernel's machine keyring trusts it.
- **Guest API.** It offers the public cert and a signing service.
  - The guest's DKMS sign hook (DKMS `sign_file`, a vslop helper) sends
    the module's SHA-256 digest, or the module itself, over HvSocket.
  - vslop signs a PKCS#1 v1.5 SHA-256 DigestInfo with NCryptSignHash. It
    writes the CMS SignedData itself: detached, issuer and serial as the
    signer id, no signed attributes (like sign-file's CMS_NOATTR).
  - The guest appends the module_signature trailer (id_type
    PKEY_ID_PKCS7, sig_len big-endian) and the "~Module signature
    appended~" marker.
  - The private key never leaves the TPM.
  - Scope: guest root can have anything signed. That is no worse than
    root in that guest, because only that VM's MokList trusts the key.
- **Rotation.** At updates, after a move to another host, or after a TPM
  reset:
  1. Make the new key and add its cert to MokList next to the old one.
  2. Sign with the new key.
  3. Remove the old cert after the next reboot.
  
  MokList can only be written while the VM is not running. HCS: a
  StopOnReset window between restarts. vslop's own engine: at reset, in
  its own variable store.

### 6.10 The host TPM signs guest modules (built; hcs-u6)
The target model above, built for the HCS research tools. No private key
file exists anywhere; the guest gets the public certificate and
signatures.

Host, `vmgs-mok.exe` (now also `-lncrypt`; the shared parts are in
`tools/gpup-hcs/tpmkey.h` and `modsign.h`):
- `tpm-info`: the TPM's platform string, the provider's signature
  algorithms, and which keys it makes: RSA 2048 and 3072, ECDSA P-256 and
  P-384 (each made and deleted again), and which digests it signs with
  PKCS#1. Answers the RSA-3072 question per machine.
- `tpm-keygen DIR NAME [--bits 2048|3072] [--consent]`: the key
  `VirtualSlop-MOK-NAME` in CNG's Microsoft Platform Crypto Provider:
  per user (the account running it; an elevated prompt of the same
  account sees the same key), signing only, export policy 0 (the provider
  cannot export TPM keys anyway). `--consent` sets NCRYPT_UI_POLICY
  (NCRYPT_UI_PROTECT_KEY_FLAG): the provider then asks for the key's PIN
  before it signs; off by default. That is a per-key PIN, not Windows
  Hello: Hello-gated keys live in the Passport/NGC provider
  (KeyCredentialManager), which signs data rather than a given digest, so
  it would need the whole module on the host. Not built.
  The certificate DIR\MOK-TPM.der is made by CertCreateSelfSignCertificate
  with the NCrypt key handle (the TPM signs it), with keygen's extensions,
  CN "VirtualSlop TPM MOK NAME". An existing key and certificate are kept
  (and checked to belong together).
- `tpm-sign NAME CERT FILE OUT.p7s`: FILE's module signature as the guest
  gets it, verified by crypt32 (CryptMsg, detached, signer by public key)
  before it is written: hcs-u6 runs it as a self test.
- `tpm-delete NAME`.

The signature (modsign.h): the kernel's module verifier
(VERIFYING_MODULE_SIGNATURE) refuses authenticated attributes, so the
signature is PKCS#1 v1.5 SHA-256 over the module's digest itself
(NCryptSignHash), in a detached PKCS#7 SignedData: version 1, digest
sha256, content type id-data, no certificates, one SignerInfo with
issuer and serial number and rsaEncryption. Checked on Linux
(`sh tools/gpup-hcs/modsign-check.sh`, with modsign_check.c):
- the C layout is byte for byte what `openssl cms -sign -noattr -nocerts
  -binary -md sha256` makes for the same key, and openssl verifies it;
- a module signed through `vslop-hv.py sign-file` (against a stand-in
  host that signs with openssl and lays out with modsign.h) is byte for
  byte the file the kernel's own `scripts/sign-file sha256` makes (6.8
  headers), also when the module was already signed (the old signature is
  replaced).
The digest is always SHA-256: Ubuntu's CONFIG_MODULE_SIG_HASH is sha512,
but the verifier takes any hash it has, and some TPMs do not sign SHA-512.

The probe: `--sign-key NAME --sign-cert FILE.der` (linux-vhd). At start it
opens the key and checks the certificate against it; without both it
does not start (fail closed). A type 3 item "sign" on the hvshot port
whose data is exactly 32 bytes gets "VSR1", 1, then "pkcs7" (the DER) or
"error" (a short reason); at most 512 per run, each logged as `[sign]`.
Whoever is root in the guest can have any digest signed: that is root in
that guest, and only this VM's MokList trusts the key.

The guest: `vslop-hv.py sign-file HASH KEY CERT MODULE [DEST]` takes the
arguments of sign-file and kmodsign, sends the SHA-256 of the module
(without an old signature), appends the PKCS#7, struct module_signature
(id_type 2, sig_len big-endian) and the marker, and replaces the file
atomically. vslop-gpup-test.sh, when the --in folder has MOK-TPM.der:
installs it as /var/lib/vslop/mok/MOK-TPM.der, writes
/usr/local/sbin/vslop-sign-file (runs the above) and
/etc/dkms/framework.conf.d/vslop-host-sign.conf (`sign_file`,
`mok_certificate`, and `mok_signing_key` pointing at a placeholder text
file, because DKMS makes a key pair when that file is missing; DKMS 3.0.10
and later read framework.conf.d and these three names). Then DKMS signs
dxgkrnl again and the new file is loaded in the same boot.

`hcs-u6.cmd` (elevated, VM off): keeps run u5's ubuntu-gpup-auto.vmgs as
ubuntu-gpup-u5-backup.vmgs (once), starts from a fresh copy
ubuntu-gpup-u6.vmgs, runs tpm-info, tpm-keygen (key "ubuntu-gpup",
certificate in FOLDER\ubuntu-gpup-tpm\), the tpm-sign self test and add,
then boots with `--sign-key`. The copy still trusts u5's file key, which
may load the old dxgkrnl first; the guest unloads it when unused and
loads the TPM-signed file. Expected in linux-report.txt: "MOK: dxgkrnl
now signed by <the TPM cert's serial>, signer VirtualSlop TPM MOK
ubuntu-gpup", "loaded the TPM-signed dxgkrnl", /dev/dxg; in
hcs-u6-run.txt `[sign] #1`.

Not checked on Wine: Wine 6's ncrypt is a stub, so the NCrypt paths
(and crypt32 with an NCrypt key) run first on the owner's machine.

ECDSA (report only, not switched): the kernel verifies ECDSA module
signatures since 5.13; Ubuntu's 6.8 kernels have CONFIG_CRYPTO_ECDSA=m
(a module, loaded on demand) and RSA module keys. An ECDSA MOK would
depend on that on-demand load at the first verification, so RSA-2048
stays the default; the guest report prints the kernel's settings.

Rotation (design): at an update, a host move or a TPM reset vslop makes
the new key (VirtualSlop-MOK-NAME-2), adds its certificate to MokList
next to the old one and signs with the new key from then on. The old
certificate is removed (a `remove` command, not built) at the next time
the VM is off after a boot that loaded modules signed by the new key.
HCS can write the .vmgs only while the VM is not running: the product
would run the VM with StopOnReset, so a guest restart stops the compute
system, vslop writes MokList and starts it again with the same files
(the window and the RDP session reconnect). Until the old certificate is
gone both keys are trusted, which is harmless: both are this VM's.

### 6.11 A virtual TPM in the HCS VMs (hcs-t1, hcs-t2: works, .vmgs unencrypted)
How HCS turns it on, without VMMS (facts from hcsshim's schema and from
NanaBox and appsandbox, all MIT):
- The HCS schema has `VirtualMachine.SecuritySettings`: `EnableTpm` and
  `Isolation` {`IsolationType`, `HclEnabled`, `LaunchData`, `DebugHost`,
  `DebugPort`}. There is no key protector field anywhere in the HCS
  schema, and GuestState has only GuestStateFilePath, GuestStateFileType,
  RuntimeStateFilePath and ForceTransientState.
- NanaBox and appsandbox send exactly `"SecuritySettings":{"EnableTpm":
  true,"Isolation":{"IsolationType":"GuestStateOnly"}}` with a
  GuestStateFilePath (.vmgs, HcsCreateEmptyGuestStateFile) and a
  RuntimeStateFilePath (.vmrs, HcsCreateEmptyRuntimeStateFile). Neither
  sets up a key protector or touches the "Shielded VM Local
  Certificates" store. NanaBox documents it for Windows 11 24H2 hosts and
  later, and not with only the Virtual Machine Platform feature (full
  Hyper-V needed); appsandbox turns it on for x64 Windows guests (ARM64
  hosts have no vTPM, it bypasses Setup's TPM check there instead).
- hcsshim uses IsolationType GuestStateOnly for confidential Windows
  containers without SNP hardware, with a prebuilt VMGS; its other values
  are VirtualizationBasedSecurity and SecureNestedPaging.

So for HCS the vTPM's protection is chosen by vmwp itself; Hyper-V's
classic local key protector (Set-VMKeyProtector -NewLocalKeyProtector, the
"untrusted guardian" certificates) belongs to VMMS VMs and has no HCS
equivalent we can pass. What vmwp does to the .vmgs with GuestStateOnly is
not documented, so the runs measure it:
- `--tpm` (needs --guest-state) and `--runtime-state FILE.vmrs` in the
  probe, the JSON as above.
- `vmgs-mok dump` prints the v1 JSON's outline: the top-level keys, each
  device and the size of each of its States, so a vTPM state (or a
  change of format: v3, encryption) shows.
- The guest report has a TPM section: /dev/tpm*, the TPM version, and
  TPM2_ReadClock's resetCount, which goes up by one per boot when the
  vTPM's state is kept in the file.
- `hcs-t1.cmd` (Ubuntu, after hcs-u6): on a copy of the u5 backup, boot 1
  with --tpm (once more with a new empty file if HCS refuses the old one),
  dump, `vmgs-mok add`, boot 2 with --tpm, dump. Boot 2's resetCount =
  boot 1's + 1 means MokList writing keeps the vTPM's state.
- `hcs-t2.cmd` (Windows 11, run 21's machine): disk-tpm.vmgs, a kept copy
  of disk.vmgs, with --tpm; Get-Tpm in secureboot.txt and the dumps.

What the results decide (the owner's choice: vTPM on by default for
Windows HCS VMs, opt-in for Linux):
1. NVRAM still readable v1 JSON, vTPM state beside it (the classic
   Hyper-V layout, where only the vTPM blob is encrypted): vmgs-mok works
   unchanged; `add` keeps every other byte, so the vTPM blob survives.
   Product: on as decided, nothing else needed.
2. The whole file encrypted (a v3 file with an encryption algorithm, or
   an unreadable slot): MokList can then only be written with the file's
   key. Look for it where vmwp keeps it (the .vmrs, a per-VM machine key,
   the local guardian certificates) and decrypt and re-encrypt in
   vmgs-mok only if that key is reachable from the owner's elevated
   process. Otherwise the Linux key goes in the other way, through shim
   from inside the guest (mokutil --import, answered by the host: 6.8,
   parked) or a Linux guest keeps the vTPM off while it needs host-signed
   drivers (it is opt-in for Linux anyway).
3. HCS refuses the TPM (old Windows build, VMP only): the capability flag
   says no and the option is greyed.

Caveats for the product: the vTPM's secrets (BitLocker, Hello, LUKS with
systemd-cryptenroll) live in the .vmgs: losing it or swapping in an older
copy loses them, so the .vmgs is part of the VM and of its backups, and a
VM moved to another PC may lose the vTPM if vmwp binds it to this host. A
Windows guest that sees a TPM may turn on device encryption by itself.

Results (2026-12-30, the owner's AMD 7800X3D host, run by the runner as
hcs-u8 and hcs-w22):
- hcs-u6 passed. tpm-info: AMD fTPM 2.0; RSA-2048 yes, RSA-3072 no
  (NTE_INVALID_PARAMETER), ECDSA P-256 and P-384 yes. tpm-keygen and the
  self test passed; `[sign] #1`; DKMS signed dxgkrnl with "VirtualSlop
  TPM MOK ubuntu-gpup", it loaded under Secure Boot, /dev/dxg, CUDA work
  OK. So RSA-2048 stays (3072 is not there on this TPM).
- HCS gives both guests a TPM 2.0 with only the SecuritySettings above:
  Ubuntu sees "Microsoft Virtual TPM 2.0" (ACPI TPM2 "VRTUAL VTPM",
  tpm_crb MSFT1001, /dev/tpm0 and /dev/tpmrm0); Windows 11 reports
  TpmPresent True, TpmReady True, Secure Boot on.
- **The .vmgs is not encrypted.** At the first boot with --tpm vmwp turned
  the version 1 file into a VMGS v3 file with encryption "none": files
  BIOS_NVRAM, TPM_PPI (28 bytes), TPM_NVRAM (32 KB), RTC_SKEW (8 bytes,
  Windows) and the extended file table, none marked encrypted. So no key
  protector is involved and nothing needs decrypting: option 1.
- The conversion kept PK, KEK, db, dbx, the boot entries and SbatLevel,
  but **MokList was gone** after the first vTPM boot (the guest said "not
  enrolled", dxgkrnl did not load). vmgs-mok add on the v3 file put it
  back; the next boot had "already enrolled", the kernel loaded the
  certificate into its machine keyring, dxgkrnl loaded and /dev/dxg was
  there.
- The vTPM's state survived that write: TPM2_ReadClock's resetCount was 2
  in boot 1 and 3 in boot 2 (the add between them rewrote only
  BIOS_NVRAM, the file table and a header; TPM_NVRAM is left as it was,
  as also checked under Wine on a synthetic v3 file).
- Windows started BitLocker device encryption by itself once it saw the
  TPM (VolumeStatus EncryptionInProgress, ProtectionStatus Off: a clear
  key until the protector is turned on). From then on that disk belongs
  with disk-tpm.vmgs.

What that means for the product (built in the tools):
- vTPM on: `--tpm` with a guest state file (and a runtime state file, as
  NanaBox and appsandbox do). Default on for Windows HCS VMs, opt-in for
  Linux (the owner's choice).
- MokList is written before every start of a Secure Boot VM with
  host-signed drivers ("ensure"): `vmgs-mok add` writes nothing when the
  certificate is there, and exits with 3 on a file that has never booted.
  Turning the vTPM on for an existing VM costs one boot without MokList
  (the conversion drops it); the next start puts it back. With
  StopOnReset the product can do that at the guest's own restart.
- `vmgs-mok dump` now names the v3 files and prints each one's bits per
  byte, to see whether TPM_NVRAM itself is plain or encrypted inside the
  unencrypted file (`hcs-t3.cmd`, read only; result below: plain). If
  it is plain, the .vmgs carries the vTPM's secrets (BitLocker's, Hello's,
  LUKS's) in the clear: the product then creates the .vmgs and .vmrs with
  an owner-only ACL (plus the VM's grant), treats the file as part of the
  VM in backups and moves, and may later encrypt it at rest with the host
  TPM key while the VM is off. Either way a copied .vmgs carries the
  vTPM, and a lost one loses it.
- hcs-t3 (read only, both files after their vTPM boots): encryption
  "none"; Ubuntu's TPM_NVRAM 32768 bytes at 0.23 bits per byte, Windows'
  at 1.49; BIOS_NVRAM about 7.5 (not compression: dump parses its
  variables directly; the 21 KB dbx of SHA-256 hashes and the
  certificates are random-looking data). **The vTPM's state is stored in
  the clear**: mostly zeros with the TPM's seeds and objects in between.
  Whoever can read the .vmgs can rebuild the vTPM and unseal what the
  guest sealed to it (BitLocker's key, Hello, LUKS with
  systemd-cryptenroll). Hence 6.12.

### 6.12 Protecting the guest state (built: vmgsprot.h; hcs-t4)
Two layers, both in `tools/gpup-hcs/vmgsprot.h`, used by vmgs-mok and
(the first) by the probe.

**Owner-only files.** `prot_acl()` makes a file's DACL protected (nothing
inherited from the folder) with full access for the current user and
SYSTEM, and keeps every ACE of a VM account (S-1-5-83-*, which
HcsGrantVmAccess adds; S-1-5-83-0 is the "Virtual Machines" group). It
reads the result back and reports an error if it did not take (Wine, or
a volume without ACLs such as exFAT). `vmgs-mok protect FILE...
[--check]`. The probe runs it on --guest-state and --runtime-state
before every start: with --tpm a file it cannot make owner-only stops the
run (fail closed); without --tpm it only says so. The product does the
same at creation (HcsCreateEmptyGuestStateFile, HcsCreateEmptyRuntime
StateFile) and before each start, and refuses a vTPM on a volume
without ACLs unless the file is sealed.

**Sealed while the VM is off.** `vmgs-mok seal FILE NAME [--dpapi]
[--remove-plain]` writes FILE.vsenc: AES-256-GCM (BCrypt) under a fresh
random key; that key is wrapped by an RSA-2048 key in the host TPM,
"VirtualSlop-VMGS-NAME" (Platform Crypto Provider, per user, decrypt
only, not exportable, made on first use; OAEP-SHA256, PKCS#1 v1.5 when
the TPM lacks it), or with DPAPI (`--dpapi`: user-bound, for hosts
without a TPM, and the path tested on Wine). Layout: "VSLSEAL1", version,
wrap type, lengths, the plain file's SHA-256, nonce, tag, then the key
name, the wrapped key and the ciphertext; the header, name and wrapped
key are GCM's additional data. `unseal FILE.vsenc [OUT]` decrypts,
checks the tag and the SHA-256, and writes OUT (default FILE).
Never losing the file:
- every write goes to a new random name next to the target (CREATE_NEW,
  write-through), is flushed, made owner-only and renamed over it;
- seal reads its result back from the disk and decrypts it the way
  unseal will (so the TPM's decrypt path runs on every seal) and compares
  it with the plain file before it reports success; only then does
  `--remove-plain` delete the plain file;
- unseal never overwrites a different existing file (an equal one is
  "nothing to do") and keeps the sealed file.
Tested on Wine with DPAPI on a 4 MB synthetic v3 file: seal, unseal over
an equal file, seal --remove-plain then unseal gives the same bytes; a
differing plain file is not overwritten; a flipped ciphertext byte, an
out-of-range length and a truncated file are refused without writing
anything. The TPM wrap needs the owner's machine (hcs-t4.cmd: protect,
seal, unseal elsewhere and compare, seal --remove-plain, unseal, a vTPM
boot, seal again).

What it protects and what not:
- It protects the .vmgs at rest: a copy of the VM folder, a backup, the
  file read by another account (with the ACL), and a disk taken out of
  the PC (the key is in this PC's TPM; with DPAPI, in the user's
  profile).
- It does not protect while the VM runs (vmwp needs the plain file), nor
  against the same user or an administrator on the running host, nor the
  old clusters of a deleted plain file (NTFS keeps them until reused; an
  SSD trims them eventually). The plain file exists only from start to
  stop.
- Losing the TPM key (TPM cleared, Windows reinstalled, another PC)
  loses the sealed file. The product therefore keeps the plain file
  until sealing verified, offers an explicit "export unsealed" for moves,
  and seals with --dpapi where there is no TPM.

Product flow (for the integration, not wired into the probe): at start,
if FILE.vsenc exists and FILE does not, unseal; protect; grant; start.
At stop, after the compute system has ended and its handles are closed,
seal --remove-plain. A crash between start and stop leaves the plain
file, which the next start uses (seal is only ever a copy until it
verified). Sealing is an option ("encrypt the VM's TPM state at rest"),
on by default when the vTPM is on and the host has a TPM.

## Iterating without a restart: the control port's gpup commands

With VSLOP_DEBUG=gpup and -control:

    gpup get                 the values the guest is answered with, and what was set
    gpup set KEY VALUE       a VSLOP_GPUP_* value (prefix optional), ANSWER_<command> or
                             QAI_<type> (NTSTATUS, hex); an empty VALUE removes KEY
    gpup replug              rescind the vPCI bus, the vGPU and the global channel; once the
                             guest sent RELID_RELEASED for all three (10 s at most), apply the
                             values and offer them again (global, vGPU, then the bus)
    gpup log [LINES]         the last gpup/vpci/vmbus log lines (512 kept)

Values set over the port are looked up before the environment. ANSWER_N
replaces the status of command N's completion (zeros after it; for
OPENADAPTER the status after the handle; GETINTERNALADAPTERINFO has no
status and is not overridable). On the Linux bench (`sh
tests/gpup_linux_bench.sh replug`) dxgkrnl destroys the adapter at the
rescind and re-creates it from the new offers; the second probe lists
it.

## Licences

The message layouts, constants and GUIDs come from reading Microsoft's
GPL-2.0 Linux drivers (`include/linux/hyperv.h`, `drivers/hv/*`,
`drivers/hv/dxgkrnl/dxgvmbus.h`, `dxgmodule.c`; WSL2-Linux-Kernel
linux-msft-wsl-6.6.y, read 2026-12-28). Only facts are used: numbers,
layouts, GUIDs and the ring rules. The C in vslop is written fresh, and no
code from those files, QEMU or OpenVMM was copied. GuestHouse's code was
not looked at.

Option C (above) used facts from Microsoft's public HCS/HDV/WHP
documentation, microsoft/WSL and microsoft/hcsshim (MIT; JSON field names
and call order), and the public symbols and disassembly of Windows'
dxgkrnl.sys, vmwp.exe and gpupvdev.dll (function names, call graph,
strings). tools/gpup-hcs/gpup_hcs_probe.c is written fresh.
