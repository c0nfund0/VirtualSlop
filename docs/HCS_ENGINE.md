# The HCS engine (`engine = hcs`)

On Windows, vslop.exe can hand a VM to Hyper-V instead of running it on its
own machine. The VM is created and run by Windows' Host Compute Service
(HCS, `computecore.dll`), and vslop shows its screen in a window. The
reason for this mode is the GPU: with `gpu = partition` the guest gets a
partition of the host's GPUs (Hyper-V's GPU-P, the same mechanism WSL2
uses), and runs the host vendor's own driver (NVIDIA, AMD, Intel). vslop
writes no GPU driver of its own.

The default stays the native engine (vslop's own machine on the Windows
Hypervisor Platform, or KVM on Linux). This mode is a first increment:
one Windows guest, one disk, the screen, keyboard and mouse, the GPU
partition, shutdown and power off.

## Requirements

- Windows 11 (or Windows Server 2022 and later) with the **Hyper-V** or
  **Virtual Machine Platform** feature turned on. HCS and its management
  service come with them; no other software is needed.
- vslop.exe **run as administrator**: HCS accepts only administrators.
  Without elevation vslop refuses at start with that reason. (Running the
  engine for a normal user through a service is a later step.)
- For the window: the VM worker's **TLS certificate** in the computer's
  certificate store (below). vslop checks it at every start that shows a
  window and says how to add it; it never adds it by itself.
- For `gpu = partition`: a host GPU whose driver supports GPU partitioning
  (as WSL2 needs), and **the host's driver files copied into the guest**
  once (below).
- The guest: Windows 10/11 (UEFI). A guest that has run under vslop's
  native engine needs the steps under "Preparing the guest".

## Using it

In the VM's `vm.cfg`:

    engine = hcs
    gpu = partition

or on the command line, in an elevated prompt:

    vslop -config "C:\VMs\Win11\vm.cfg" -engine hcs -gpu partition

| Option | Values | |
| --- | --- | --- |
| `-engine` | `native` (default; also `whp` on Windows, `kvm` on Linux), `hcs` | `hcs` only in vslop.exe |
| `-gpu` | `none` (default), `partition` | `partition` only with `-engine hcs` |
| `-hcs-cert` | `check`, `create`, `remove` | vslop.exe; create/remove elevated |

The Linux build refuses `-engine hcs` and `-gpu partition` with the reason.

What the VM gets: `-m` MB of memory (4096 when `-m` is not given),
`-smp` processors (2 when not given), the one hard disk on a SCSI
controller, a 1600x900 synthetic display, keyboard and mouse, UEFI with
Secure Boot off, the shutdown and heartbeat integration services, and with
`-gpu partition` every host GPU (assignment mode "Mirror").

### The disk

The VM runs on one VHD file:

- a `.vhd` or `.vhdx` disk is used as it is;
- any other image vslop can read (`.vdi`, raw `.img`) is converted once,
  at the first start, into `<VM folder>\<name>.vhd` (`disk.vdi` becomes
  `disk.vhd`), with a progress line per 5%. Empty areas are not stored.
  The file is written under a temporary name and renamed when complete.

From then on the VHD is the VM's disk while `engine = hcs`: the original
image is not written. Changing back means running the native engine on
the original image again (converting the VHD back is a later step); vslop
refuses to start when the original image is newer than the VHD, so a
stale VHD is never booted without you deciding which one holds your work.

