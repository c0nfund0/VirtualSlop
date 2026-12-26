# Q35 / PCI Express: a study (0.7.0)

The 0.7.0 roadmap item: "Investigate the Q35/PCIe chipset for future
passthrough and hot-plug". This study changes no code. It describes the
machine vslop builds today, what a Q35-style machine would add, and what
each addition would cost. It ends with a recommendation.

**Short answer:** do not build Q35 for 0.8 or 1.0. Nothing on the 1.0 list
needs it. Windows 11 and Linux run on today's machine with UEFI, Secure Boot
and the TPM. Two items are worth keeping: a small fix for 64-bit BARs that
the firmware places outside the PCI window (see "A problem found on the
way"), and a WHP device-assignment experiment if passthrough is ever wanted.
Passthrough on KVM (VFIO) is the cheaper route, and it does not need Q35.

## 1. Today's machine

Read from `src/` at the 0.6.0 merge (5821218).

**PCI bus** (`src/dev/dev_pci.c`, `dev_pci.h`):
- Configuration mechanism #1 only (ports CF8h/CFCh-CFFh; CF9h is the reset
  register). `pci_find()` answers bus 0 only. Any other bus reads all ones.
- At most 32 functions (`pci_fns[32]`). Each has 256 bytes of configuration
  space and a per-byte write mask. There are no type-1 (bridge) headers, and
  `pci_bios_place()` handles type-0 headers only.
- Chipset identity is i440FX/PIIX3/PIIX4, as in QEMU's `pc` machine:
  00.0 8086:1237 host bridge, 01.0 8086:7000 ISA bridge (PIRQ routing at
  60h-63h), 01.1 8086:7010 IDE, 01.3 8086:7113 power management (PMBA at
  40h, `src/dev/dev_pm.c`).
- Devices: VGA or virtio-vga 02.0, AHCI 03.0 (8086:2922, already the ICH9
  AHCI ID), the network card 04.0 (virtio-net or e1000e, later cards in the
  following slots), xHCI 05.0, virtio-serial 06.0, virtio-blk 07.0,
  virtio-fs 08h-0Fh, NVMe 10.0, virtio-input 10.0/11.0, virtio-rng 18.0,
  HD Audio 1B.0.

**Interrupts:**
- INTx: pin p of slot s goes to PIRQ (s + p - 1) & 3, then to I/O APIC
  input 16-19. The PIIX registers can also route it to a PIC IRQ. The DSDT's
  `_PRT` says the same thing for slots 1-31. With `-noapic`, the built-in
  BIOS routes PIRQ A-D to IRQ 10/11 and writes a `$PIR` table.
- **MSI and MSI-X already exist.** `pci_add_msi()` provides one vector with
  a 64-bit address, used by AHCI, xHCI, HDA and e1000e.
  `pci_add_msix()` provides up to `PCI_MSIX_MAX` = 8 vectors, with the
  table and the PBA in a memory BAR, per-vector masks and a function mask.
  It is used by NVMe and every virtio device. Both sit in the first 256
  bytes of configuration space, so neither needs PCIe or ECAM.
- Delivery uses `hv_msi()`. On WHP that is `WHvRequestInterrupt` with the
  type, destination mode, trigger mode, the 8-bit xAPIC destination and the
  vector taken from the message (`src/vslop.c`). On KVM it is one
  `KVM_SIGNAL_MSI` ioctl per message (`src/vslop_kvm.c`). The I/O APIC's
  pins become KVM GSIs routed as MSIs (`KVM_SET_GSI_ROUTING`), so KVM
  reports EOIs for level-triggered inputs. Nothing uses irqfd. Every device
  is emulated in the vslop process and raises its interrupt from the vCPU
  thread, so an eventfd would add a step and save nothing. irqfd becomes
  useful only when something outside vslop raises interrupts, such as a
  VFIO device.

