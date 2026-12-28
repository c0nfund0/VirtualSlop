<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# GPU paravirtualization (GPU-P / GPU-PV) in vslop: a study

Written 2026-12-28. Nothing here has run. Every claim comes from the
sources at the end (all read 2026-12-28), or it is marked as a guess or an
unknown. This study replaces section G of docs/WIN3D_STUDY.md (branch
`study/win3d`), which said "nothing to build". That was wrong on one point:
WHP does give a user-mode VMM what VMBus needs (see "VMBus on WHP").

## Verdict

**Possible, with conditions.** No step needs a host kernel driver,
test-signing or administrator rights. Someone has already done it:
Guesthouse runs GPU-PV on its own WHP VMM, through D3DKMT, since
2026-12-24. So vslop cannot be the first. It could be the first under a
free licence (Guesthouse's licence now allows only personal,
non-commercial use).

The conditions:
1. **Windows host only.** The bridge calls the host's D3DKMT thunks, and
   Linux has none. On KVM you would need a back end for each vendor's Linux
   driver. Guesthouse has that on Linux, but it is a separate, much larger
   project.
2. **A recent WHP:** hypercall exits (`HypercallExit`), notification
   ports, `WHvPostVirtualProcessorSynicMessage`, triggers and
   `WHvMapGpaRange2`. They are all in the SDK. Which Windows builds have
   them is unknown (see U2).
3. **One host helper process for each guest process that uses the GPU.**
   Windows gives each process one GPU address space, and the guest's
   processes must not share one. vslop's guest RAM must become a shared
   section, so that the helpers can map it (today it is `VirtualAlloc`).
4. **Code for each vendor, tied to driver versions.** Some messages come
   from the guest *kernel*, not from a guest program: the desktop's
   surfaces, CDD/GDI, present tokens. They have no user-mode D3DKMT
   equivalent, and their private driver data must be built or rewritten
   for each vendor. Guesthouse says its NVIDIA path works "only with data in
   the forms that this driver has". This is the biggest, never-ending cost.
5. **Security:** the guest can feed data into the host GPU kernel driver.
   This is the same exposure as Hyper-V GPU-P, but vslop then owns it. It
   needs jailed helpers (an AppContainer each) and strict message parsing.
   A GPU hang resets the host display.
6. **Guest setup:** the host's driver package is copied into the guest's
   `HostDriverStore`, at the same version as the host, and copied again
   after every host driver update.

Secure Boot can stay on in the guest. The guest runs Microsoft's in-box
Virtual Render driver and the vendor's signed user-mode DLLs. No guest
kernel driver from vslop is needed.

## How GPU-PV works (from Microsoft's page and the Linux guest)