The VM gets access to the VHD for the run only (an entry in its access
list for the VM's id, removed again at the end).

### The window

The title is "VirtualSlop — *VM name*", with "engine: Hyper-V (HCS)".
The window shows Hyper-V's basic session: the VM worker draws the guest's
screen and passes keyboard and mouse, before and after logon, without any
software in the guest. It uses Windows' own RDP client control over a
named pipe that only your user may open. Win and Alt+Tab go to the VM.
The picture is scaled to the window. After a guest restart the window
connects again by itself.

Closing the window asks: **Yes** asks the guest to shut down (the window
closes when it is off), **No** switches the VM off at once, **Cancel**
keeps it running.

`-display none` shows no window: Ctrl-C asks the guest to shut down, a
second Ctrl-C switches it off.

### The certificate

The VM worker serves the basic session as RDP over TLS. Hyper-V's
management service usually has made the certificate it needs; a computer
that never ran Hyper-V Manager may have none, and then every connection
ends at once. vslop checks at start and refuses with the command:

    vslop -hcs-cert check      (lists the certificates; no change)
    vslop -hcs-cert create     (elevated: adds one)
    vslop -hcs-cert remove     (elevated: removes the one vslop added)

`create` adds a self-signed certificate to `LocalMachine\My`: subject the
computer's name, server authentication, the extension
1.3.6.1.4.1.311.62.1.1.1 the VM worker looks for, a 2048-bit RSA key
(not exportable) in a machine key container, valid 10 years, friendly
name "VirtualSlop HCS basic session". The key file is made readable by
the virtual machines group (`NT VIRTUAL MACHINE\Virtual Machines`,
S-1-5-83-0) so the VM worker can use it. `remove` deletes only
certificates with that friendly name, and their keys.

### The control port

`-control` works as with the native engine (TCP with a token, or
`pipe:NAME`; docs/CONTROL_API.md), with these commands:

| Command | |
| --- | --- |
| `help` | the commands |
| `version` | vslop's version |
| `stat` | engine, state, disk, memory, processors, GPU |
| `shutdown [SEC]` | asks the guest to shut down; with SEC (1-3600) switches it off after SEC seconds if it has not |
| `poweroff` | switches the VM off now |
| `quit` | closes the connection |

Every other command of the native engine is answered "not available with
-engine hcs".

## What this mode refuses

Options are sorted into three groups, and anything new is refused until
it is decided for this mode (fail closed):

- **used**: `-m`, `-smp`, `-hda`, `-drive` (one disk; a CD drive is left
  out with a note), `-engine`, `-gpu`, `-control`, `-display`;
- **left out, with one note line**: what has no meaning for a Hyper-V VM
  (`-net`, `-nic`, `-tpm`, `-bios`, `-cdrom`, `-boot`, `-usb`, `-vga`,
  `-uuid`, the guest-agent options, the window options, `-attach` ...);
- **refused**: what the user would expect to work but does not here:
  `-share`, `-usbdev`, `-audio`, `-gpu3d on`, `-virtio-input`,
  `-kernel`/`-initrd`/`-append`, `-fda`, `-serial`, `-vnc`, `-record`,
  `-service`, `-vbox-snapshot`.

Also refused: a VM with disk snapshots (`snapshots.cfg`) or with linked
clones (`linked-clones.cfg`), a differencing VDI, a `.vbox` file, more
than one hard disk, and running as a service. vslop's own devices
(virtio, e1000e, xHCI, its TPM) do not exist in this mode.

## Preparing the guest

A Windows guest installed under vslop's native engine boots from AHCI or
NVMe; under HCS it boots from Hyper-V's synthetic SCSI. Once, inside the
guest, as administrator, before switching the engine:

1. **BitLocker** off on C: (`manage-bde -status C:`): the HCS VM has a
   different TPM, so the disk would ask for its recovery key.
2. **Boot from Hyper-V's SCSI**: the `vmbus` and `storvsc` services must
   start at boot: `Start` = 0 under
   `HKLM\SYSTEM\CurrentControlSet\Services\vmbus` and `...\storvsc`, and no
   `StartOverride` key there.
3. **Hibernation** off (`powercfg /h off`): with Fast Startup a shutdown
   leaves a hibernated kernel made for the other hardware.
4. For `gpu = partition`: **the host's display driver files**. The guest
   loads the vendor's driver from
   `C:\Windows\System32\HostDriverStore\FileRepository\<package>`, where
   `<package>` is the host driver package's folder in
   `C:\Windows\System32\DriverStore\FileRepository` (for NVIDIA a name
   like `nv_dispsig.inf_amd64_...`; the adapter's registry key
   `UserModeDriverName` names it). Copy that folder there, and copy the
   files the package puts directly into the host's `System32` and
   `SysWOW64` (for NVIDIA the `nv*` files its `.inf` names, such as
   `nvapi64.dll`) into the guest's. Then restart the guest. After a driver
   update on the host, do it again: the folder's name changes with the
   driver version.

vslop copies nothing into the guest by itself. Doing these steps from
vslop-manager is a later step.

## Guest state and the module signing key

A Linux guest with Secure Boot loads only kernel modules signed by a key
its firmware trusts. Microsoft's dxgkrnl, which the GPU partition needs, is
built in the guest by DKMS and signed there, so the guest's own key must
be in shim's MokList, a UEFI variable. Instead of a MokManager round at
the guest's console, vslop writes MokList from the host while the VM is
off:

- **The guest state file** keeps an HCS VM's UEFI variables (boot entries,
  Secure Boot keys, MokList) between runs: `<disk>.vmgs` next to the VHD.
  Hyper-V's own worker writes version 1 (a GPT partition holding JSON),
  OpenHCL version 3 (a block file system); `src/disk/vmgs.c` reads and
  writes both. It writes the way Hyper-V does (new data first, then the
  other header with the next sequence number), so a crash leaves the old
  state; the first original is kept as `<disk>.vmgs.before-mok`. The file
  must exist and have been booted once (Hyper-V fills it at the first
  boot); a VM with a vTPM has it encrypted, and then MokList cannot be
  written: turn the vTPM off for that VM, or let vslop write MokList
  before its first boot with a vTPM.