**ACPI** (`src/dev/dev_acpi.c`): RSDP, RSDT/XSDT, MADT, FADT (PIIX4-style
PM1, PM timer and GPE0 blocks; reset register CF9h), FACS, DSDT, and TPM2
with `-tpm`.
- `\_SB.PCI0` is `PNP0A03`. It is a conventional PCI host bridge: no
  `PNP0A08`, no `_OSC`.
- Its `_CRS` gives bus numbers 0-FFh, I/O on both sides of CF8h, the VGA
  window, and **one 32-bit memory window**: from 2 GB (3 GB with more RAM)
  up to FEBFFFFFh. There is no window above 4 GB.
- There is no MCFG table, and there are no hot-plug methods (`_EJ0`, a GPE
  handler).

**Firmware:**
- The built-in BIOS places every BAR itself: memory from E0000000h, I/O
  from D000h. It cannot enumerate a bridge. It writes an MP table and
  `$PIR`.
- OVMF gets vslop's ACPI tables through fw_cfg (`etc/acpi/tables`,
  `etc/table-loader`) along with the e820 map, SMBIOS and the TPM files. It
  sees host bridge 8086:1237 and takes its i440FX path.
- vslop's own OVMF (`tools/build_ovmf.sh`) is built with
  `SECURE_BOOT_ENABLE=TRUE SMM_REQUIRE=FALSE TPM2_ENABLE=TRUE`. With Ubuntu's
  package, docs/USAGE.md says to use `OVMF_CODE_4M.fd`, not `.secboot`,
  because `.secboot` needs SMM, which vslop and WHP do not have.

**Hot-plug today:** disk hot-plug (0.6) is **native SATA hot-plug on
AHCI**, not ACPI:
- free ports are marked hot-plug capable (PxCMD.HPCP);
- an attach or detach raises PxIS.PCS/PRCS through PxSERR.DIAG.X/N
  (`ahci_hotplug()`, `src/dev/dev_ahci.c`).

The guest's AHCI driver does the rest (Linux `ahci`, Windows `storahci`).
No PCI device is ever added or removed while the machine runs.

**Snapshots:** the `PCI0` section (`snap_save_pci()`) holds, per function,
the slot, the function number, the 256 configuration bytes and the INTx
level. It is checked at load by position, slot and vendor/device ID.

## 2. A problem found on the way: 64-bit BARs outside the window

`build/test-linux-boot-uefi.log` (`tests/test_linux_boot.sh` with Ubuntu's
OVMF, Alpine 6.6 kernel, run on 2026-12-20) shows:

    pci_bus 0000:00: root bus resource [mem 0x80000000-0xfebfffff window]
    pci 0000:00:02.0: BAR 4 [mem 0x800008000-0x80000bfff 64bit]: can't claim; no compatible bridge window
    pci 0000:00:06.0: BAR 0 [mem 0x800004000-0x800007fff 64bit]: can't claim; no compatible bridge window
    pci 0000:00:18.0: BAR 0 [mem 0x800000000-0x800003fff 64bit]: can't claim; no compatible bridge window
    pci 0000:00:02.0: BAR 4 [mem 0x81004000-0x81007fff 64bit]: assigned

OVMF has a 64-bit aperture: 32 GB by default (`PcdPciMmio64Size`). On
i440FX too, it puts 64-bit BARs there (here at 32 GB). vslop's `_CRS` does
not declare that aperture, so Linux finds the virtio BARs outside every
window and moves them below 4 GB. It works, but only because the OS repairs
it. A guest that does not, or that the firmware's GOP still points at, would
break. Windows has not been checked; a rebalance in Device Manager, or a
code 12, would be the sign.

Two fixes. Neither needs Q35:
- **Turn the aperture off:** give OVMF the fw_cfg file
  `opt/ovmf/X-PciMmio64Mb` with "0". OVMF's `PlatformGetFirstNonAddress()`
  in `MemDetect.c` reads it, and 0 disables the 64-bit aperture, so every
  BAR lands in the 32-bit window that `_CRS` already declares. vslop's BARs
  total a few tens of MB, and the window is at least 1 GB. This takes one
  `fwcfg_file()` line. It is the right fix for 0.8 after a Windows check.