- The guest has **no vendor kernel driver**. The in-box Virtual Render
  Device driver (VRD) loads the guest's dxgkrnl. That dxgkrnl sends every
  D3DKMT thunk to the host over VMBus. The vendor's user-mode driver (UMD)
  runs in the guest, loaded from
  `%windir%\system32\HostDriverStore\FileRepository\<dir>\`. The host
  reports the UMD's DriverStore path, and the guest maps it to the
  HostDriverStore path. (Microsoft, "GPU paravirtualization".)
- On Hyper-V the host side is `vrdumed.dll` in `vmwp.exe` plus the host's
  dxgkrnl. Host dxgkrnl makes one DXGPROCESS for each guest process. The
  vendor kernel driver (KMD) runs its calls in the context of
  `vmmem.exe`. The KMD is told which processes are VM processes
  (`DxgkDdiCreateProcess`, `DxgkDdiSetVirtualMachineData`). The KMD must set
  `DXGK_VIDMMCAPS::ParavirtualizationSupported`.
- The guest's "IoSpace" (an MMIO range it gets from the VMBus offer and
  reports with `SETIOSPACEREGION`) is backed by `vmmem`'s virtual address
  space. Locked allocations and fence pages appear there.
- Messages: at most 128 KB, no chunking (`DXG_MAX_VM_BUS_PACKET_SIZE`).
- Discovery, as the Linux guest sees it (dxgmodule.c): two VMBus channel
  classes, global `{dde9cbc0-5060-4436-9448-ea1254a5d177}` and per vGPU
  `{6e382d18-3336-4f4b-acc4-2b7703d4df4a}`. There is also a **PCI device
  1414:008E** ("virtual render"; 1414:008A is the compute accelerator).
  Its config space holds the vGPU channel's instance GUID at offset 192,
  then the interface version (40; the oldest compatible is 16), the host
  vGPU LUID and the host capabilities (`map_guest_memory`). On Hyper-V
  that PCI device arrives on the VMBus PCI bus (`{44c4f61d-4444-4400-9d52-802e27ede19f}`).
  It is a guess that the Windows VRD binds to the same PCI ID (see U1).

## a. The messages and their D3DKMT counterparts

Taken from `dxgvmbus.h` in microsoft/WSL2-Linux-Kernel, branch
linux-msft-wsl-6.6.y. "Public" means the thunk is exported by
gdi32/win32u and callable by an ordinary process (documented in d3dkmthk.h,
or exported and used by WSL's libdxcore).

| Class | Messages | Host side in vslop |
|---|---|---|
| **Public D3DKMT, maps cleanly** (called in the helper process of that guest process) | CREATEDEVICE, DESTROYDEVICE, CREATEALLOCATION (non-primary), DESTROYALLOCATION, CREATECONTEXTVIRTUAL, DESTROYCONTEXT, CREATESYNCOBJECT, DESTROYSYNCOBJECT, CREATEPAGINGQUEUE, DESTROYPAGINGQUEUE, MAKERESIDENT, EVICT, RESERVE/MAP/FREE/UPDATEGPUVIRTUALADDRESS, SUBMITCOMMAND, CREATEHWQUEUE, DESTROYHWQUEUE, SUBMITCOMMANDTOHWQUEUE, LOCK2, UNLOCK2, WAITFORSYNCOBJECTFROMCPU, WAITFORSYNCOBJECTFROMGPU, SIGNALSYNCOBJECT, SIGNALFENCE, queryvideomemoryinfo, GETDEVICESTATE, MARKDEVICEASERROR, SETQUEUEDLIMIT, OPENRESOURCE, SET/GETALLOCATIONPRIORITY, GETCONTEXTSCHEDULINGPRIORITY, OFFER/RECLAIMALLOCATIONS, QUERYALLOCATIONRESIDENCY, FLUSHHEAPTRANSITIONS, INVALIDATECACHE, QUERYCLOCKCALIBRATION, QUERYRESOURCEINFO, QUERYSTATISTICS, CHANGEVIDEOMEMORYRESERVATION, UPDATEALLOCATIONPROPERTY, ISSYNCOBJECTSIGNALED, ISFEATUREENABLED(_GLOBAL), OPENADAPTER/CLOSEADAPTER (D3DKMTOpenAdapterFromLuid) | Same call, same arguments. The guest's handles are translated to the helper's handles through a table. Each count and size is checked first. |
| **Public, but needs care** | SETCONTEXTSCHEDULINGPRIORITY (realtime needs a privilege: clamp it), CREATENTSHAREDOBJECT, DESTROYNTSHAREDOBJECT, OPENSYNCOBJECT, SIGNALFENCENTSHAREDBYREF (D3DKMTShareObjects plus `DuplicateHandle` between the helpers, all user mode), ESCAPE (D3DKMTEscape is public. A guest UMD's escape carries vendor data. The `VirtualMachineData` flag may be refused from a non-VM process: unknown), QUERYADAPTERINFO and DDIQUERYADAPTERINFO (most query types are public through D3DKMTQueryAdapterInfo. KMTQAITYPE_UMDRIVERPRIVATE reaches the KMD. Paths must be rewritten to HostDriverStore form, and adapter-type bits such as `Paravirtualized` must be set by vslop), CREATEALLOCATION with `existing_sysmem` and SETEXISTINGSYSMEMSTORE/PAGES (D3DKMT takes a user pointer, but the guest gives a list of pages: see b.) | Possible from user mode. Each one needs its own rule. |
| **No user-mode equivalent: synthesize or refuse** | GETINTERNALADAPTERINFO (vslop makes it up: LUIDs, description, device types, `driver_store_copy_mode`), GETDRIVERSTOREFILE, READDRIVERSTOREFILE, GETNEXTHARDLINK (vslop reads the host DriverStore itself, read-only, the paths kept inside it), CREATEPROCESS, DESTROYPROCESS (start and stop a helper), NOTIFYPROCESSFREEZE/THAW, QUERYETWSESSION, LOGEVENT, SETIOSPACEREGION, COMPLETETRANSACTION, SHAREOBJECTWITHHOST (vslop bookkeeping) | vslop's own code, no driver involved. |
| **Kernel-only on the host: vendor-specific** | DDIGETSTANDARDALLOCATIONDRIVERDATA (DxgkDdiGetStandardAllocationDriverData), CREATEALLOCATION of primaries and CDD surfaces, CREATEDEVICE with `cdd_device`, CDDGDICOMMAND, CDDSYNCGPUACCESS, BLT, PRESENTHISTORYTOKEN, SETREDIRECTEDFLIPFENCEVALUE, DDIGETNODEMETADATA (partly public through KMTQAITYPE_NODEMETADATA), FLUSHDEVICE, FLUSHADAPTER, ADAPTERSTOP | No thunk reaches these DDIs. vslop must make an ordinary allocation with private data in the vendor's own format, run the copy itself (as Guesthouse's `gpu-copy` process does), or refuse. This is the part that is "per vendor, per driver version". |
| **Host to guest** | SIGNALGUESTEVENT(PASSIVE), SETGUESTDATA, PROPAGATEPRESENTHISTORYTOKEN, SENDWNFNOTIFICATION | vslop sends them: an event is set when a CPU wait in a helper ends. |

What the Linux driver does not show: the Windows guest may send more than
WSL's Linux guest does (for example the display paths above). Guesthouse's
docs name a per-vendor `surface-data` module for "the private data of a
surface the guest's kernel makes itself". That confirms the last two
rows.

A second problem, also for the "clean" rows: on Hyper-V the KMD knows the
caller is a VM process. Called from a helper, the KMD sees an ordinary
process. If a vendor's guest UMD sends private data in a VM-only form, the
host KMD may reject it, and vslop would have to rewrite it. That is what
Guesthouse reports for NVIDIA (one RTX 5080, driver 621.47; "with another
version it may be refused"). For AMD it reports a working desktop and a 3D
benchmark on an integrated GPU.

## b. Memory

- **IoSpace.** The guest gives a GPA range (`SETIOSPACEREGION`, sized by
  the offer's `mmio_megabytes`). LOCK2 returns `cpu_visible_buffer_offset`
  into it. CREATESYNCOBJECT and CREATEPAGINGQUEUE return a fence-storage
  address in it. The Linux guest maps `mmiospace_base + offset`
  (write-combined unless the allocation is cached). In vslop: D3DKMTLock2
  in the helper gives a pointer in the helper's address space. The fence
  storage pointer from D3DKMTCreateSynchronizationObject2 (monitored fence)
  is also in the helper. `WHvMapGpaRange2(partition, helperProcess, va,
  gpa, size, flags)` takes another process's handle, so vslop can map them
  without a copy. Guesthouse does this ("the VMM shows the guest the
  program's memory"). Whether WHP accepts *every* such pointer (VRAM
  through the BAR, write-combined, read-only fence pages), and whether the
  mapping survives the driver's paging, is exactly what the
  `study/whp-gpu-map` probe measures (there with Vulkan memory, which is the
  same driver memory). That probe settles U3.
- **Guest pages as GPU memory** (existing sysmem). The guest gives a GPADL
  or, if `map_guest_memory` is offered, a PFN list
  (`SETEXISTINGSYSMEMPAGES`). D3DKMT takes one contiguous user pointer
  (`pSystemMem`). If the pages are contiguous in guest-physical memory, that
  pointer is a pointer into section-backed guest RAM mapped in the helper.
  If they are scattered, user mode cannot join 4 KB pieces into one range:
  `MapViewOfFile3` placeholders work in 64 KB granules. AWE would work, but
  needs `SeLockMemoryPrivilege`, which only an administrator can grant, so
  it is out. The fallback is a shadow copy, which is not coherent while the
  GPU writes. How often Windows guests use scattered existing-sysmem
  allocations is unknown (U4). Guesthouse works, so it can be handled
  somehow.
- **Guest RAM in the helpers.** The helpers need guest RAM (for
  existing-sysmem allocations and for copies). vslop must back guest RAM
  with a pagefile-backed section and map views of it into each helper.
  Today vslop uses `VirtualAlloc` (src/vslop.c). Ballooning and
  dirty-page tracking then need another look.

## c. Command submission and sync

- Yes, the guest submits the vendor UMD's command buffers by GPU virtual
  address (WDDM 2.x). The host does no patching. SUBMITCOMMAND carries
  `d3dkmt_submitcommand` plus private data, and D3DKMTSubmitCommand takes
  the same struct. GPU virtual addresses are the guest process's own: the
  guest reserved and mapped them through the same helper, so they are
  valid in that helper's GPU address space. That is why there is one helper
  per guest process (Guesthouse does the same: "Windows gives each process
  one address space on the card"). Hardware queues
  (D3DKMTSubmitCommandToHwQueue) are public too.
- Sync: monitored fences are public (D3DKMTCreateSynchronizationObject2,
  Signal/WaitForSynchronizationObjectFromCpu/Gpu). A CPU wait in the
  guest becomes a wait in the helper with an event. When the event fires,
  vslop sends SIGNALGUESTEVENT. Fences shared between guest processes are
  shared between helpers with NT handles. The guest reads the fence value
  from the fence page mapped into IoSpace. Guesthouse notes that nothing
  tells the host when a fence moves, so its daemon polls under load. That is
  a CPU-cost risk for vslop too.

## d. What makes a Windows guest load GPU-PV

- Hyper-V enlightenments with SynIC (`-hyperv` with `synic`, which vslop
  has. On WHP the hypervisor implements SynIC itself:
  docs/HYPERV_ENLIGHTENMENTS.md).
- A VMBus: an ACPI VMBus device in the DSDT, the channel-management
  protocol (version negotiation, offers, open, GPADLs) and ring buffers.
  vslop has none of this today.
- The two GPU-PV channel offers above, the global one with an MMIO size.
  Plus the 1414:008E PCI device with the config-space fields above, either
  on vslop's own PCI bus or on an emulated Hyper-V VMBus PCI bus (unknown
  which, U1).
- The vendor's driver folder in `C:\Windows\System32\HostDriverStore\FileRepository\<dir>`.
  Without it the card shows error 43 (Guesthouse). Easy-GPU-PV copies the
  same folder, plus some System32 files.
- Checks that the host is real Hyper-V: none found. Guesthouse's own WHP
  VMM boots Windows 11 guests with the card. The Windows guest's needs beyond
  SynIC and VMBus (for example the vPCI protocol, or Hyper-V Video for
  pairing) are known only from what Guesthouse ships.
- Display: Microsoft pairs the VRD with the Hyper-V Video adapter. On a VMM
  without Hyper-V Video, Guesthouse copies frames with its own process and
  its own display driver. vslop would need one of those paths (U5).

## e. Who already does this

- **Guesthouse** (RUXN LLC, github.com/ruxnlabs/guesthouse):
  - On Linux/KVM: a patched QEMU forwards VMBus packets to a Rust daemon
    that plays the host, with back ends for amdgpu, NVIDIA's open kernel
    modules and Intel xe. Release 0.8.0 was reported on 2026-11-25. It is
    now at 0.26.0.
  - On Windows: through HCS (Microsoft's own GPU-P). Since 2026-12-24 (the
    commit "The PC's graphics card for a guest on Guesthouse's own VMM on
    Windows"; NVIDIA followed on 2026-12-25) also on **its own WHP VMM**,
    `guesthouse-vmm.exe`, with option `--gpu-card amd|nvidia`. It works the
    way this study proposes: each message becomes "the call to Windows' own
    graphics kernel that it stands for", in one AppContainer helper process
    for each guest program. It is experimental, off by default and not in
    its app.
  - Licence: GPL-2.0-or-later until 2026-12-21, then the "RUXN Personal Use
    License". The WHP GPU-PV code came after that change, so **vslop must
    not copy it**. Its licence also bars scraping it and training on it.
    This study only cites its public docs as evidence.
- **accel-virt**: a different route, its own virtio device in QEMU, not
  VMBus.
- **Microsoft OpenVMM** (MIT): a VMBus server on WHP, user mode. It shows
  that the WHP primitives work. It has no GPU-PV device that we found.
- **QEMU** `hw/hyperv/vmbus.c` (GPL-2.0-or-later): a VMBus host for KVM. It
  has no GPU-PV.
- VirtualBox and VMware: none found.

## f. Licences, patents and EULAs (not legal advice)

- Reading the GPL-2.0 Linux dxgkrnl to learn the message layout, and
  writing vslop's own C code from that, is how interoperability work is
  normally done. vslop's code must be written fresh: copy no expressions
  of the code, only the facts (numbers, layouts, GUIDs). Copying actual
  code is not allowed: that file is "GPL-2.0" (only), and that licence does
  not combine with GPL-3.0-or-later. QEMU's vmbus.c (GPL-2.0-or-later) and
  OpenVMM (MIT) *may* be reused in vslop under GPL-3.0-or-later, with their
  notices kept. Guesthouse code after 2026-12-21 may not.
- Patents: Microsoft holds patents in this area (for example
  WO2013109451A1, "Para-virtualized high-performance computing and GDI
  acceleration"). The TLFS (SynIC, hypercalls) is under the Microsoft Open
  Specification Promise. VMBus and the GPU-PV protocol are not covered by
  it that we found. The owner should weigh this before any commercial
  distribution.
- The vendor driver package: vslop must never ship it. The guest-setup tool
  copies the user's own installed driver from the host into the user's own
  guest, as Hyper-V GPU-P and Easy-GPU-PV do. Check each vendor's EULA. The
  guest needs its own Windows licence as usual.

## g. Size and risks

Agent-days, rough, for one vendor first (AMD looks easier from Guesthouse's
report). They assume reuse of QEMU's GPL-2.0-or-later VMBus code where it
fits.

| Part | Days |
|---|---|
| VMBus core: ACPI device, channel-management protocol, GPADLs, ring buffers with budgets, WHP hypercall exits, notification ports, triggers, posting messages; KVM's `KVM_EXIT_HYPERV` for tests | 12-18 |
| VMBus PCI bus (only if 1414:008E must arrive that way) | 0-8 |
| GPU-PV device: both channels, about 80 message types, every size and count checked, handle tables, IoSpace allocator | 15-20 |
| D3DKMT bridge: helper starter, an AppContainer helper per guest process, IPC, section-backed guest RAM, `WHvMapGpaRange2`, fences and events, reset handling | 20-30 |
| Vendor shims for kernel-originated surfaces, primaries/CDD and the display copy into vslop's window; per vendor, plus upkeep at each driver release | 10-20 each |
| Guest setup tooling: find the host's driver folder, copy it into the guest disk, version check | 3-5 |
| Tests: parser unit and fuzz tests on Linux, Windows test programs, owner runs on WHP (AMD laptop/desktop, NVIDIA) | 10-15 |
| **Total, first vendor** | **about 70-115** |

Main risks:
1. Vendor private data that only works in the VM-process context, and
   breaks again with each driver release (NVIDIA most of all).
2. Scattered guest pages as GPU memory (U4).
3. WHP refusing, or mapping incoherently, driver memory from another
   process (U3).
4. The size of the attack surface: guest data goes straight into dxgkrnl
   and the vendor KMD. A guest can hang or reset the host GPU. Guesthouse
   tells users to give a card only to guests they trust.
5. CPU cost: fence polling, one process per guest program, 128 KB messages
   through rings.
6. Windows guest behaviour that Linux's dxgkrnl does not show. Only
   experiments reveal it.

## Blocking unknowns and how to settle them on Windows

- **U1. How the Windows VRD is enumerated.** On the owner's Windows 11 Pro
  PC, make a Hyper-V VM with GPU-P (`Add-VMGpuPartitionAdapter -VMName X`
  after `Get-VMHostPartitionableGpu`). In the guest, run
  `pnputil /enum-devices /class Display /ids /drivers` and
  `Get-PnpDevice -PresentOnly | Where-Object InstanceId -like '*1414*' | Format-List InstanceId,HardwareID,CompatibleID`,
  and send the output. It shows whether the device is `PCI\VEN_1414&DEV_008E`
  on the VMBus PCI bus, or a `VMBUS\{...}` device, and which INF binds it.
- **U2. Which WHP primitives this Windows has.** This needs a small probe
  (not written yet): `WHvGetCapability` for the extended VM exits
  (`HypercallExit`, `UnknownSynicConnection`), and whether
  `WHvPostVirtualProcessorSynicMessage`, `WHvCreateNotificationPort`,
  `WHvCreateTrigger` and `WHvMapGpaRange2` are exported. Run it on both
  PCs.
- **U3. Mapping driver memory into the guest.** The existing
  `build\whp_gpu_map.exe` from `study/whp-gpu-map`, later, with the heavy
  testing the owner planned. Use `-pressure 0` first. It tests the same
  driver memory through Vulkan. A D3DKMT-only variant (Lock2 of an
  allocation in a second process, mapped with `WHvMapGpaRange2`) would
  answer it exactly.
- **U4. How Windows guests use existing-sysmem allocations.** Needs a
  logging GPU-PV device (the first milestone of the work), or a trace on
  Hyper-V. It cannot be settled before.
- **U5. The display path** without Hyper-V Video: whether Windows pairs the
  VRD with vslop's own display adapter. It can only be settled with a
  working device.

Suggested order if the owner goes ahead: U1 and U2 (an hour of the
owner's time), then the VMBus core (which also enables other Hyper-V
devices later), then a GPU-PV device that only logs messages, then the
bridge for AMD.

## Sources (all read 2026-12-28)

- Microsoft, GPU paravirtualization (WDDM):
  https://learn.microsoft.com/en-us/windows-hardware/drivers/display/gpu-paravirtualization
- Microsoft, Hypervisor Top-Level Functional Specification (Open
  Specification Promise): https://learn.microsoft.com/en-us/virtualization/hyper-v-on-windows/tlfs/tlfs
- Microsoft, Troubleshoot Hyper-V GPU assignment and partitioning:
  https://learn.microsoft.com/en-us/troubleshoot/windows-server/virtualization/troubleshoot-hyper-v-gpu-assignment-partitioning-passthrough-issues
- Linux guest driver, GPL-2.0, microsoft/WSL2-Linux-Kernel branch
  linux-msft-wsl-6.6.y: https://raw.githubusercontent.com/microsoft/WSL2-Linux-Kernel/linux-msft-wsl-6.6.y/drivers/hv/dxgkrnl/dxgvmbus.h ,
  `.../dxgkrnl/dxgmodule.c`, `.../dxgkrnl/dxgvmbus.c`, `.../dxgkrnl/dxgkrnl.h`,
  https://raw.githubusercontent.com/microsoft/WSL2-Linux-Kernel/linux-msft-wsl-6.6.y/include/uapi/misc/d3dkmthk.h ,
  https://raw.githubusercontent.com/microsoft/WSL2-Linux-Kernel/linux-msft-wsl-6.6.y/include/linux/hyperv.h
- WHP declarations, mingw-w64 master:
  https://raw.githubusercontent.com/mingw-w64/mingw-w64/master/mingw-w64-headers/include/winhvplatform.h ,
  https://raw.githubusercontent.com/mingw-w64/mingw-w64/master/mingw-w64-headers/include/winhvplatformdefs.h
- OpenVMM (MIT), VMBus on WHP:
  https://raw.githubusercontent.com/microsoft/openvmm/main/vmm_core/virt_whp/src/synic.rs ,
  https://raw.githubusercontent.com/microsoft/openvmm/main/vmm_core/virt_whp/src/hypercalls.rs
- QEMU VMBus host (GPL-2.0-or-later): https://gitlab.com/qemu-project/qemu/-/raw/master/hw/hyperv/vmbus.c
- Guesthouse: https://github.com/ruxnlabs/guesthouse ,
  https://raw.githubusercontent.com/ruxnlabs/guesthouse/main/ARCHITECTURE.md ,
  https://raw.githubusercontent.com/ruxnlabs/guesthouse/main/docs/windows-host.md
  (sections "Guesthouse's own VMM" and "The PC's graphics card"),
  https://ruxn.com/guesthouse/ , commit history through
  https://api.github.com/repos/ruxnlabs/guesthouse/commits?path=windows/gpupv
  and `?path=LICENSE`
- Guesthouse 0.8.0 write-up: https://wpnews.pro/news/i-got-hyper-v-s-gpu-pv-working-on-kvm-guesthouse-open-source
- accel-virt: https://github.com/SnowBankSDK/accel-virt
- Easy-GPU-PV: https://github.com/grrminator/Easy-GPU-PV
- Patent example: https://patents.google.com/patent/WO2013109451A1