- **The key**: one per VM, made by vslop when the VM first needs signed
  guest drivers, behind `src/core/sign_key.h`. Today's provider, "file",
  keeps `vslop-mok.der` (the certificate) and `vslop-mok.key` (the private
  key, encrypted with DPAPI for your Windows user, readable by you only)
  in the VM's folder; the certificate is RSA 2048, SHA-256, CN "VirtualSlop
  MOK *VM name*", code signing plus the kernel's module-signing purpose,
  10 years. The guest tools receive the key and install it where DKMS signs
  from (`/var/lib/shim-signed/mok/`). A TPM provider, where the key never
  leaves the host's TPM and the guest sends module digests to be signed,
  is being built separately.
- **MokList** (`src/core/uefi_vars.c`, `uefi_mok_add()`): the certificate
  is appended as one X.509 signature list (owner: shim's GUID, as mokutil
  writes it), unless it is there already; a pending MokManager request
  (MokNew, MokAuth) is removed so shim does not stop at the next boot.

`src/core/uefi_vars.h` is the interface for any engine's UEFI variables;
its OVMF backend (vslop's own engine, `-bios-vars`) is not written yet, so
native-engine guests still enroll their key with MokManager.

## What works and what does not (yet)

Works: start, the window (keyboard, mouse, scaling, reconnect after a
guest restart), the GPU partition, shutdown and power off from the window,
Ctrl-C and the control port, the disk conversion.

Not in this increment: snapshots and machine save states, linked clones,
shared folders, USB devices, sound, network settings (the VM has no
network adapter), CD/DVD images, more than one disk, converting the VHD
back, the manager's Open screen, running as a service or for a
non-administrator, copying the guest's driver files automatically.

## How it is built (for developers)

| File | |
| --- | --- |
| `src/core/hcs_doc.c` | portable: the option policy, the disk plan, the HCS documents (JSON through `core/json_w.c`, every string escaped) |
| `src/core/json_w.c` | a bounded JSON writer (UTF-8 checked, control characters escaped) |
| `src/disk/vhd_write.c` | portable: a dynamic VHD written from a reader (the disk layer) |
| `src/ctl/hcs_ctl.c` | portable: the control port's commands in this mode (`ctl_engine_cmd` in control.c) |
| `src/host/hcs_win.c` | Windows: elevation, computecore.dll (loaded at run time), the VHD, the compute system's life |
| `src/host/hcs_view_win.c` | Windows: the window and its RDP control on the basic-session pipe |
| `src/host/hcs_cert_win.c` | Windows: `-hcs-cert` |
| `src/disk/vmgs.c` | portable: the guest state file (.vmgs v1 and v3): UEFI variables read, written in place crash-safe |
| `src/core/uefi_vars.c` | portable: the UEFI variable store interface (the .vmgs backend), MokList |
| `src/host/uefi_vmgs_file.c` | both builds: MokList into a .vmgs by its path (host_open, the backup) |
| `src/core/sign_key.c` | portable: the module signing key providers' table |
| `src/host/sign_key_file_win.c` | Windows: the "file" key provider (CryptoAPI, DPAPI) |
| `tests/test_vmgs.sh` | synthetic v1/v3 files, hostile files, the research reader as a cross-check, the key provider under Wine checked by OpenSSL; fuzz target `vmgs` |
| `tests/test_hcs.sh` | the portable parts on Linux: documents (exact text, JSON parse), escaping, every refusal, the VHD read back by qemu-img, the control commands |

The order of HCS calls: grant the VM access to the VHD, create the compute
system (schema 2.7, owner "VirtualSlop", ended when vslop's last handle
closes), start, add the GPU partition (a modify request on
`VirtualMachine/ComputeTopology/Gpu` after the start; a refusal ends the
run: asked for, never silently dropped), wait for the exit, close, revoke.
Shutdown asks HCS, then the integration service; power off terminates.

A faster display without RDP was tried on the research branch: a guest
program (no driver) sending the screen over a VM socket to a host viewer,
60 frames a second. On the owner's host it felt as fast as the RDP window,
which needs nothing in the guest, so the RDP window is this mode's
display. The guest-program view stays a later option (games, refresh rates
above 60 Hz).

The code was moved from the research branch's probe programs
(`tools/gpup-hcs/`, research/gpup-hcs), which ran on a Windows 11 host
with an NVIDIA GPU (docs/GPUP_PLAN.md there). The RDP and certificate
details are facts read from NanaBox (MIT); no code was copied.