- **Declare the aperture** with a QWordMemory in `_CRS`. vslop would then
  have to predict OVMF's base. That base is the RAM top aligned up, or, in
  newer OVMF, a "dynamic" window at the top of the physical address space.
  The prediction is fragile. QEMU avoids it by building its ACPI tables
  after the firmware has placed the BARs. Only worth doing when a device
  needs gigabytes of BAR, such as a passed-through GPU or a large virtio-gpu
  host-memory window.

## 3. What Q35 would add, part by part

### 3.1 ECAM (MMCONFIG) and the MCFG table
**What it is:**
- PCIe's enhanced configuration access maps each function's 4 KB
  configuration space into memory at base + (bus << 20 | dev << 15 |
  fn << 12) (PCI Express Base spec, "Enhanced Configuration Access
  Mechanism").
- The ACPI MCFG table (PCI Firmware spec 3.x, section 4.1.2) gives the OS
  the base and bus range.
- Linux also wants the region reserved, either in the e820 map or as a
  `PNP0C02` motherboard resource. Otherwise it ignores MMCONFIG.
- On Q35, the MCH register PCIEXBAR (60h/64h) sets the base. OVMF programs
  it to `PcdPciExpressBaseAddress`, which is E0000000h in
  `OvmfPkgX64.dsc`, with a 256 MB (256-bus) size. QEMU's own default before
  the firmware runs is B0000000h.

**What it gives vslop:**
- 4 KB configuration space, needed for PCIe extended capabilities: AER,
  ACS, SR-IOV, ATS, resizable BAR. None of vslop's emulated devices has or
  needs one.
- An OS needs ECAM before it takes native PCIe control (below).
- It does **not** give MSI-X, which vslop already has.

**Cost:**
- an MMIO region (`bus_add_mmio()`) that decodes bus/dev/fn/offset and
  reuses `pci_in`/`pci_out`'s logic;
- `cfg[4096]` and `wmask[4096]` per function, or a separate extended block
  so the 32 existing functions do not grow 16 times;
- an MCFG writer;
- a `PNP0C02` reservation.

Roughly 200-300 lines with tests.

**ECAM without Q35 is possible but awkward.** OVMF's i440FX path does not
know about ECAM, and its 32-bit BAR window runs from the RAM top to
FC000000h. The window would have to sit in FC000000h-FEBFFFFFh, which is
enough for 16-32 buses, and `_CRS` would have to end below it. Windows'
handling of an MCFG on a PIIX host bridge is unverified. With no device
needing extended configuration space, this has no value on its own.

**Speed:** a configuration access through CF8h/CFCh costs two I/O exits.
Through ECAM it costs one MMIO exit. Drivers touch configuration space
mostly at boot, so this is not a reason to do it.

### 3.2 The MCH and ICH9 (LPC, SATA, power management)
A machine OVMF treats as Q35 must look like one:
- **00.0 MCH, 8086:29C0** (`INTEL_Q35_MCH_DEVICE_ID`, OVMF's
  `Q35MchIch9.h`). It needs these registers: PCIEXBAR (60h), PAM (90h-96h;
  i440FX's are at 59h), TOLUD (B0h), and for SMM, SMRAM (9Dh), ESMRAMC (9Eh)
  and TSEGMB (ACh). OVMF reads the host bridge ID in `PlatformPei`
  (`PlatformInfoHob->HostBridgeDevId`) and takes the Q35 path for 29C0h.
- **1F.0 ICH9 LPC, 8086:2918**, replacing PIIX3 01.0 and PIIX4 01.3:
  - PMBASE (40h) and ACPI_CNTL (44h) replace PIIX4's PMBA/80h;
  - PM1, the PM timer, GPE0 at PMBASE+20h and SMI_EN at PMBASE+30h have
    their own layout, so `dev_pm.c` needs an ICH9 variant and the FADT
    changes with it;
  - PIRQ A-D (60h-63h) and E-H (68h-6Bh): eight lines, I/O APIC inputs
    16-23;
  - RCBA (F0h) and the APM ports B2h/B3h, which are only needed for SMM.
- **1F.2 SATA:** vslop's AHCI is already 8086:2922 (ICH9 AHCI). It only
  moves from 03.0 to 1F.2 (QEMU puts it there).
- **No IDE.** ICH9 has no PIIX IDE. The `-hda`/`-cdrom` IDE path would map
  to AHCI ports, as `-profile secure` and UEFI guests already do.
- **The built-in BIOS:**
  - it would need ICH9 PIRQ routing and an E-H-aware `$PIR`/MP table;
  - its BAR placement must avoid the ECAM window, which today overlaps its
    E0000000h start;
  - its INT 13h disk paths would have to drop IDE.

  Simpler: `-machine q35` requires `-bios` (UEFI), the way `-profile secure`
  does today. DOS and FreeDOS guests stay on the default machine.

Roughly 600-900 lines plus tests. Most of it is a second PM/LPC device and
the ACPI that matches it.

### 3.3 PCIe root ports and a multi-bus PCI tree
QEMU's `docs/pcie.txt` puts only integrated endpoints, root ports and
bridges on the root complex. Hot-pluggable PCIe devices go behind
**root ports**: one device per port, each port its own bus, and "the PCI
Express root buses ... do not support hot-plug". vslop would need:
- **multi-bus support:** a bus number per `PciFn`, `pci_find()` walking the
  bridges' secondary/subordinate bus numbers, and more than 32 functions;
- **type-1 headers** (8086:29C9 or QEMU's 1B36:000C root port) with bridge
  windows (I/O, memory, prefetchable), each with a PCIe capability (port
  type, link, slot capabilities). The windows only matter to the firmware
  and the OS. vslop decodes BARs where they are, so it does not need to
  route through them;
- **firmware:** OVMF enumerates bridges and assigns bus numbers by itself.
  The built-in BIOS would need real enumeration, another reason to keep Q35
  UEFI-only;
- **ACPI:** `PNP0A08` with `_CID PNP0A03`, `_OSC`, and a `_PRT` per root
  port (or the OS's standard swizzle).

Roughly 500-800 lines. This is the largest structural change, and every
device module's slot handling is touched.

### 3.4 Native PCIe hot-plug compared with what vslop does
**Native PCIe hot-plug:**
- the root port's Slot Capabilities/Control/Status registers (presence
  detect, attention button, power controller, data-link-layer state);
- a port interrupt (MSI) on each change;
- `_OSC` granting the OS PCIe native hot-plug control.

**What it needs from the rest:**
- Linux's `pciehp` only asks for `_OSC` control when it can use extended
  configuration space ("OS requires [ExtendedConfig ASPM ClockPM ... MSI]"
  in `pci_root.c`), so ECAM (3.1) and root ports (3.3) come first.
- Windows needs the same, and `pci.sys` then supports surprise removal and
  orderly ejection.

**Alternatives:**
- **ACPI PCI hot-plug on bus 0**, the scheme QEMU's `pc` machine uses
  (`acpi-pci-hotplug`): a GPE, a few I/O registers and `_EJ0`/`_STA`/`Notify`
  per slot in the DSDT. Windows and Linux both support it. It needs neither
  Q35 nor ECAM. QEMU 6.1 also made ACPI hot-plug the q35 default (from its
  changelog, not re-checked here), so native PCIe hot-plug is not required
  even there.
- **What vslop already does:** device-level hot-plug inside a controller.
  SATA through AHCI works today. NVMe namespaces and USB devices on xHCI
  are the same kind. It needs no PCI change at all.

**What PCI hot-plug would buy:** adding a NIC, an NVMe controller or a
virtio-blk disk to a running VM. Disks are covered by AHCI hot-plug, and
VirtualBox only offers hot-plug for SATA disks and USB anyway. If a NIC or
NVMe hot-add is ever wanted, ACPI hot-plug on bus 0 is the cheaper path:
roughly 300-400 lines, no new chipset.

### 3.5 MSI/MSI-X
Already present (section 1). Changes Q35 would bring:
- root ports need their own MSI for hot-plug and PME events;
- `PCI_MSIX_MAX` (8) may need raising for multi-queue virtio-net or NVMe
  with many CPUs;
- x2APIC destinations above 255 would need the 32-bit `Destination` that
  `WHV_INTERRUPT_CONTROL` has, and remappable formats. That is an x2APIC
  topic, not Q35.

For passthrough, interrupts work differently:
- WHP: the VMM calls `WHvMapVpciDeviceInterrupt` and writes the returned
  MSI address/data into the real device.
- KVM: VFIO signals an eventfd, and KVM_IRQFD with an MSI route
  (`KVM_IRQ_ROUTING_MSI`) injects it without going through vslop.

### 3.6 PCI space above 4 GB
Section 2 covers it. Q35 changes nothing here: the 64-bit window is a
property of `_CRS` and OVMF's aperture, on either chipset. A large BAR,
such as a GPU or a virtio-gpu host-visible memory window, needs the
QWordMemory window with a base that vslop and OVMF agree on. One way is to
fix it through `opt/ovmf/X-PciMmio64Mb` together with an address-width
choice. Another is to build `_CRS` after the firmware (QEMU's way).

### 3.7 SMM and Secure Boot
**What OVMF requires:** an `SMM_REQUIRE=TRUE` OVMF refuses anything but
Q35. `PlatformPei`'s `Q35BoardVerification()` halts with "no TSEG (SMRAM) on
host bridge DID=...; only DID=29C0 (Q35) is supported". SMM needs:
- TSEG in the MCH;
- SMRAM open/close/lock;
- SMI through APM port B2h;
- on SMP, QEMU's SMI broadcast negotiated over fw_cfg;
- from the hypervisor, a separate SMM address space and SMI injection.

**Per hypervisor:**
- **KVM** has all of this (`KVM_CAP_X86_SMM`, `KVM_SMI`, memory slots in
  address space 1). vslop's KVM snapshot code already carries the SMI event
  fields.
- **WHP** has no SMI interrupt type: `WHV_INTERRUPT_TYPE` stops at Fixed,
  LowestPriority, NMI, INIT, SIPI and LocalInt1. Its function list has no
  SMRAM or SMM address-space control. `tools/build_ovmf.sh` already records
  that WHP has no SMM.

**What SMM changes:** it keeps the UEFI variable store out of the guest
OS's reach. Without SMM:
- Secure Boot verifies boot loaders and kernels, as vslop's tests show on
  KVM and WHP;
- but code running in the guest kernel can write the flash directly and
  change db/dbx or the PK.

That is a weaker guarantee, and it should be stated as such in the docs,
but Windows 11 does not check for SMM.

**Verdict:** SMM is KVM-only, and Windows, the main host, would never get
it. Q35 for SMM is not worth it before a Linux release, and even then only
as a KVM option.

## 4. Firmware

- **OVMF:** OvmfPkgX64 handles both chipsets by host bridge ID, so the same
  `OVMF_CODE.fd` boots either machine. With 29C0h it programs PCIEXBAR to
  E0000000h, the PAM registers at 90h, the ICH9 PMBASE and ACPI_CNTL, and
  reads TOLUD semantics from the memory map. vslop must decode these and
  keep its ACPI tables consistent with them:
  - FADT PM blocks at the PMBASE OVMF chose: OVMF uses
    `PcdAcpiPmBaseAddress`, as it already does for PIIX4;
  - MCFG at E0000000h;
  - `_CRS` 32-bit window ending below E0000000h.
- **The built-in BIOS:** it would need bridge enumeration, ICH9 PIRQ E-H,
  an MCFG-aware BAR placement and no IDE. Keep Q35 UEFI-only instead
  (3.2).

## 5. Guests

**Windows 11:**
- needs UEFI, Secure Boot capability and TPM 2.0. vslop provides all three
  on i440FX today, and the owner has installed and run it on WHP;
- does not require PCIe, ECAM or SMM; Hyper-V Generation 2 VMs have no
  emulated PCI bus at all;
- with Q35, `pci.sys` would use MCFG and native PCIe services. Nothing
  vslop offers would change.

**Linux:**
- no requirement either way;
- with Q35 it uses MMCONFIG, `pciehp` and AER, and boots the same.

**vslop features, current and planned:**

| Feature | Needs Q35? |
|---|---|
| Disk hot-plug (0.6) | No: AHCI |
| NVMe, virtio, xHCI, HDA, e1000e | No: work on bus 0 with MSI/MSI-X |
| Secure Boot + TPM (Windows 11) | No |
| SMM-protected variable store | Yes, and KVM only |
| PCI passthrough, KVM (VFIO) | No for a conventional view; root ports advisable for PCIe GPUs |
| PCI passthrough, WHP (VPCI) | No (see below), but admin and an assignable device |
| NIC/NVMe hot-add | No: ACPI hot-plug on bus 0 is enough |
| Large BARs (GPU, virtio-gpu host memory) | No: a 64-bit `_CRS` window |

No 0.8.0 or 1.0.0 item needs Q35. "PCI and GPU passthrough" sits in "After
1.0", marked "to be researched: what WHP allows".

### Passthrough on WHP
WinHvPlatform has a device-assignment API, available since Windows 10 20H2
(x64):
- **Allocate the resource:** `WHvAllocateVpciResource`, with a NULL
  provider and a `WHV_SRIOV_RESOURCE_DESCRIPTOR` (the PnP instance ID of
  the physical function, a VF LUID and index). It covers "an SR-IOV virtual
  function, a discretely assignable physical function, or a virtual device
  that is not backed by any physical resources".
- **Create the device:** `WHvCreateVpciDevice`, with the
  `PhysicallyBacked` flag, programs the IOMMU so the device's DMA reaches
  the partition's memory.
- **Configuration space:** `WHvReadVpciDeviceRegister` and
  `WHvWriteVpciDeviceRegister` read and write the device's configuration
  space and BARs. "Access to certain registers may be filtered by the
  underlying virtual PCI stack".
- **BARs:** `WHvMapVpciDeviceMmioRanges` maps the BARs into the guest.
- **Interrupts:** `WHvMapVpciDeviceInterrupt` returns the MSI address/data
  to program.
- **Notifications** cover MMIO remapping and surprise removal.

From this API the VMM presents the device itself: it reads the real
configuration space through the API and shows it on its own emulated bus.
A device on vslop's bus 0 would therefore work for a conventional-PCI
view. A PCIe device's extended capabilities would want ECAM.

**Not documented:**
- whether this works on client Windows (Hyper-V's Discrete Device
  Assignment is supported on Windows Server only);
- how a device is taken from the host first (DDA uses
  `Dismount-VMHostAssignableDevice`);
- whether administrator rights are needed. They almost certainly are:
  taking a device from the host always needs them.

**Driverless rule:** the API uses only Windows' own virtual PCI stack, so
it does not break the owner's driverless rule. It would make vslop
need elevation for that one feature.

**The cheap next step:** a 100-line test program on the owner's Windows 11
machine that calls `WHvAllocateVpciResource` for a spare NIC or USB
controller and reports the HRESULT. It answers "does WHP allow it on
client Windows" before any design.

### Passthrough on KVM
VFIO (`vfio-pci`, in the mainline kernel, no out-of-tree driver) needs an
IOMMU, the device bound to `vfio-pci`, and access to `/dev/vfio/N`.
- **Setup:** root, or a udev rule. vslop maps the BARs, relays
  configuration space with some fields virtualized, and connects the
  device's MSI/MSI-X to KVM through irqfd.
- **Chipset:** QEMU does this on `pc` too. GPUs and their drivers expect a
  PCIe topology, which is where root ports (3.3) and ECAM (3.1) come in.

## 6. Effort, compatibility, snapshots, tests

**Steps, each usable on its own:**

| # | Step | Size | Gives |
|---|---|---|---|
| 0 | `opt/ovmf/X-PciMmio64Mb` = 0 (section 2) | 1 line + a test | BARs inside `_CRS` |
| 1 | Multi-bus `dev_pci` (bus field, type-1 headers, >32 functions) | 300-400 lines | the base for everything below |
| 2 | ECAM + MCFG + `PNP0C02` reservation, 4 KB config space | 200-300 lines | extended config space |
| 3 | `-machine q35`: MCH 29C0h, ICH9 LPC/PM, AHCI at 1F.2, FADT/DSDT for ICH9, PIRQ E-H; UEFI only | 600-900 lines | OVMF's Q35 path |
| 4 | PCIe root ports (PCIe capability, slot registers, `_OSC`) | 400-500 lines | PCIe topology |
| 5 | Native PCIe hot-plug on the root ports | 300-400 lines | NIC/NVMe hot-add |
| 6 | SMM (KVM only): TSEG, SMRAM, APM SMI, SMI broadcast | 800+ lines | SMM-protected Secure Boot |
| alt | ACPI PCI hot-plug on bus 0, instead of 4-5 | 300-400 lines | NIC/NVMe hot-add, no Q35 |

All of it together is a release's worth of work. Each step must be tested on
both platforms and with Windows' and Linux's drivers.

**Compatibility plan:**
- The default stays today's machine.
- `-machine q35` is an option, with the vm.cfg key `machine = q35`. Per
  docs/VM_FORMAT.md, keys are added, never renamed.
- Every existing vm.cfg means `pc`.
- A VM does not change chipset silently. The guest's OS would see new
  hardware, and Windows may need its drivers reinstalled or a repair, so
  the manager would offer it only for new VMs.

**Snapshots:**
- A Q35 machine's PCI state goes in a new section tag (`PCI1`: bus number
  and 4 KB per function), plus new sections for the MCH and ICH9
  registers.
- `PCI0` stays readable for `pc`, as the "Stable since 0.4" rules require.
- A Q35 snapshot loaded into a `pc` machine is already refused by the
  vendor/device check on 00.0 (1237h vs 29C0h), with today's message about
  starting with the same options.
- SMM would add the SMRAM contents and the vCPUs' SMM state. KVM's
  `smi.smm` fields are already saved.

**Tests:**
- unit tests in the style of `tests/test_*.c` for ECAM decode (bounds:
  bus/dev/fn/offset past the end must read all ones), type-1 bus routing,
  MCFG and FADT layout (`test_fw_tables`);
- Linux boots on KVM under OVMF with `-machine q35`, checking `lspci -vv`,
  MMCONFIG accepted, `pciehp` bound, a hot-add/remove cycle;
- a fuzz target for the ECAM MMIO handler, since configuration space is
  guest-controlled input;
- the owner's WHP run of Windows 11 on `-machine q35`.

## 7. Recommendation

1. **0.8:** step 0 only, the 64-bit aperture fix. It is a real
   inconsistency today and costs one line plus a Windows check (Device
   Manager: no rebalanced or code-12 devices).
2. **1.0:** nothing. No 1.0 feature needs Q35, and a new chipset during the
   stability releases is a risk with no user-visible gain.
3. **After 1.0, if passthrough is wanted:**
   - first the WHP VPCI test program (section 5): it decides whether
     passthrough on Windows is possible at all on client SKUs;
   - then on Linux, VFIO on today's bus 0;
   - steps 1-4 only when a PCIe device (a GPU) needs them.
4. **Hot-add of NICs or NVMe:** if wanted, the ACPI hot-plug on bus 0
   (the "alt" row), not Q35.
5. **Never on WHP:** SMM. The hypervisor API does not offer it.

## Sources

- Intel, *Intel 3 Series Express Chipset Family Datasheet* (82Q35 MCH:
  PCIEXBAR, PAM, SMRAM, ESMRAMC, TSEG) and *Intel I/O Controller Hub 9
  (ICH9) Family Datasheet* (LPC: PMBASE, ACPI_CNTL, PIRQx_ROUT, RCBA;
  ACPI I/O registers).
- PCI-SIG, *PCI Firmware Specification* 3.x (MCFG, `_OSC` for PCI Express),
  and *PCI Express Base Specification* (ECAM; Slot Capabilities/Control/
  Status for native hot-plug).
- UEFI Forum, *ACPI Specification* 6.x (`PNP0A08`, `_OSC`, `_CRS` address
  space descriptors, `_EJ0`, GPE).
- QEMU, `docs/pcie.txt`
  (https://github.com/qemu/qemu/blob/master/docs/pcie.txt): root ports, no
  hot-plug on the root bus, "PCI Express features exist only when using
  the 'q35' machine type on x86"; QEMU's `hw/pci-host/q35.c` and
  `hw/isa/lpc_ich9.c`.
- EDK2 OVMF:
  - `OvmfPkg/PlatformPei/Platform.c` (`Q35BoardVerification`, host bridge
    ID);
  - `OvmfPkg/Library/PlatformInitLib/Platform.c` (`PciExBarInitialization`,
    "only support the 256MB size");
  - `OvmfPkg/Library/PlatformInitLib/MemDetect.c`
    (`opt/ovmf/X-PciMmio64Mb`, the dynamic MMIO window);
  - `OvmfPkg/Include/IndustryStandard/Q35MchIch9.h` (29C0h, register
    offsets);
  - `OvmfPkg/OvmfPkgX64.dsc` (`PcdPciExpressBaseAddress`,
    `PcdPciMmio64Size`);
  - all at https://github.com/tianocore/edk2.
- Microsoft, Windows Hypervisor Platform API
  (https://learn.microsoft.com/en-us/virtualization/api/hypervisor-platform/hypervisor-platform):
  `WHvRequestInterrupt`, `WHvAllocateVpciResource`, `WHvCreateVpciDevice`,
  `WHvReadVpciDeviceRegister`, `WHvMapVpciDeviceInterrupt`, the VPCI data
  types (`funcs/whvvpcidatatypes`).
- Linux KVM API (https://docs.kernel.org/virt/kvm/api.html):
  `KVM_SIGNAL_MSI`, `KVM_IRQFD`, `KVM_SET_GSI_ROUTING`,
  `KVM_IRQ_ROUTING_MSI`, `KVM_CAP_X86_SMM`.
- vslop: `src/dev/dev_pci.c`, `dev_acpi.c`, `dev_pm.c`, `dev_ahci.c`,
  `dev_fwcfg.c`, `src/vslop.c`, `src/vslop_kvm.c`, `tools/build_ovmf.sh`,
  `build/test-linux-boot-uefi.log` (`tests/test_linux_boot.sh`).

What was not verified here:
- Windows' behaviour with today's out-of-window BARs;
- VPCI on client Windows;
- Windows with an MCFG on a PIIX host bridge;
- QEMU's q35 hot-plug default (ACPI since 6.1);
- the exact Linux `_OSC` message text, quoted from memory of
  `drivers/acpi/pci_root.c`.
